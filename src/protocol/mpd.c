#include "mpd.h"
#include "error.h"
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>

enum { LINE, BINARY, DELIMITER };
static bool equal(struct gb_bytes value, const char *text, size_t length)
{
    return value.length == length && !memcmp(value.data, text, length);
}
static int number(const uint8_t *data, uint32_t size, uint32_t *cursor, uint64_t *out)
{
    uint32_t at = *cursor;
    uint64_t n = 0;
    while (at < size && data[at] >= '0' && data[at] <= '9') {
        if (ckd_mul(&n, n, 10) || ckd_add(&n, n, data[at] - '0'))
            return -GB_EOVERFLOW;
        ++at;
    }
    if (at == *cursor)
        return -GB_EPROTO;
    *cursor = at;
    *out = n;
    return 0;
}
int gb_mpd_u64(struct gb_bytes bytes, uint64_t *out)
{
    if (!out || (bytes.length && !bytes.data))
        return -GB_EINVAL;
    uint32_t at = 0;
    uint64_t n;
    int r = number(bytes.data, bytes.length, &at, &n);
    if (r || at != bytes.length)
        return r ? r : -GB_EPROTO;
    *out = n;
    return 0;
}
void gb_mpd_wire_init(struct gb_mpd_wire *w, uint32_t limit)
{
    *w = (struct gb_mpd_wire){.line.limit = limit};
}
void gb_mpd_wire_destroy(struct gb_mpd_wire *w)
{
    if (!w)
        return;
    gb_buffer_free(&w->line);
    *w = (struct gb_mpd_wire){0};
}
int gb_mpd_wire_reset(struct gb_mpd_wire *w)
{
    if (!w || w->driving)
        return -GB_EBUSY;
    struct gb_buffer line = w->line;
    line.length = 0;
    *w = (struct gb_mpd_wire){.line = line};
    return 0;
}
int gb_mpd_wire_begin(struct gb_mpd_wire *w, enum gb_mpd_plan plan, uint32_t commands)
{
    if (!w || !w->line.limit || plan == GB_MPD_IDLE || plan > GB_MPD_LIST ||
        (plan != GB_MPD_LIST && commands != 1))
        return -GB_EINVAL;
    if (w->driving)
        return -GB_EBUSY;
    if (w->error)
        return w->error;
    if (w->plan != GB_MPD_IDLE)
        return -GB_EBUSY;
    if ((plan == GB_MPD_GREETING) == w->greeted)
        return -GB_EPROTO;
    w->plan = plan;
    w->commands = commands;
    w->command = 0;
    return 0;
}
static int fail(struct gb_mpd_wire *w, int error, uint64_t offset)
{
    w->error = error;
    w->error_offset = offset;
    return error;
}
static int emit(gb_mpd_record_fn callback, void *owner, const struct gb_mpd_record *record)
{
    int r = callback ? callback(owner, record) : 0;
    return r > 0 ? -GB_EINVAL : r;
}
static int line(struct gb_mpd_wire *w, struct gb_bytes bytes, gb_mpd_record_fn callback,
                void *owner)
{
    struct gb_mpd_record record = {.command = w->command, .offset = w->line_offset};
    const uint8_t *data = bytes.data;
    uint32_t size = bytes.length;
    int r = 0;
    bool completed = false;
    if (w->plan == GB_MPD_GREETING) {
        if (size < 8 || memcmp(data, "OK MPD ", 7))
            return -GB_EPROTO;
        uint32_t at = 7;
        uint32_t *fields[] = {&record.version.major, &record.version.minor, &record.version.patch};
        for (unsigned i = 0; i < 3; ++i) {
            uint64_t value;
            r = number(data, size, &at, &value);
            if (r || value > UINT32_MAX)
                return r ? r : -GB_EOVERFLOW;
            *fields[i] = (uint32_t)value;
            if (i != 2 && (at == size || data[at++] != '.'))
                return -GB_EPROTO;
        }
        if (at != size)
            return -GB_EPROTO;
        record.kind = GB_MPD_HELLO;
        w->greeted = true;
        completed = true;
    } else if (equal(bytes, "OK", 2)) {
        if (w->plan == GB_MPD_LIST && w->command != w->commands)
            return -GB_EPROTO;
        record.kind = GB_MPD_OK;
        completed = true;
    } else if (equal(bytes, "list_OK", 7)) {
        if (w->plan != GB_MPD_LIST || w->command >= w->commands)
            return -GB_EPROTO;
        record.kind = GB_MPD_LIST_OK;
        ++w->command;
    } else if (size >= 4 && !memcmp(data, "ACK ", 4)) {
        uint32_t at = 4;
        uint64_t error, command;
        if (at == size || data[at++] != '[')
            return -GB_EPROTO;
        r = number(data, size, &at, &error);
        if (r || error > UINT32_MAX)
            return r ? r : -GB_EOVERFLOW;
        if (at == size || data[at++] != '@')
            return -GB_EPROTO;
        r = number(data, size, &at, &command);
        if (r || command != w->command || command >= w->commands)
            return r ? r : -GB_EPROTO;
        if (size - at < 3 || memcmp(data + at, "] {", 3))
            return -GB_EPROTO;
        at += 3;
        const uint8_t *end = memchr(data + at, '}', size - at);
        if (!end)
            return -GB_EPROTO;
        record.key =
            (struct gb_bytes){data + at, (uint32_t)((uintptr_t)end - (uintptr_t)(data + at))};
        at = (uint32_t)((uintptr_t)end - (uintptr_t)data) + 1;
        if (at == size || data[at++] != ' ')
            return -GB_EPROTO;
        record.value = (struct gb_bytes){data + at, size - at};
        record.kind = GB_MPD_ACK;
        record.error = (uint32_t)error;
        completed = true;
    } else {
        if (w->command >= w->commands)
            return -GB_EPROTO;
        const uint8_t *colon = size ? memchr(data, ':', size) : nullptr;
        if (!colon || colon == data || (uint32_t)((uintptr_t)colon - (uintptr_t)data) + 1 == size ||
            colon[1] != ' ')
            return -GB_EPROTO;
        record.key = (struct gb_bytes){data, (uint32_t)((uintptr_t)colon - (uintptr_t)data)};
        record.value = (struct gb_bytes){colon + 2, size - record.key.length - 2};
        if (equal(record.key, "binary", 6)) {
            r = gb_mpd_u64(record.value, &w->binary_size);
            if (r)
                return r;
            w->binary_offset = 0;
            w->state = w->binary_size ? BINARY : DELIMITER;
            record.kind = GB_MPD_BINARY_BEGIN;
            record.binary.size = w->binary_size;
        } else
            record.kind = GB_MPD_PAIR;
    }
    r = emit(callback, owner, &record);
    if (r)
        return r;
    if (completed) {
        w->plan = GB_MPD_IDLE;
        return 1;
    }
    return 0;
}
int gb_mpd_wire_feed(struct gb_mpd_wire *w, struct gb_bytes bytes, uint32_t budget,
                     gb_mpd_record_fn callback, void *owner, uint32_t *consumed)
{
    if (!consumed)
        return -GB_EINVAL;
    *consumed = 0;
    if (!w || !budget || (bytes.length && !bytes.data))
        return -GB_EINVAL;
    if (w->driving)
        return -GB_EBUSY;
    if (w->error)
        return w->error;
    if (w->plan == GB_MPD_IDLE)
        return -GB_EINVAL;
    w->driving = true;
    int r = 0;
    uint64_t error_at = w->offset;
    while (*consumed < bytes.length && budget && !r) {
        const uint8_t *data = bytes.data + *consumed;
        uint32_t available = bytes.length - *consumed;
        error_at = w->offset;
        if (available > UINT64_MAX - w->offset)
            available = (uint32_t)(UINT64_MAX - w->offset);
        if (!available) {
            r = -GB_EOVERFLOW;
            break;
        }
        if (w->state == BINARY) {
            uint64_t remaining = w->binary_size - w->binary_offset;
            uint32_t n = remaining < available ? (uint32_t)remaining : available;
            struct gb_mpd_record record = {.kind = GB_MPD_BINARY_DATA,
                                           .command = w->command,
                                           .offset = w->offset,
                                           .value = {data, n},
                                           .binary = {w->binary_size, w->binary_offset}};
            r = emit(callback, owner, &record);
            w->offset += n;
            *consumed += n;
            w->binary_offset += n;
            if (w->binary_offset == w->binary_size)
                w->state = DELIMITER;
            --budget;
        } else if (w->state == DELIMITER) {
            ++w->offset;
            ++*consumed;
            if (*data != '\n')
                r = -GB_EPROTO;
            else {
                struct gb_mpd_record record = {.kind = GB_MPD_BINARY_END,
                                               .command = w->command,
                                               .offset = error_at,
                                               .binary = {w->binary_size, w->binary_offset}};
                r = emit(callback, owner, &record);
                w->state = LINE;
            }
            --budget;
        } else {
            if (!w->line.length)
                w->line_offset = w->offset;
            error_at = w->line_offset;
            const uint8_t *newline = memchr(data, '\n', available);
            uint32_t n = newline ? (uint32_t)((uintptr_t)newline - (uintptr_t)data) : available;
            struct gb_bytes text = {data, n};
            if (w->line.length || !newline) {
                r = gb_buffer_append(&w->line, data, n);
                text = (struct gb_bytes){w->line.data, w->line.length};
            } else if (n > w->line.limit)
                r = -GB_EMSGSIZE;
            w->offset += n;
            *consumed += n;
            if (!r && newline) {
                ++w->offset;
                ++*consumed;
                error_at = w->line_offset;
                r = line(w, text, callback, owner);
                w->line.length = 0;
                --budget;
            }
        }
    }
    w->driving = false;
    return r < 0 ? fail(w, r, error_at) : r;
}
int gb_mpd_wire_eof(struct gb_mpd_wire *w)
{
    if (!w || w->driving)
        return -GB_EBUSY;
    if (w->error)
        return w->error;
    return w->plan == GB_MPD_IDLE ? 0 : fail(w, -GB_EPROTO, w->offset);
}
static bool overlap(const struct gb_buffer *out, const void *input, size_t size)
{
    uintptr_t a = (uintptr_t)out->data, b = (uintptr_t)input;
    return a && b && out->capacity && size && (a <= b ? b - a < out->capacity : a - b < size);
}
int gb_mpd_command(struct gb_buffer *out, struct gb_bytes name, const struct gb_bytes *args,
                   uint32_t count)
{
    if (!out || !name.length || !name.data || (count && !args))
        return -GB_EINVAL;
    size_t argument_bytes;
    if (ckd_mul(&argument_bytes, count, sizeof(*args)))
        return -GB_EOVERFLOW;
    if (overlap(out, name.data, name.length) || overlap(out, args, argument_bytes))
        return -GB_EINVAL;
    for (uint32_t i = 0; i < name.length; ++i) {
        uint8_t c = name.data[i];
        if (!(c >= 'a' && c <= 'z') && !(i && ((c >= '0' && c <= '9') || c == '_')))
            return -GB_EINVAL;
    }
    uint32_t total;
    if (ckd_add(&total, out->length, name.length) || ckd_add(&total, total, 1))
        return -GB_EOVERFLOW;
    for (uint32_t i = 0; i < count; ++i) {
        if ((args[i].length && !args[i].data) || overlap(out, args[i].data, args[i].length))
            return -GB_EINVAL;
        if (ckd_add(&total, total, args[i].length) || ckd_add(&total, total, 3))
            return -GB_EOVERFLOW;
        for (uint32_t j = 0; j < args[i].length; ++j) {
            uint8_t c = args[i].data[j];
            if (!c || c == '\n')
                return -GB_EINVAL;
            if ((c == '\\' || c == '"') && ckd_add(&total, total, 1))
                return -GB_EOVERFLOW;
        }
    }
    int r = gb_buffer_reserve(out, total);
    if (r)
        return r;
    uint8_t *p = out->data + out->length;
    memcpy(p, name.data, name.length);
    p += name.length;
    for (uint32_t i = 0; i < count; ++i) {
        *p++ = ' ';
        *p++ = '"';
        for (uint32_t j = 0; j < args[i].length; ++j) {
            uint8_t c = args[i].data[j];
            if (c == '\\' || c == '"')
                *p++ = '\\';
            *p++ = c;
        }
        *p++ = '"';
    }
    *p = '\n';
    out->length = total;
    return 0;
}
