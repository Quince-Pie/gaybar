#include "arena_fd.h"
#include "service.h"
#include "worker/channel.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    pid_t parent;
    if (gb_child_parent(argc, argv, &parent) < 0)
        return 70;
    uint8_t prefix[GB_WORKER_LIMIT_BYTES];
    struct gb_native_limits native;
    struct gb_worker_header header;
    if (gb_child_bootstrap(parent, &header, prefix, &native) < 0 ||
        gb_get_u32(prefix + 20) != GB_WORKER_RENDERER || gb_get_u64(prefix) ||
        gb_get_u32(prefix + 16) || !native.resource_bytes || !native.scene_bytes ||
        !native.workspace_bytes || native.scene_bytes > SIZE_MAX ||
        native.workspace_bytes > SIZE_MAX || !gb_get_u32(prefix + 8) ||
        gb_get_u32(prefix + 12) < GB_RENDER_REPLY_BYTES)
        return 70;
    uint64_t arena_bytes = 0;
    if (gb_render_arena_size(4, &arena_bytes))
        return 70;
    struct gb_renderer *renderer = nullptr;
    struct gb_render_service *service = nullptr;
    struct gb_wasm_error error = {.stage = GB_WASM_RUNTIME};
    header.status = gb_renderer_create(&renderer, native.resource_bytes);
    if (!header.status)
        header.status = gb_render_service_create(&service, renderer, (size_t)native.scene_bytes,
                                                 (size_t)native.workspace_bytes);
    gb_render_service_reply_limit(service, gb_get_u32(prefix + 12));
    header.type = GB_WORKER_READY;
    error.error = header.status;
    int sent = gb_child_reply(&header, nullptr, 0, &error);
    if (sent < 0 || header.status) {
        gb_render_service_destroy(service);
        gb_renderer_destroy(renderer);
        gb_renderer_purge_caches();
        return 70;
    }
    uint64_t epoch = header.epoch, sequence = 0;
    uint8_t *input = nullptr;
    uint32_t capacity = 0;
    int result = 0;
    for (;;) {
        uint8_t encoded[GB_WORKER_HEADER_BYTES];
        int resource = -1;
        if (gb_child_receive_resource(encoded, sizeof(encoded), &resource) < 0 ||
            gb_worker_decode(encoded, &header) < 0 || header.epoch != epoch || header.status ||
            sequence == UINT64_MAX || header.sequence != sequence + 1) {
            if (resource >= 0)
                (void)close(resource);
            result = 70;
            break;
        }
        sequence = header.sequence;
        if (header.type == GB_WORKER_STOP && !header.length && resource < 0)
            break;
        if ((header.type != GB_WORKER_INVOKE && header.type != GB_WORKER_RESOURCE) ||
            ((header.type == GB_WORKER_RESOURCE) != (resource >= 0)) ||
            header.length > gb_get_u32(prefix + 8)) {
            if (resource >= 0)
                (void)close(resource);
            result = 70;
            break;
        }
        if (header.length && (!input || header.length > capacity)) {
            void *grown = realloc(input, header.length);
            if (!grown) {
                if (resource >= 0)
                    (void)close(resource);
                result = 70;
                break;
            }
            input = grown;
            capacity = header.length;
        }
        if (gb_child_receive_resource(input, header.length, nullptr) < 0) {
            if (resource >= 0)
                (void)close(resource);
            result = 70;
            break;
        }
        struct gb_render_result outcome;
        if (input && header.length >= 4 && gb_get_u32(input) == GB_RENDER_CHANNEL_LIMITS) {
            outcome = (struct gb_render_result){
                .sequence = sequence,
                .error = gb_render_channel_change(input, header.length, resource, prefix,
                                                  GB_RENDER_REPLY_BYTES)};
            if (resource >= 0)
                close(resource);
            if (!outcome.error)
                gb_render_service_reply_limit(service, gb_get_u32(prefix + 12));
            uint8_t reply[GB_RENDER_REPLY_BYTES];
            gb_render_result_write(reply, &outcome);
            header.type = GB_WORKER_RESULT;
            if (gb_child_reply(&header, reply, sizeof(reply), nullptr) < 0) {
                result = 70;
                break;
            }
            continue;
        }
        gb_render_service_execute(service, 4, arena_bytes, input, header.length, resource, sequence,
                                  &outcome);
        if (resource >= 0)
            (void)close(resource);
        int response_fd = gb_render_service_resource(service);
        header.type = response_fd >= 0 ? GB_WORKER_RESOURCE : GB_WORKER_RESULT;
        uint8_t output[GB_RENDER_REPLY_BYTES];
        struct gb_bytes reply = gb_render_service_reply(service, &outcome, output);
        int replied = response_fd >= 0
                          ? gb_child_reply_resource(&header, reply.data, reply.length, response_fd)
                          : gb_child_reply(&header, reply.data, reply.length, nullptr);
        if (replied < 0) {
            result = 70;
            break;
        }
    }
    gb_render_service_destroy(service);
    gb_renderer_destroy(renderer);
    gb_renderer_purge_caches();
    free(input);
    (void)close(4);
    (void)close(3);
    return result;
}
