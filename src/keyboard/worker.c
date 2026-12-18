#include "map.h"
#include "system/address_space.h"
#include "worker/channel.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* The input batch stays immutable across continuation requests. At a page
 * boundary at most one key has advanced Compose without being emitted. Its
 * result still borrows the mapper, so no translation precedes its copy. */
struct service {
    struct gb_keymap *mapper;
    uint8_t *inputs, *reply;
    uint32_t input_limit, output_limit, next, count;
    uint64_t seen_map, active_map;
    struct gb_key_result held;
    bool holding;
};
static const char *keyboard_locale(void)
{
    static const char *const keys[] = {"LC_ALL", "LC_CTYPE", "LANG"};
    for (size_t i = 0; i < sizeof(keys) / sizeof(*keys); ++i) {
        const char *name = getenv(keys[i]);
        if (name && *name)
            return name;
    }
    return "C";
}
static uint32_t emit_page(struct service *s, uint32_t *emitted)
{
    uint32_t used = 4 + GB_KEY_REPLY;
    *emitted = 0;
    while (s->next < s->count) {
        if (!s->holding) {
            struct gb_key_input in = gb_key_input_read(s->inputs + s->next * GB_KEY_INPUT);
            int r = gb_keymap_translate(s->mapper, &in, &s->held);
            if (r)
                s->held = (struct gb_key_result){.status = r};
            s->holding = true;
        }
        uint32_t room = s->output_limit - used;
        if (room < GB_KEY_RESULT || s->held.text.length > room - GB_KEY_RESULT)
            break;
        gb_key_result_write(s->reply + used, &s->held);
        used += GB_KEY_RESULT;
        if (s->held.text.length)
            memcpy(s->reply + used, s->held.text.data, s->held.text.length);
        used += s->held.text.length;
        s->holding = false;
        ++s->next;
        ++*emitted;
    }
    return used;
}
static int command(struct service *s, struct gb_worker_header *h, int fd)
{
    uint8_t header[GB_KEY_HEADER];
    if (h->length < GB_KEY_HEADER || h->length > s->input_limit ||
        gb_child_receive_resource(header, sizeof(header), nullptr))
        return -EPROTO;
    uint32_t cmd = gb_get_u32(header), count = gb_get_u32(header + 4);
    uint64_t map = gb_get_u64(header + 8);
    uint32_t length = h->length - GB_KEY_HEADER;
    if (!map || (cmd == GB_KEY_MAP) != (fd >= 0) ||
        (fd >= 0 ? h->type != GB_WORKER_RESOURCE : h->type != GB_WORKER_INVOKE))
        return -EPROTO;
    int status = 0;
    uint32_t emitted = 0, used = 4 + GB_KEY_REPLY;
    switch (cmd) {
    case GB_KEY_MAP:
        if (length || !count || map <= s->seen_map)
            return -EPROTO;
        s->seen_map = map;
        s->count = s->next = 0;
        s->holding = false;
        gb_keymap_clear(s->mapper);
        status = gb_keymap_install(s->mapper, fd, count);
        s->active_map = status ? 0 : map;
        break;
    case GB_KEY_BATCH:
        if (s->next != s->count || !count || length % GB_KEY_INPUT ||
            count != length / GB_KEY_INPUT || gb_child_receive_resource(s->inputs, length, nullptr))
            return -EPROTO;
        if (map != s->active_map) {
            status = -ESTALE;
            break;
        }
        for (uint32_t i = 0; i < count; ++i) {
            struct gb_key_input in = gb_key_input_read(s->inputs + i * GB_KEY_INPUT);
            if (!in.focus || in.state > GB_KEY_REPEAT)
                return -EPROTO;
        }
        s->next = 0;
        s->count = count;
        used = emit_page(s, &emitted);
        break;
    case GB_KEY_NEXT:
        if (length || count || map != s->active_map || s->next >= s->count)
            return -EPROTO;
        used = emit_page(s, &emitted);
        break;
    default:
        return -EPROTO;
    }
    gb_put_u32(s->reply, used - 4);
    gb_put_u32(s->reply + 4, cmd);
    gb_put_u32(s->reply + 8, (uint32_t)status);
    gb_put_u64(s->reply + 12, map);
    gb_put_u32(s->reply + 20, emitted);
    gb_put_u32(s->reply + 24, s->next < s->count);
    h->type = GB_WORKER_RESULT;
    return gb_child_reply(h, s->reply, used, nullptr);
}
int main(int argc, char **argv)
{
    pid_t parent;
    struct gb_worker_header h;
    uint8_t prefix[GB_WORKER_LIMIT_BYTES];
    struct gb_native_limits limits;
    struct gb_address_space_limit applied;
    if (gb_child_parent(argc, argv, &parent) || gb_child_bootstrap(parent, &h, prefix, &limits) ||
        gb_get_u32(prefix + 20) != GB_WORKER_KEYBOARD || gb_get_u64(prefix) ||
        gb_get_u32(prefix + 16) || gb_address_space_apply(limits.resource_bytes, &applied))
        return 70;
    struct service s = {.input_limit = gb_get_u32(prefix + 8),
                        .output_limit = gb_get_u32(prefix + 12)};
    if (s.input_limit < GB_KEY_HEADER + GB_KEY_INPUT ||
        s.output_limit <= 4 + GB_KEY_REPLY + GB_KEY_RESULT)
        return 70;
    s.inputs = malloc(s.input_limit - GB_KEY_HEADER);
    s.reply = malloc(s.output_limit);
    int r = !s.inputs || !s.reply
                ? -ENOMEM
                : gb_keymap_create(&s.mapper, keyboard_locale(),
                                   s.output_limit - 4 - GB_KEY_REPLY - GB_KEY_RESULT);
    uint64_t epoch = h.epoch, sequence = 0;
    h.type = GB_WORKER_READY;
    if (!r) {
        uint8_t ready[8];
        gb_put_u32(ready, 4);
        gb_put_u32(ready + 4, gb_keymap_has_compose(s.mapper));
        r = gb_child_reply(&h, ready, sizeof(ready), nullptr);
    }
    while (!r) {
        int fd = -1;
        uint8_t bytes[GB_WORKER_HEADER_BYTES];
        r = gb_child_receive_resource(bytes, sizeof(bytes), &fd);
        if (!r && (gb_worker_decode(bytes, &h) || h.epoch != epoch || h.status ||
                   sequence == UINT64_MAX || h.sequence != ++sequence))
            r = -EPROTO;
        if (!r && h.type == GB_WORKER_STOP && !h.length && fd < 0)
            break;
        if (!r)
            r = command(&s, &h, fd);
        if (fd >= 0)
            close(fd);
    }
    gb_keymap_destroy(&s.mapper);
    free(s.reply);
    free(s.inputs);
    return r ? 70 : 0;
}
