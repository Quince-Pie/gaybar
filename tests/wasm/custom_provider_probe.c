#include "module/model_writer.h"
#include "module/sdk.h"
#include "worker/wire.h"

#include <math.h>
#include <stdint.h>
#include <string.h>

enum : uint32_t {
    GWP1_MAGIC = 0x31505747u,
    GWP1_HEADER = 56u,
    CMD_RECT = 1u,
    CMD_LINE = 2u,
    CMD_TEXT = 3u,
    STATE_MAGIC = 0x31505743u /* CWP1 */
};

struct gwp1_node {
    uint32_t parent;
    uint32_t hit_id;
    float x, y, width, height;
    float radius;
    uint32_t clip;
    uint64_t reserved;
};
static_assert(sizeof(struct gwp1_node) == 40);

struct gwp1_color {
    float r, g, b, a;
};

struct gwp1_cmd {
    uint32_t node;
    uint32_t kind;
    float x, y, w, h;
    float radius, stroke_width;
    struct gwp1_color color;
    uint32_t text_offset, text_len;
};
static_assert(sizeof(struct gwp1_cmd) == 56);

enum corrupt_mode : uint8_t {
    MODE_OK = 0,
    MODE_CYCLIC,
    MODE_SELF_ROOT,
    MODE_NAN,
    MODE_BAD_UTF8,
    MODE_TRUNCATED,
    MODE_BAD_MAGIC
};

static uint64_t clicks;
static uint64_t next_row_id;
static enum corrupt_mode current_mode;
static char table_name[32];
static uint32_t table_name_len;

static bool bytes_eq(struct gb_bytes b, const char *s)
{
    size_t n = strlen(s);
    return b.length == n && (!n || !memcmp(b.data, s, n));
}

static void put_f32(uint8_t *p, float v)
{
    uint32_t bits;
    memcpy(&bits, &v, sizeof(bits));
    gb_put_u32(p, bits);
}

static uint32_t append_u64(char *dst, uint64_t v)
{
    char tmp[24];
    uint32_t n = 0;
    do {
        tmp[n++] = (char)('0' + (v % 10));
        v /= 10;
    } while (v);
    for (uint32_t i = 0; i < n; ++i)
        dst[i] = tmp[n - 1 - i];
    return n;
}

static const char *mode_name(enum corrupt_mode m)
{
    switch (m) {
    case MODE_OK:
        return "ok";
    case MODE_CYCLIC:
        return "cyclic";
    case MODE_SELF_ROOT:
        return "self_root";
    case MODE_NAN:
        return "nan";
    case MODE_BAD_UTF8:
        return "bad_utf8";
    case MODE_TRUNCATED:
        return "truncated";
    case MODE_BAD_MAGIC:
        return "bad_magic";
    }
    return "ok";
}

static uint32_t build_gwp1(uint8_t *buf)
{
    char label[32];
    uint32_t tlen = 0;
    if (!clicks) {
        memcpy(label, "Wasm GWP1", 9);
        tlen = 9;
    } else {
        memcpy(label, "Clicked #", 9);
        tlen = 9 + append_u64(label + 9, clicks);
    }

    float pref_w = clicks ? 104.0f : 88.0f;
    float max_w = clicks ? 200.0f : 180.0f;

    memset(buf, 0, 512);
    gb_put_u32(buf + 0, current_mode == MODE_BAD_MAGIC ? 0x30505747u : GWP1_MAGIC);
    put_f32(buf + 8, 32.0f);
    put_f32(buf + 12, current_mode == MODE_NAN ? (float)NAN : pref_w);
    put_f32(buf + 16, max_w);
    put_f32(buf + 20, 18.0f);
    put_f32(buf + 24, 26.0f);
    put_f32(buf + 28, 36.0f);
    put_f32(buf + 32, 0.0f);
    put_f32(buf + 36, 16.0f);
    gb_put_u32(buf + 40, 2u);
    gb_put_u32(buf + 44, 3u);
    gb_put_u32(buf + 48, tlen);

    struct gwp1_node nodes[2] = {
        {.parent = current_mode == MODE_SELF_ROOT ? 0u : UINT32_MAX,
         .hit_id = 10u,
         .x = 0.0f,
         .y = 0.0f,
         .width = pref_w,
         .height = 26.0f,
         .radius = 4.0f,
         .clip = 1u},
        {.parent = current_mode == MODE_CYCLIC ? 1u : 0u,
         .hit_id = 11u,
         .x = 6.0f,
         .y = 3.0f,
         .width = pref_w - 12.0f,
         .height = 20.0f,
         .radius = 2.0f,
         .clip = 0u},
    };
    memcpy(buf + GWP1_HEADER, nodes, sizeof(nodes));

    struct gwp1_cmd cmds[3] = {
        {.node = 0u,
         .kind = CMD_RECT,
         .x = 0.0f,
         .y = 0.0f,
         .w = pref_w,
         .h = 26.0f,
         .radius = 4.0f,
         .color = {0.12f, 0.28f, 0.72f, 1.0f}},
        {.node = 0u,
         .kind = CMD_LINE,
         .x = 4.0f,
         .y = 23.0f,
         .w = pref_w - 4.0f,
         .h = 23.0f,
         .stroke_width = 1.5f,
         .color = {0.35f, 0.75f, 0.95f, 1.0f}},
        {.node = 1u,
         .kind = CMD_TEXT,
         .x = 2.0f,
         .y = 2.0f,
         .w = pref_w - 16.0f,
         .h = 16.0f,
         .radius = 12.0f,
         .color = {0.96f, 0.97f, 0.99f, 1.0f},
         .text_offset = 0u,
         .text_len = tlen},
    };
    uint32_t cmd_off = GWP1_HEADER + (uint32_t)sizeof(nodes);
    uint32_t txt_off = cmd_off + (uint32_t)sizeof(cmds);
    memcpy(buf + cmd_off, cmds, sizeof(cmds));
    memcpy(buf + txt_off, label, tlen);
    if (current_mode == MODE_BAD_UTF8 && tlen)
        buf[txt_off + tlen - 1] = 0xffu;
    if (current_mode == MODE_TRUNCATED)
        return 40u;
    return txt_off + tlen;
}

