#include "mpd_control.h"
#include "protocol/error.h"
#include <math.h>
#include <stdckdint.h>
#include <string.h>

static const struct gb_bytes action_names[] = {
    GB_BYTES_INITIALIZER("pause"),         GB_BYTES_INITIALIZER("resume"),
    GB_BYTES_INITIALIZER("toggle"),        GB_BYTES_INITIALIZER("stop"),
    GB_BYTES_INITIALIZER("next"),          GB_BYTES_INITIALIZER("previous"),
    GB_BYTES_INITIALIZER("play"),          GB_BYTES_INITIALIZER("seek"),
    GB_BYTES_INITIALIZER("delete"),        GB_BYTES_INITIALIZER("volume"),
    GB_BYTES_INITIALIZER("repeat"),        GB_BYTES_INITIALIZER("random"),
    GB_BYTES_INITIALIZER("single"),        GB_BYTES_INITIALIZER("consume"),
    GB_BYTES_INITIALIZER("enable_output"), GB_BYTES_INITIALIZER("disable_output"),
    GB_BYTES_INITIALIZER("toggle_output"), GB_BYTES_INITIALIZER("reconnect"),
    GB_BYTES_INITIALIZER("volume_delta"),  GB_BYTES_INITIALIZER("seek_delta"),
    GB_BYTES_INITIALIZER("volume_scroll")};
static const struct gb_bytes command_names[] = {
    GB_BYTES_INITIALIZER("pause"),        GB_BYTES_INITIALIZER("pause"),
    GB_BYTES_INITIALIZER("play"),         GB_BYTES_INITIALIZER("stop"),
    GB_BYTES_INITIALIZER("next"),         GB_BYTES_INITIALIZER("previous"),
    GB_BYTES_INITIALIZER("playid"),       GB_BYTES_INITIALIZER("seekid"),
    GB_BYTES_INITIALIZER("deleteid"),     GB_BYTES_INITIALIZER("setvol"),
    GB_BYTES_INITIALIZER("repeat"),       GB_BYTES_INITIALIZER("random"),
    GB_BYTES_INITIALIZER("single"),       GB_BYTES_INITIALIZER("consume"),
    GB_BYTES_INITIALIZER("enableoutput"), GB_BYTES_INITIALIZER("disableoutput"),
    GB_BYTES_INITIALIZER("toggleoutput")};
