#include "live.h"
#include "nodes.h"
#include "points.h"
#include "records.h"
#include "reply.h"
#include "worker/channel.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <unistd.h>
#include <xf86drm.h>

struct state {
    struct gb_gpu_feedback *feedback;
    struct gb_vk_inventory *inventory;
    struct gb_vk_plan *plan;
    struct gb_vk_image *image;
    size_t budget;
    uint64_t rejected, tranches, revision;
    int candidate_error;
    struct gb_gpu_points points;
    bool building, complete, release_armed;
};
static void retire_image(struct state *s)
{
    gb_vk_image_destroy(&s->image);
    gb_gpu_points_close(&s->points);
    s->release_armed = false;
}
static int replay(struct state *s, const uint8_t *p, uint32_t len, int *fd)
{
    if (len < GB_GPU_PACKET_HEADER)
        return -EPROTO;
    uint32_t flags = gb_get_u32(p + 4), size = gb_get_u32(p + 8);
    if (flags & ~(uint32_t)(GB_GPU_FIRST | GB_GPU_LAST | GB_GPU_TABLE) ||
        ((*fd >= 0) != !!(flags & GB_GPU_TABLE)) || (!(flags & GB_GPU_TABLE) && size))
        return -EPROTO;
    if (flags & GB_GPU_FIRST) {
        retire_image(s);
        gb_vk_plan_destroy(&s->plan);
        gb_gpu_feedback_destroy(&s->feedback);
        int r = gb_gpu_feedback_create(&s->feedback, s->budget);
        s->complete = false;
        s->building = !r;
        s->rejected = 0;
        if (r)
            return r;
    }
    if (!s->building)
        return -EPROTO;
    int r = gb_gpu_records(s->feedback, p, len, fd);
    if (flags & GB_GPU_LAST) {
        int end = gb_gpu_feedback_done(s->feedback, nullptr);
        s->building = false;
        s->complete = !r && !end;
        if (!r)
            r = end;
    }
    return r;
}
static int drm_error(int rc)
{
    return rc < 0 ? (rc == -1 ? -errno : rc) : 0;
}
static int invoke(struct state *s, const uint8_t *p, uint32_t len, int *in, int *out,
                  struct gb_gpu_reply *reply)
{
    if (!p || len < 4)
        return -EPROTO;
    uint32_t cmd = gb_get_u32(p);
    reply->command = cmd;
    if (cmd == GB_GPU_RECORDS) {
        int r = replay(s, p, len, in);
        if (r)
            s->building = s->complete = false;
        return r;
    }
    if (*in >= 0 || (cmd == GB_GPU_CHOOSE ? len < 32 : len != 4))
        return -EPROTO;
    if (cmd == GB_GPU_FINISH) {
        retire_image(s);
        gb_vk_plan_destroy(&s->plan);
        gb_gpu_feedback_destroy(&s->feedback);
        s->complete = s->building = false;
        return 0;
    }
    if (cmd == GB_GPU_ACQUIRE || cmd == GB_GPU_RELEASE) {
        if (!s->image || s->points.drm < 0)
            return -ESTALE;
        return gb_gpu_points_export(&s->points, cmd == GB_GPU_ACQUIRE, out);
    }
    if (cmd == GB_GPU_RELEASE_EVENT) {
        if (!s->image || s->release_armed)
            return -ESTALE;
        int fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        if (fd < 0)
            return -errno;
        int r = drm_error(drmSyncobjEventfd(s->points.drm, s->points.release, 1, fd, 0));
        if (r) {
            close(fd);
            return r;
        }
        s->release_armed = true;
        *out = fd;
        return 0;
    }
    if (cmd != GB_GPU_CHOOSE && cmd != GB_GPU_NEXT)
        return -EPROTO;
    if (cmd == GB_GPU_CHOOSE) {
        if (gb_get_u64(p + 16) > s->budget)
            return -ENOSPC;
        if (!s->complete || !gb_color_target_valid(gb_get_u32(p + 12)))
            return -EPROTO;
        retire_image(s);
        gb_vk_plan_destroy(&s->plan);
        s->rejected = 0;
        s->candidate_error = 0;
        int r = s->inventory ? 0 : gb_vk_inventory_create(&s->inventory);
        if (r)
            return r;
        struct gb_gpu_offer *offer = gb_gpu_feedback_capture(s->feedback);
        s->tranches = gb_gpu_offer_tranches(offer);
        s->revision = gb_gpu_offer_revision(offer);
        dev_t nodes[2];
        r = gb_gpu_node_ids(p + 24, len - 24, nodes);
        if (!r)
            r = gb_vk_plan_color(&s->plan, s->inventory, offer, gb_get_u32(p + 4),
                                 gb_get_u32(p + 8), nodes[0], nodes[1], gb_get_u64(p + 16),
                                 gb_get_u32(p + 12));
        gb_gpu_offer_release(offer);
        if (r)
            return r;
    } else {
        if (!s->plan || !s->image)
            return -ESTALE;
        retire_image(s);
        ++s->rejected;
    }
    reply->tranches = s->tranches;
    reply->revision = s->revision;
    reply->devices = (uint32_t)gb_vk_inventory_count(s->inventory);
    for (;;) {
        int fd = -1, r = gb_vk_plan_next(s->plan, &s->image, &fd);
        reply->attempts = gb_vk_plan_stats(s->plan);
        reply->attempts.rejected = s->rejected;
        if (r <= 0)
            return r                             ? r
                   : s->candidate_error          ? s->candidate_error
                   : reply->attempts.over_budget ? -ENOSPC
                                                 : -ENOTSUP;
        int sync = -1;
        r = gb_vk_image_render_probe(s->image, s->budget, &sync);
        if (!r)
            r = gb_gpu_points_open(&s->points, gb_vk_image_info(s->image)->renderer);
        if (!r)
            r = gb_gpu_points_publish(&s->points, sync, 1, false);
        if (sync >= 0)
            close(sync);
        if (!r) {
            reply->kind = GB_GPU_CANDIDATE;
            reply->image = *gb_vk_image_info(s->image);
            *out = fd;
            return 0;
        }
        close(fd);
        retire_image(s);
        if (r != -ENOTSUP && r != -ENODEV && r != -EXDEV && r != -ENOENT && r != -ENOTTY)
            return r;
        s->candidate_error = r;
    }
}
int main(int argc, char **argv)
{
    pid_t parent;
    struct gb_worker_header h;
    struct gb_native_limits limits;
    uint8_t wire[GB_WORKER_LIMIT_BYTES];
    if (gb_child_parent(argc, argv, &parent) || gb_child_bootstrap(parent, &h, wire, &limits) ||
        (gb_get_u32(wire + 20) != GB_WORKER_GPU && gb_get_u32(wire + 20) != GB_WORKER_GRAPHITE) ||
        gb_get_u64(wire) || gb_get_u32(wire + 16) || !limits.resource_bytes ||
        limits.resource_bytes > SIZE_MAX || gb_get_u32(wire + 12) < GB_GPU_REPLY_BYTES)
        return 70;
    struct state s = {.budget = (size_t)limits.resource_bytes, .points = {.drm = -1, .event = -1}};
    uint64_t epoch = h.epoch, sequence = 0;
    struct gb_gpu_live *live = nullptr;
    if (gb_get_u32(wire + 20) == GB_WORKER_GRAPHITE)
        h.status = gb_gpu_live_create(&live, &limits, gb_get_u32(wire + 12));
    h.type = GB_WORKER_READY;
    struct gb_wasm_error init_error = {.stage = GB_WASM_RUNTIME, .error = h.status};
    if (gb_child_reply(&h, nullptr, 0, &init_error) < 0 || h.status) {
        gb_gpu_live_destroy(live);
        if (gb_get_u32(wire + 20) == GB_WORKER_GRAPHITE)
            gb_renderer_purge_caches();
        return 70;
    }
    uint8_t *buffer = nullptr;
    uint32_t capacity = 0;
    int exit_code = 70;
    for (;;) {
        uint8_t head[GB_WORKER_HEADER_BYTES];
        int in = -1, out = -1;
        int r = gb_child_receive_resource(head, sizeof(head), &in);
        if (r || gb_worker_decode(head, &h) || h.epoch != epoch || h.status ||
            sequence == UINT64_MAX || h.sequence != ++sequence || h.length > gb_get_u32(wire + 8)) {
            if (in >= 0)
                close(in);
            break;
        }
        if (h.type == GB_WORKER_STOP && !h.length && in < 0) {
            exit_code = 0;
            break;
        }
        if ((h.type != GB_WORKER_INVOKE && h.type != GB_WORKER_RESOURCE) ||
            (h.type == GB_WORKER_RESOURCE) != (in >= 0)) {
            if (in >= 0)
                close(in);
            break;
        }
        if (h.length && (!buffer || h.length > capacity)) {
            void *grown = realloc(buffer, h.length);
            if (!grown) {
                if (in >= 0)
                    close(in);
                break;
            }
            buffer = grown;
            capacity = h.length;
        }
        if (gb_child_receive_resource(buffer, h.length, nullptr) < 0) {
            if (in >= 0)
                close(in);
            break;
        }
        uint8_t response[GB_GPU_REPLY_BYTES];
        struct gb_bytes result;
        if (live && buffer && h.length >= 4 && gb_get_u32(buffer) == GB_RENDER_CHANNEL_LIMITS) {
            struct gb_render_result changed = {
                .sequence = sequence,
                .error = gb_render_channel_change(buffer, h.length, in, wire, GB_GPU_REPLY_BYTES)};
            if (!changed.error)
                gb_gpu_live_reply_limit(live, gb_get_u32(wire + 12));
            gb_render_result_write(response, &changed);
            result = (struct gb_bytes){response, GB_RENDER_REPLY_BYTES};
        } else if (live)
            result = gb_gpu_live_invoke(live, buffer, h.length, &in, sequence, &out, response);
        else {
            struct gb_gpu_reply reply = {};
            reply.status = invoke(&s, buffer, h.length, &in, &out, &reply);
            if (reply.status < 0 && !reply.kind && !reply.image.device_name[0]) {
                const char *diag =
                    s.inventory ? gb_vk_inventory_diagnostic(s.inventory) : gb_vk_last_diagnostic();
                if (diag && *diag) {
                    strncpy(reply.image.device_name, diag, sizeof(reply.image.device_name) - 1);
                    reply.image.device_name[sizeof(reply.image.device_name) - 1] = 0;
                }
            }
            gb_gpu_reply_write(response, &reply);
            result = (struct gb_bytes){response, sizeof(response)};
        }
        if (in >= 0)
            close(in);
        struct gb_gpu_loss loss;
        if (!live)
            while (gb_vk_inventory_take_loss(s.inventory, &loss)) {
                /* Inspection reports the operation result. There is no live presentation owner. */
            }
        while (gb_gpu_live_take_loss(live, &loss)) {
            struct gb_worker_header event = h;
            event.type = GB_WORKER_GPU_LOSS;
            uint8_t record[20];
            gb_put_u32(record, 16);
            gb_put_u64(record + 4, loss.renderer);
            gb_put_u64(record + 12, loss.epoch);
            r = gb_child_reply(&event, record, sizeof(record), nullptr);
            if (r < 0)
                break;
        }
        if (r < 0)
            break;
        h.type = out >= 0 ? GB_WORKER_RESOURCE : GB_WORKER_RESULT;
        r = out >= 0 ? gb_child_reply_resource(&h, result.data, result.length, out)
                     : gb_child_reply(&h, result.data, result.length, nullptr);
        if (out >= 0 && !live)
            close(out);
        if (r < 0)
            break;
    }
    gb_gpu_live_destroy(live);
    retire_image(&s);
    gb_vk_plan_destroy(&s.plan);
    gb_vk_inventory_destroy(&s.inventory);
    gb_gpu_feedback_destroy(&s.feedback);
    if (gb_get_u32(wire + 20) == GB_WORKER_GRAPHITE)
        gb_renderer_purge_caches();
    free(buffer);
    return exit_code;
}