static uint32_t hex_encode(const uint8_t *src, uint32_t len, uint8_t *dst)
{
    static const char digits[] = "0123456789abcdef";
    for (uint32_t i = 0; i < len; ++i) {
        dst[i * 2] = (uint8_t)digits[src[i] >> 4];
        dst[i * 2 + 1] = (uint8_t)digits[src[i] & 0x0fu];
    }
    return len * 2u;
}

static int publish_widget(void)
{
    static const struct gb_column_spec cols[3] = {
        {GB_BYTES_INITIALIZER("clicks"), {}, GB_VALUE_U64, false},
        {GB_BYTES_INITIALIZER("gwp1"), {}, GB_VALUE_TEXT, false},
        {GB_BYTES_INITIALIZER("mode"), {}, GB_VALUE_TEXT, false},
    };
    uint8_t raw[512], hex[1024];
    uint32_t raw_len = build_gwp1(raw);
    uint32_t hex_len = hex_encode(raw, raw_len, hex);
    const char *mstr = mode_name(current_mode);
    uint32_t mlen = (uint32_t)strlen(mstr);
    uint32_t text_bytes = hex_len + mlen, model_len = 0;

    int r = gb_model_size(cols, 3, 1, text_bytes, &model_len);
    if (r)
        return r;
    uint8_t *out = nullptr;
    r = gb_module_model((struct gb_bytes){(const uint8_t *)table_name, table_name_len}, model_len,
                        &out);
    if (r)
        return r;
    struct gb_write_column fields[3];
    struct gb_model_writer w;
    r = gb_model_write_begin(&w, out, model_len, cols, fields, 3, 1, text_bytes,
                             gb_module_monotonic(), 1);
    if (r)
        return r;
    r = gb_model_write_id(&w, 0, ++next_row_id);
    if (!r)
        r = gb_model_write_u64(&w, 0, 0, clicks);
    if (!r)
        r = gb_model_write_text(&w, 0, 1, (struct gb_bytes){hex, hex_len});
    if (!r)
        r = gb_model_write_text(&w, 0, 2, (struct gb_bytes){(const uint8_t *)mstr, mlen});
    return r;
}

static int publish_cursor(uint32_t column, bool with_spans)
{
    const struct gb_column_spec fields[] = {
        {GB_BYTES_LITERAL("row"), {}, GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("start_col"), {}, GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("end_col"), {}, GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("text"), {}, GB_VALUE_TEXT, false}};
    const struct gb_column_spec cursor = {GB_BYTES_LITERAL("cursor"), {}, GB_VALUE_U64, false};
    struct gb_write_column columns[4];
    struct gb_model_writer w;
    uint32_t length;
    uint8_t *out;
    int r = gb_model_size(&cursor, 1, 1, 0, &length);
    if (!r)
        r = gb_module_model(GB_BYTES_LITERAL("console"), length, &out);
    if (!r)
        r = gb_model_write_begin(&w, out, length, &cursor, columns, 1, 1, 0, gb_module_monotonic(),
                                 1);
    if (!r)
        r = gb_model_write_u64(&w, 0, 0, column);
    if (!with_spans || r)
        return r;
    r = gb_model_size(fields, 4, 1, 1, &length);
    if (!r)
        r = gb_module_model(GB_BYTES_LITERAL("console_spans"), length, &out);
    if (!r)
        r = gb_model_write_begin(&w, out, length, fields, columns, 4, 1, 1, gb_module_monotonic(),
                                 1);
    if (!r)
        r = gb_model_write_u64(&w, 0, 2, 1);
    return r ? r : gb_model_write_text(&w, 0, 3, GB_BYTES_LITERAL("X"));
}