static_assert(sizeof(action_names) / sizeof(*action_names) == GB_MPD_CONTROL_COUNT);
static_assert(sizeof(command_names) / sizeof(*command_names) == GB_MPD_RECONNECT);
static bool text_equal(struct gb_bytes a, const char *text)
{
    return a.length == strlen(text) && !memcmp(a.data, text, a.length);
}
bool gb_mpd_control_has_song(enum gb_mpd_control_kind kind)
{
    return kind == GB_MPD_PLAY_ID || kind == GB_MPD_SEEK_ID || kind == GB_MPD_DELETE_ID ||
           kind == GB_MPD_SEEK_DELTA;
}
bool gb_mpd_control_has_output(enum gb_mpd_control_kind kind)
{
    return kind >= GB_MPD_ENABLE_OUTPUT && kind <= GB_MPD_TOGGLE_OUTPUT;
}
struct gb_bytes gb_mpd_control_command(enum gb_mpd_control_kind kind)
{
    if (kind >= GB_MPD_RECONNECT)
        return (struct gb_bytes){};
    return command_names[kind];
}
static int parse_i64(const struct gb_config *args, uint32_t id, int64_t *out)
{
    struct gb_config_value v;
    if (gb_config_get(args, id, &v))
        return -GB_EPROTO;
    if (v.kind == GB_CONFIG_I64) {
        int64_t val = 0;
        memcpy(&val, &v.bits, sizeof(val));
        *out = val;
        return 0;
    }
    if (v.kind == GB_CONFIG_U64 && v.bits <= INT64_MAX) {
        *out = (int64_t)v.bits;
        return 0;
    }
    return -GB_EINVAL;
}
static int parse_f64(const struct gb_config *args, uint32_t id, double *out, bool *is_float)
{
    struct gb_config_value v;
    if (gb_config_get(args, id, &v))
        return -GB_EPROTO;
    double val = 0.0;
    if (v.kind == GB_CONFIG_F64) {
        memcpy(&val, &v.bits, sizeof(val));
        if (is_float)
            *is_float = true;
    } else if (v.kind == GB_CONFIG_I64) {
        int64_t i = 0;
        memcpy(&i, &v.bits, sizeof(i));
        val = (double)i;
        if (is_float)
            *is_float = false;
    } else if (v.kind == GB_CONFIG_U64) {
        val = (double)v.bits;
        if (is_float)
            *is_float = false;
    } else
        return -GB_EINVAL;
    if (!isfinite(val))
        return -GB_ERANGE;
    *out = val;
    return 0;
}
int gb_mpd_control_parse(const struct gb_action *action, struct gb_mpd_control *out)
{
    if (!action || !out)
        return -GB_EINVAL;
    unsigned kind;
    for (kind = 0; kind < GB_MPD_CONTROL_COUNT; ++kind)
        if (action->name.length == action_names[kind].length &&
            !memcmp(action->name.data, action_names[kind].data, action->name.length))
            break;
    if (kind == GB_MPD_CONTROL_COUNT)
        return -GB_ENOTSUP;
    struct gb_mpd_control control = {.kind = (enum gb_mpd_control_kind)kind};
    uint64_t song_connection = 0;
    const struct gb_config *args = &action->arguments;
    struct gb_config_value root;
    if (gb_config_get(args, 0, &root) || root.kind != GB_CONFIG_TABLE)
        return -GB_EINVAL;
    unsigned seen = 0, required = 3;
    bool song = gb_mpd_control_has_song(control.kind);
    bool output = gb_mpd_control_has_output(control.kind);
    bool scroll = control.kind == GB_MPD_VOLUME_SCROLL;
    bool delta = control.kind == GB_MPD_VOLUME_DELTA || control.kind == GB_MPD_SEEK_DELTA;
    bool value = control.kind == GB_MPD_SEEK_ID || output ||
                 (control.kind >= GB_MPD_SET_VOLUME && control.kind <= GB_MPD_SET_CONSUME);
    required |= song ? 4u | 16u : 0;
    required |= (value || delta || scroll) ? 8u : 0;
    const char *val_key = control.kind == GB_MPD_SEEK_ID                    ? "position_ns"
                          : output                                          ? "output_id"
                          : (control.kind == GB_MPD_VOLUME_DELTA || scroll) ? "delta"
                          : control.kind == GB_MPD_SEEK_DELTA               ? "delta_ns"
                                                                            : "value";
    double scroll_raw = 0.0, scroll_unit = 0.0;
    int64_t scroll_step = 5;
    bool scroll_is_float = false, scroll_has_unit = false, scroll_invert = false;
    for (uint32_t n = 0; n < root.children.count; ++n) {
        uint32_t id = root.children.first + n;
        struct gb_config_value v;
        if (gb_config_get(args, id, &v))
            return -GB_EPROTO;
        unsigned bit;
        uint64_t *target = nullptr;
        if (text_equal(v.key, "session")) {
            bit = 1;
            target = &control.session;
        } else if (text_equal(v.key, "connection")) {
            bit = 2;
            target = &control.connection;
        } else if (song && text_equal(v.key, "song_connection")) {
            bit = 16;
            target = &song_connection;
        } else if (song && text_equal(v.key, "song_id")) {
            bit = 4;
            target = &control.song_id;
        } else if ((value || delta || scroll) && text_equal(v.key, val_key)) {
            bit = 8;
            target = &control.value;
        } else if (scroll && text_equal(v.key, "step")) {
            bit = 32;
        } else if (scroll && text_equal(v.key, "unit")) {
            bit = 64;
        } else if (scroll && text_equal(v.key, "invert")) {
            bit = 128;
        } else
            return -GB_EINVAL;
        if (seen & bit)
            return -GB_EINVAL;
        seen |= bit;
        if (bit == 8 && scroll) {
            int pr = parse_f64(args, id, &scroll_raw, &scroll_is_float);
            if (pr)
                return pr;
        } else if (bit == 32) {
            if (parse_i64(args, id, &scroll_step))
                return -GB_EINVAL;
        } else if (bit == 64) {
            int pr = parse_f64(args, id, &scroll_unit, nullptr);
            if (pr)
                return pr;
            scroll_has_unit = true;
        } else if (bit == 128) {
            if (v.kind != GB_CONFIG_BOOL)
                return -GB_EINVAL;
            scroll_invert = v.bits != 0;
        } else if (bit == 8 && delta) {
            if (parse_i64(args, id, &control.delta))
                return -GB_EINVAL;
        } else if (bit == 8 &&
                   (control.kind == GB_MPD_SET_REPEAT || control.kind == GB_MPD_SET_RANDOM)) {
            if (v.kind != GB_CONFIG_BOOL)
                return -GB_EINVAL;
            *target = v.bits;
        } else if (gb_config_u64(args, id, target))
            return -GB_EINVAL;
    }
    if ((seen & required) != required ||
        (control.kind != GB_MPD_RECONNECT && (!control.session || !control.connection)))
        return -GB_EINVAL;
    if (song && song_connection != control.connection)
        return -GB_ESTALE;
    if (scroll) {
        if (!scroll_has_unit)
            scroll_unit = scroll_is_float ? 24.0 : 120.0;
        if (scroll_step < 1 || scroll_step > 100 || !(scroll_unit > 0.0) ||
            scroll_unit > 1'000'000.0)
            return -GB_ERANGE;
        double scaled =
            (scroll_invert ? scroll_raw : -scroll_raw) * (double)scroll_step / scroll_unit;
        if (!isfinite(scaled))
            return -GB_ERANGE;
        if (scaled < -100.0)
            scaled = -100.0;
        if (scaled > 100.0)
            scaled = 100.0;
        control.scroll_delta = scaled;
    }
    if ((control.kind == GB_MPD_SET_VOLUME && control.value > 100) ||
        (control.kind == GB_MPD_VOLUME_DELTA && (control.delta < -100 || control.delta > 100)) ||
        (output && control.value > UINT32_MAX) ||
        ((control.kind == GB_MPD_SET_SINGLE || control.kind == GB_MPD_SET_CONSUME) &&
         control.value > 2))
        return -GB_ERANGE;
    *out = control;
    return 0;
}
bool gb_mpd_control_coalesces(const struct gb_mpd_control *older,
                              const struct gb_mpd_control *newer)
{
    return older->kind == newer->kind && older->session == newer->session &&
           older->connection == newer->connection &&
           (older->kind == GB_MPD_SET_VOLUME || older->kind == GB_MPD_VOLUME_DELTA ||
            ((older->kind == GB_MPD_SEEK_ID || older->kind == GB_MPD_SEEK_DELTA) &&
             older->song_id == newer->song_id));
}
void gb_mpd_control_merge(struct gb_mpd_control *older, const struct gb_mpd_control *newer)
{
    if (older->kind == GB_MPD_VOLUME_DELTA) {
        int64_t sum = older->delta + newer->delta;
        if (sum < -100)
            sum = -100;
        if (sum > 100)
            sum = 100;
        older->delta = sum;
        return;
    }
    if (older->kind == GB_MPD_SEEK_DELTA) {
        int64_t sum = 0;
        if (ckd_add(&sum, older->delta, newer->delta))
            sum = newer->delta < 0 ? INT64_MIN : INT64_MAX;
        older->delta = sum;
        return;
    }
    *older = *newer;
}
struct gb_bytes gb_mpd_decimal(uint8_t bytes[32], uint64_t value)
{
    uint32_t at = 32;
    do {
        bytes[--at] = (uint8_t)('0' + value % 10);
        value /= 10;
    } while (value);
    return (struct gb_bytes){bytes + at, 32 - at};
}
int gb_mpd_control_encode(struct gb_buffer *output, const struct gb_mpd_control *control)
{
    struct gb_bytes command = gb_mpd_control_command(control->kind);
    if (!command.length)
        return -GB_EINVAL;
    struct gb_bytes args[2];
    uint8_t first[32], second[32];
    uint32_t count = 0;
    if (control->kind == GB_MPD_PAUSE || control->kind == GB_MPD_RESUME)
        args[count++] =
            control->kind == GB_MPD_PAUSE ? GB_BYTES_LITERAL("1") : GB_BYTES_LITERAL("0");
    else if (gb_mpd_control_has_song(control->kind))
        args[count++] = gb_mpd_decimal(first, control->song_id);
    else if (control->kind >= GB_MPD_SET_VOLUME && control->kind <= GB_MPD_TOGGLE_OUTPUT)
        args[count++] = control->value == 2 && (control->kind == GB_MPD_SET_SINGLE ||
                                                control->kind == GB_MPD_SET_CONSUME)
                            ? GB_BYTES_LITERAL("oneshot")
                            : gb_mpd_decimal(first, control->value);
    if (control->kind == GB_MPD_SEEK_ID) {
        /* Integer part precedes an exactly nine-digit fractional part. */
        uint64_t fraction = control->value % 1'000'000'000;
        for (unsigned n = 0; n < 9; ++n) {
            second[31 - n] = (uint8_t)('0' + fraction % 10);
            fraction /= 10;
        }
        second[22] = '.';
        struct gb_bytes integer = gb_mpd_decimal(first, control->value / 1'000'000'000);
        uint32_t start = 22 - integer.length;
        memcpy(second + start, integer.data, integer.length);
        /* first is also the song-ID argument, so keep that argument separate. */
        args[0] = gb_mpd_decimal(first, control->song_id);
        args[count++] = (struct gb_bytes){second + start, 32 - start};
    }
    return gb_mpd_command(output, command, args, count);
}