static int custom_init(const struct gb_module_call *call)
{
    (void)call;
    clicks = 0;
    next_row_id = 0;
    current_mode = MODE_OK;
    memcpy(table_name, "widget", 6);
    table_name_len = 6;

    const struct gb_config *cfg = gb_module_configuration();
    if (cfg) {
        uint32_t tid = 0;
        struct gb_config_value tv = {};
        if (gb_config_find(cfg, 0, GB_BYTES_LITERAL("table"), &tid) == 0 &&
            gb_config_get(cfg, tid, &tv) == 0 && tv.kind == GB_CONFIG_STRING &&
            tv.text.length > 0 && tv.text.length <= sizeof(table_name)) {
            memcpy(table_name, tv.text.data, tv.text.length);
            table_name_len = tv.text.length;
        }
    }
    if (bytes_eq((struct gb_bytes){(const uint8_t *)table_name, table_name_len}, "console_spans"))
        return publish_cursor(2, true);
    return publish_widget();
}

static int custom_events(const struct gb_module_call *call)
{
    bool dirty = false;
    for (uint32_t i = 1; i < call->header.records; ++i) {
        const struct gb_record_view *rec = &call->records[i];
        struct gb_action act;
        int r = gb_module_action_event(rec, &act);
        if (r)
            return r;
        struct gb_action_result res = {GB_ACTION_SUCCEEDED, 0, 0};
        if (bytes_eq(act.name, "click")) {
            ++clicks;
            current_mode = MODE_OK;
            res.detail = clicks;
            dirty = true;
        } else if (bytes_eq(act.name, "move_cursor")) {
            r = publish_cursor(9, false);
            if (r)
                return r;
        } else if (bytes_eq(act.name, "corrupt")) {
            uint32_t tid = 0;
            struct gb_config_value tv = {};
            if (gb_config_find(&act.arguments, 0, GB_BYTES_LITERAL("text"), &tid) != 0 ||
                gb_config_get(&act.arguments, tid, &tv) != 0 || tv.kind != GB_CONFIG_STRING) {
                res = (struct gb_action_result){GB_ACTION_FAILED, -GB_EINVAL, 0};
            } else if (bytes_eq(tv.text, "cyclic")) {
                current_mode = MODE_CYCLIC;
                dirty = true;
            } else if (bytes_eq(tv.text, "self_root")) {
                current_mode = MODE_SELF_ROOT;
                dirty = true;
            } else if (bytes_eq(tv.text, "nan")) {
                current_mode = MODE_NAN;
                dirty = true;
            } else if (bytes_eq(tv.text, "bad_utf8")) {
                current_mode = MODE_BAD_UTF8;
                dirty = true;
            } else if (bytes_eq(tv.text, "truncated")) {
                current_mode = MODE_TRUNCATED;
                dirty = true;
            } else if (bytes_eq(tv.text, "bad_magic")) {
                current_mode = MODE_BAD_MAGIC;
                dirty = true;
            } else if (bytes_eq(tv.text, "recover")) {
                current_mode = MODE_OK;
                dirty = true;
            } else {
                res = (struct gb_action_result){GB_ACTION_FAILED, -GB_EINVAL, 0};
            }
        } else {
            res = (struct gb_action_result){GB_ACTION_FAILED, -GB_ENOENT, 0};
        }
        r = gb_module_action_result(rec->operation, &res);
        if (r)
            return r;
    }
    return dirty ? publish_widget() : 0;
}

static int custom_save(const struct gb_module_call *call)
{
    (void)call;
    uint8_t *state = nullptr;
    int r = gb_module_record(GB_COMMAND_STATE, 0, 24, &state);
    if (r)
        return r;
    gb_put_u32(state + 0, STATE_MAGIC);
    gb_put_u32(state + 4, (uint32_t)current_mode);
    gb_put_u64(state + 8, clicks);
    gb_put_u64(state + 16, next_row_id);
    return 0;
}

static int custom_restore(const struct gb_module_call *call)
{
    if (call->header.records != 2 || call->records[1].kind != GB_COMMAND_STATE ||
        call->records[1].payload.length != 24)
        return -GB_EPROTO;
    const uint8_t *s = call->records[1].payload.data;
    if (gb_get_u32(s) != STATE_MAGIC || gb_get_u32(s + 4) > MODE_BAD_MAGIC)
        return -GB_EPROTO;
    current_mode = (enum corrupt_mode)gb_get_u32(s + 4);
    clicks = gb_get_u64(s + 8);
    next_row_id = gb_get_u64(s + 16);
    return publish_widget();
}

static int custom_shutdown(const struct gb_module_call *call)
{
    (void)call;
    return 0;
}

const struct gb_module_hooks gb_module_hooks = {
    .init = custom_init,
    .events = custom_events,
    .save = custom_save,
    .restore = custom_restore,
    .shutdown = custom_shutdown,
};
