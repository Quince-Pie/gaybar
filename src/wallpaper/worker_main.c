#include "gpu/feedback.h"
#include "gpu/protocol.h"
#include "gpu/records.h"
#include "wallpaper/protocol.h"
#include "wallpaper/renderer.h"
#include "wallpaper/transition.h"
#include "worker/channel.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdckdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct wall_gpu_output {
    uint64_t id;
    struct gb_gpu_feedback *feedback;
    uint64_t writing_gen, committed_gen;
    struct gb_wall_vk_output *vk_output;
    struct gb_wall_transition *transition;
    struct gb_wall_vk_image_layer staged_current;
    uint8_t *preview_pixels;
    size_t preview_bytes;
    uint32_t width, height;
    double scale;
    bool has_staged_current, preview_enabled;
};

struct wall_gpu_service {
    struct gb_wall_vk_renderer *renderer;
    struct gb_gpu_feedback *root_feedback;
    struct wall_gpu_output *outputs;
    size_t output_count, output_cap;
    size_t budget;
    int preview_dir_fd;
};

static bool write_all_fd(int fd, const uint8_t *bytes, size_t count)
{
    while (count > 0) {
        ssize_t n = write(fd, bytes, count);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        if (n == 0)
            return false;
        bytes += (size_t)n;
        count -= (size_t)n;
    }
    return true;
}

static bool write_preview_frame_file(int dir_fd, uint32_t frame_index, const uint8_t *pixels,
                                     size_t bytes)
{
    if (dir_fd < 0 || !pixels || !bytes)
        return false;
    char name[64];
    int n = snprintf(name, sizeof name, "frame-%04u.bgra", frame_index);
    if (n <= 0 || (size_t)n >= sizeof name)
        return false;
    int fd = openat(dir_fd, name, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0)
        return false;
    bool ok = write_all_fd(fd, pixels, bytes);
    if (close(fd) < 0)
        ok = false;
    if (!ok)
        (void)unlinkat(dir_fd, name, 0);
    return ok;
}

static void clear_staged_current(struct wall_gpu_output *o)
{
    if (o->has_staged_current && o->staged_current.fd >= 0)
        close(o->staged_current.fd);
    o->staged_current = (struct gb_wall_vk_image_layer){.fd = -1};
    o->has_staged_current = false;
}

static void destroy_gpu_output_entry(struct wall_gpu_output *o)
{
    clear_staged_current(o);
    gb_wall_transition_destroy(o->transition);
    o->transition = nullptr;
    gb_wall_vk_output_destroy(o->vk_output);
    o->vk_output = nullptr;
    gb_gpu_feedback_destroy(&o->feedback);
    free(o->preview_pixels);
    o->preview_pixels = nullptr;
    o->preview_bytes = 0;
}

static struct wall_gpu_output *find_gpu_output(struct wall_gpu_service *s, uint64_t id)
{
    for (size_t i = 0; i < s->output_count; ++i)
        if (s->outputs[i].id == id)
            return &s->outputs[i];
    return nullptr;
}

static struct wall_gpu_output *ensure_gpu_output(struct wall_gpu_service *s, uint64_t id)
{
    struct wall_gpu_output *existing = find_gpu_output(s, id);
    if (existing)
        return existing;
    if (s->output_count == s->output_cap) {
        size_t next = s->output_cap ? s->output_cap * 2u : 4u;
        void *grown = reallocarray(s->outputs, next, sizeof(*s->outputs));
        if (!grown)
            return nullptr;
        s->outputs = grown;
        s->output_cap = next;
    }
    if (!s->root_feedback && gb_gpu_feedback_create(&s->root_feedback, s->budget) != 0)
        return nullptr;
    struct gb_gpu_feedback *fb = nullptr;
    if (gb_gpu_feedback_sibling(&fb, s->root_feedback) != 0)
        return nullptr;
    struct wall_gpu_output *o = &s->outputs[s->output_count++];
    *o = (struct wall_gpu_output){
        .id = id,
        .feedback = fb,
        .staged_current = {.fd = -1},
        .scale = 1.0,
    };
    return o;
}

static void fill_device_reply(const struct wall_gpu_service *s, struct gb_wall_gpu_reply *reply)
{
    if (!s->renderer)
        return;
    reply->selected_index = gb_wall_vk_renderer_selected_index(s->renderer);
    reply->max_image_dimension = gb_wall_vk_renderer_max_image_dimension(s->renderer);
    reply->ready_material_mask = gb_wall_vk_renderer_material_ready(s->renderer);
    reply->validation_errors = gb_wall_vk_renderer_validation_errors(s->renderer);
    if (gb_wall_vk_renderer_timeline_sync_supported(s->renderer))
        reply->flags |= GB_WALL_REPLY_FLAG_EXPLICIT_SYNC;
    if (gb_wall_vk_renderer_has_cache_file(s->renderer))
        reply->flags |= GB_WALL_REPLY_FLAG_HAS_CACHE_FILE;
    if (gb_wall_vk_renderer_validation_active(s->renderer))
        reply->flags |= GB_WALL_REPLY_FLAG_VALIDATION;
}

static int ensure_preview_buffer(struct wall_gpu_output *o, uint32_t w, uint32_t h)
{
    size_t pixels = 0, bytes = 0;
    if (ckd_mul(&pixels, (size_t)w, (size_t)h) || ckd_mul(&bytes, pixels, 4u) || !bytes)
        return -EOVERFLOW;
    if (o->preview_pixels && o->preview_bytes == bytes)
        return 0;
    uint8_t *buf = malloc(bytes);
    if (!buf)
        return -ENOMEM;
    free(o->preview_pixels);
    o->preview_pixels = buf;
    o->preview_bytes = bytes;
    return 0;
}

static int handle_request(struct wall_gpu_service *s, const uint8_t *buf, uint32_t len, int *in_fd,
                          int *out_fd, struct gb_wall_gpu_reply *reply)
{
    if (!buf || len < 4)
        return -EPROTO;
    uint32_t op = gb_get_u32(buf);
    reply->op = op;

    switch ((enum gb_wall_gpu_op)op) {
    case GB_WALL_OP_INIT_DEVICE: {
        if (len != sizeof(struct gb_wall_req_init_device))
            return -EPROTO;
        struct gb_wall_req_init_device req = {};
        memcpy(&req, buf, sizeof req);
        if (req.selector_bytes >= sizeof req.selector || req.selector[req.selector_bytes] != '\0')
            return -EPROTO;
        if (s->renderer)
            return -EALREADY;
        if (*in_fd >= 0) {
            if (s->preview_dir_fd >= 0)
                close(s->preview_dir_fd);
            s->preview_dir_fd = *in_fd;
            *in_fd = -1;
        }
        if (!gb_wall_vk_renderer_create_dmabuf(req.selector, &s->renderer))
            return -ENODEV;
        if (!gb_wall_vk_renderer_prepare_device(s->renderer)) {
            (void)gb_wall_vk_renderer_destroy_checked(s->renderer);
            s->renderer = nullptr;
            return -ENODEV;
        }
        reply->kind = GB_WALL_REPLY_DEVICE;
        fill_device_reply(s, reply);
        return 0;
    }

    case GB_WALL_OP_UPLOAD_FEEDBACK: {
        if (!s->renderer || len < sizeof(struct gb_wall_req_feedback_prefix) + GB_GPU_PACKET_HEADER)
            return -EPROTO;
        struct gb_wall_req_feedback_prefix pre = {};
        memcpy(&pre, buf, sizeof pre);
        if (!pre.output_id || !pre.generation)
            return -EPROTO;
        const uint8_t *pkt = buf + sizeof pre;
        uint32_t pkt_len = len - (uint32_t)sizeof pre;
        if (gb_get_u32(pkt) != GB_GPU_RECORDS)
            return -EPROTO;
        uint32_t flags = gb_get_u32(pkt + 4);
        struct wall_gpu_output *o = ensure_gpu_output(s, pre.output_id);
        if (!o)
            return -ENOMEM;
        if (flags & GB_GPU_FIRST) {
            if (pre.generation <= o->committed_gen ||
                (o->writing_gen && pre.generation < o->writing_gen))
                return -ESTALE;
            gb_gpu_feedback_restart(o->feedback);
            o->writing_gen = pre.generation;
        }
        if (pre.generation != o->writing_gen)
            return -ESTALE;
        int r = gb_gpu_records(o->feedback, pkt, pkt_len, in_fd);
        if (!r && (flags & GB_GPU_LAST)) {
            r = gb_gpu_feedback_done(o->feedback, nullptr);
            if (!r) {
                o->committed_gen = pre.generation;
                struct gb_gpu_offer *offer = gb_gpu_feedback_capture(o->feedback);
                if (offer) {
                    reply->revision = gb_gpu_offer_revision(offer);
                    gb_wall_vk_renderer_set_offer(s->renderer, offer);
                    if (o->vk_output && !gb_wall_vk_output_set_offer(o->vk_output, offer))
                        r = -ENOTSUP;
                    gb_gpu_offer_release(offer);
                }
            }
            o->writing_gen = 0;
        } else if (r) {
            o->writing_gen = 0;
        }
        fill_device_reply(s, reply);
        return r;
    }

    case GB_WALL_OP_CREATE_OUTPUT: {
        if (!s->renderer || *in_fd >= 0 || len != sizeof(struct gb_wall_req_output))
            return -EPROTO;
        struct gb_wall_req_output req = {};
        memcpy(&req, buf, sizeof req);
        struct wall_gpu_output *o = find_gpu_output(s, req.output_id);
        if (!o || !o->committed_gen || o->vk_output || !req.width || !req.height ||
            !isfinite(req.scale) || req.scale <= 0.0)
            return -EINVAL;
        bool want_explicit = (req.flags & 1u) != 0;
        bool preview_rb = (req.flags & 2u) != 0;
        if (preview_rb) {
            int pr = ensure_preview_buffer(o, req.width, req.height);
            if (pr)
                return pr;
        }
        struct gb_gpu_offer *offer = gb_gpu_feedback_capture(o->feedback);
        if (!offer)
            return -ESTALE;
        bool ok = gb_wall_vk_output_create_dmabuf(s->renderer, offer, req.width, req.height,
                                                  want_explicit, preview_rb, &o->vk_output);
        gb_gpu_offer_release(offer);
        if (!ok)
            return -ENOTSUP;
        o->width = req.width;
        o->height = req.height;
        o->scale = req.scale;
        o->preview_enabled = preview_rb;
        reply->kind = GB_WALL_REPLY_DEVICE;
        fill_device_reply(s, reply);
        if (gb_wall_vk_output_explicit_sync(o->vk_output))
            reply->flags |= GB_WALL_REPLY_FLAG_EXPLICIT_SYNC;
        else
            reply->flags &= ~GB_WALL_REPLY_FLAG_EXPLICIT_SYNC;
        return 0;
    }

    case GB_WALL_OP_RESIZE_OUTPUT: {
        if (!s->renderer || *in_fd >= 0 || len != sizeof(struct gb_wall_req_output))
            return -EPROTO;
        struct gb_wall_req_output req = {};
        memcpy(&req, buf, sizeof req);
        struct wall_gpu_output *o = find_gpu_output(s, req.output_id);
        if (!o || !o->vk_output || !req.width || !req.height || !isfinite(req.scale) ||
            req.scale <= 0.0)
            return -EINVAL;
        clear_staged_current(o);
        gb_wall_transition_destroy(o->transition);
        o->transition = nullptr;
        if (o->preview_enabled) {
            int pr = ensure_preview_buffer(o, req.width, req.height);
            if (pr)
                return pr;
        }
        if (!gb_wall_vk_output_resize(o->vk_output, req.width, req.height))
            return -ENOTSUP;
        o->width = req.width;
        o->height = req.height;
        o->scale = req.scale;
        fill_device_reply(s, reply);
        return 0;
    }

    case GB_WALL_OP_DROP_OUTPUT: {
        if (!s->renderer || *in_fd >= 0 || len != sizeof(struct gb_wall_req_output))
            return -EPROTO;
        struct gb_wall_req_output req = {};
        memcpy(&req, buf, sizeof req);
        for (size_t i = 0; i < s->output_count; ++i) {
            if (s->outputs[i].id == req.output_id) {
                destroy_gpu_output_entry(&s->outputs[i]);
                if (i + 1 < s->output_count)
                    s->outputs[i] = s->outputs[s->output_count - 1];
                --s->output_count;
                break;
            }
        }
        fill_device_reply(s, reply);
        return 0;
    }

    case GB_WALL_OP_ALLOCATE_SLOT:
    case GB_WALL_OP_REJECT_SLOT:
    case GB_WALL_OP_CONFIRM_SLOT:
    case GB_WALL_OP_EXPORT_SYNC:
    case GB_WALL_OP_DROP_SLOT: {
        if (!s->renderer || *in_fd >= 0 || len != sizeof(struct gb_wall_req_slot))
            return -EPROTO;
        struct gb_wall_req_slot req = {};
        memcpy(&req, buf, sizeof req);
        struct wall_gpu_output *o = find_gpu_output(s, req.output_id);
        if (!o || !o->vk_output || req.slot >= 2)
            return -ESTALE;
        if (op == GB_WALL_OP_ALLOCATE_SLOT) {
            if (!gb_wall_vk_output_allocate_slot(o->vk_output, req.slot, &reply->image, out_fd))
                return -ENOTSUP;
            reply->kind = GB_WALL_REPLY_CANDIDATE;
        } else if (op == GB_WALL_OP_REJECT_SLOT) {
            if (!gb_wall_vk_output_reject_slot(o->vk_output, req.slot, &reply->image, out_fd))
                return -ENOTSUP;
            reply->kind = GB_WALL_REPLY_CANDIDATE;
        } else if (op == GB_WALL_OP_CONFIRM_SLOT) {
            gb_wall_vk_output_confirm_slot(o->vk_output, req.slot);
        } else if (op == GB_WALL_OP_EXPORT_SYNC) {
            if (req.sync_kind > GB_WALL_VK_SYNC_EVENT_FD)
                return -EINVAL;
            if (!gb_wall_vk_output_export_slot_sync(
                    o->vk_output, req.slot, (enum gb_wall_vk_sync_fd_kind)req.sync_kind, out_fd))
                return -ENOTSUP;
        } else {
            gb_wall_vk_output_drop_slot(o->vk_output, req.slot);
        }
        fill_device_reply(s, reply);
        return 0;
    }

    case GB_WALL_OP_LOAD_WARM_MATERIAL: {
        if (!s->renderer || *in_fd >= 0 || len != sizeof(struct gb_wall_req_material))
            return -EPROTO;
        struct gb_wall_req_material req = {};
        memcpy(&req, buf, sizeof req);
        if (!gb_wall_vk_renderer_prepare_device(s->renderer))
            return -ENODEV;
        if (req.reload_cache)
            gb_wall_vk_renderer_reload_cache(s->renderer);
        unsigned missing = 0;
        if (gb_wall_vk_renderer_has_cache_file(s->renderer)) {
            missing = gb_wall_vk_renderer_load_warm_material(s->renderer, req.requested_mask);
            if (missing && req.reload_cache) {
                unsigned failed = gb_wall_vk_renderer_compile_material(s->renderer, missing, 1);
                if (failed)
                    return -EIO;
                missing = 0;
            }
        } else if (req.reload_cache) {
            unsigned failed =
                gb_wall_vk_renderer_compile_material(s->renderer, req.requested_mask, 1);
            if (failed)
                return -EIO;
        } else {
            missing = req.requested_mask & ~gb_wall_vk_renderer_material_ready(s->renderer);
        }
        reply->kind = GB_WALL_REPLY_MATERIAL;
        reply->missing_material_mask = missing;
        fill_device_reply(s, reply);
        return 0;
    }

    case GB_WALL_OP_STAGE_CURRENT: {
        if (!s->renderer || *in_fd < 0 || len != sizeof(struct gb_wall_req_image))
            return -EPROTO;
        struct gb_wall_req_image req = {};
        memcpy(&req, buf, sizeof req);
        struct wall_gpu_output *o = find_gpu_output(s, req.output_id);
        if (!o || !o->vk_output || req.width <= 0 || req.height <= 0 || !req.byte_size ||
            req.byte_size > SIZE_MAX)
            return -EINVAL;
        clear_staged_current(o);
        o->staged_current = (struct gb_wall_vk_image_layer){
            .fd = *in_fd,
            .offset = 0,
            .size = (size_t)req.byte_size,
            .width = req.width,
            .height = req.height,
        };
        *in_fd = -1;
        o->has_staged_current = true;
        fill_device_reply(s, reply);
        return 0;
    }

    case GB_WALL_OP_PRESENT_STATIC: {
        if (!s->renderer || *in_fd < 0 || len != sizeof(struct gb_wall_req_image))
            return -EPROTO;
        struct gb_wall_req_image req = {};
        memcpy(&req, buf, sizeof req);
        struct wall_gpu_output *o = find_gpu_output(s, req.output_id);
        if (!o || !o->vk_output || req.slot >= 2 || req.width <= 0 || req.height <= 0 ||
            !req.byte_size || req.byte_size > SIZE_MAX)
            return -EINVAL;
        clear_staged_current(o);
        gb_wall_transition_destroy(o->transition);
        o->transition = nullptr;
        gb_wall_vk_output_abort_transition(o->vk_output);
        struct gb_wall_vk_image_layer incoming = {
            .fd = *in_fd,
            .offset = 0,
            .size = (size_t)req.byte_size,
            .width = req.width,
            .height = req.height,
        };
        struct gb_wall_vk_slot_render slot_res = {};
        enum gb_wall_vk_frame_status st =
            gb_wall_vk_output_present_static_slot(o->vk_output, req.slot, &incoming, &slot_res);
        reply->kind = GB_WALL_REPLY_STEP;
        reply->frame_status = st;
        reply->acquire_point = slot_res.acquire_point;
        reply->release_point = slot_res.release_point;
        memcpy(reply->damage, slot_res.damage, sizeof reply->damage);
        if (slot_res.noop)
            reply->flags |= GB_WALL_REPLY_FLAG_NOOP;
        fill_device_reply(s, reply);
        return st == GB_WALL_VK_FRAME_OK ? 0 : -EIO;
    }

    case GB_WALL_OP_PREPARE_STATIC: {
        if (!s->renderer || *in_fd < 0 || len != sizeof(struct gb_wall_req_image))
            return -EPROTO;
        struct gb_wall_req_image req = {};
        memcpy(&req, buf, sizeof req);
        struct wall_gpu_output *o = find_gpu_output(s, req.output_id);
        if (!o || !o->vk_output || req.width <= 0 || req.height <= 0 || !req.byte_size ||
            req.byte_size > SIZE_MAX)
            return -EINVAL;
        clear_staged_current(o);
        gb_wall_transition_destroy(o->transition);
        o->transition = nullptr;
        gb_wall_vk_output_abort_transition(o->vk_output);
        struct gb_wall_vk_image_layer incoming = {
            .fd = *in_fd,
            .offset = 0,
            .size = (size_t)req.byte_size,
            .width = req.width,
            .height = req.height,
        };
        bool ok = gb_wall_vk_output_prepare(o->vk_output, &incoming, nullptr);
        fill_device_reply(s, reply);
        return ok ? 0 : -EIO;
    }

    case GB_WALL_OP_PREPARE_TRANSITION: {
        if (!s->renderer || *in_fd < 0 || len != sizeof(struct gb_wall_req_transition))
            return -EPROTO;
        struct gb_wall_req_transition req = {};
        memcpy(&req, buf, sizeof req);
        struct wall_gpu_output *o = find_gpu_output(s, req.output_id);
        if (!o || !o->vk_output || req.width <= 0 || req.height <= 0 || !req.byte_size ||
            req.byte_size > SIZE_MAX || !isfinite(req.scale) || req.scale <= 0.0 || req.reserved ||
            req.flags > 15u || !isfinite(req.tint_amount) || req.tint_amount < 0.f ||
            req.tint_amount > 1.f || req.style > WM_CLEAR || req.motion > GB_WALL_TRANSITION_LENS)
            return -EINVAL;
        bool want_current = (req.flags & 1u) != 0;
        if (want_current && !o->has_staged_current)
            return -ESTALE;
        if (want_current)
            gb_wall_vk_output_abort_transition(o->vk_output);
        struct gb_wall_vk_image_layer incoming = {
            .fd = *in_fd,
            .offset = 0,
            .size = (size_t)req.byte_size,
            .width = req.width,
            .height = req.height,
        };
        bool ok = gb_wall_vk_output_prepare(o->vk_output, &incoming,
                                            want_current ? &o->staged_current : nullptr);
        clear_staged_current(o);
        if (!ok)
            return -EIO;
        struct gb_wall_transition_options opts = {
            .style = (enum wm_style)req.style,
            .tint_amount = req.tint_amount,
            .dark = (req.flags & 2u) != 0,
            .active = (req.flags & 4u) != 0,
            .tint =
                {
                    .present = (req.flags & 8u) != 0,
                    .srgb = {req.tint_srgb[0], req.tint_srgb[1], req.tint_srgb[2],
                             req.tint_srgb[3]},
                },
            .motion = (enum gb_wall_transition_motion)req.motion,
            .duration_ns = req.duration_ns,
            .origin = {req.origin[0], req.origin[1]},
            .direction = {req.direction[0], req.direction[1]},
        };
        if (o->transition)
            ok = gb_wall_transition_update(o->transition, o->width, o->height, req.scale, &opts);
        else
            ok = gb_wall_transition_create(o->width, o->height, req.scale, &opts, &o->transition);
        if (!ok || !o->transition) {
            gb_wall_transition_destroy(o->transition);
            o->transition = nullptr;
            return -EINVAL;
        }
        o->scale = req.scale;
        unsigned groups = gb_wall_transition_material_groups(o->transition);
        gb_wall_vk_output_expect_material(o->vk_output, groups);
        unsigned required = gb_wall_vk_output_material_group(o->vk_output);
        unsigned missing = 0;
        if (gb_wall_vk_renderer_has_cache_file(s->renderer)) {
            missing = gb_wall_vk_renderer_load_warm_material(s->renderer, required);
        } else {
            if (gb_wall_vk_renderer_compile_material(s->renderer, required, 1) != 0)
                return -EIO;
        }
        reply->kind = GB_WALL_REPLY_MATERIAL;
        reply->missing_material_mask = missing;
        fill_device_reply(s, reply);
        return 0;
    }

    case GB_WALL_OP_RENDER_STEP: {
        if (!s->renderer || *in_fd >= 0 || len != sizeof(struct gb_wall_req_render_step))
            return -EPROTO;
        struct gb_wall_req_render_step req = {};
        memcpy(&req, buf, sizeof req);
        struct wall_gpu_output *o = find_gpu_output(s, req.output_id);
        if (!o || !o->vk_output || req.slot >= 2 || !isfinite(req.progress) ||
            !isfinite(req.scene_time))
            return -EINVAL;
        bool plain = (req.step_flags & GB_WALL_STEP_PLAIN_INCOMING) != 0;
        bool first_boot = (req.step_flags & GB_WALL_STEP_FIRST_BOOT) != 0;
        bool write_preview = (req.step_flags & GB_WALL_STEP_WRITE_PREVIEW) != 0;
        struct gb_wall_vk_frame frame = {.plain_incoming = true, .material_opacity = 1.0f};
        if (!plain && o->transition) {
            const struct gb_wall_vk_frame *borrowed = nullptr;
            if (!gb_wall_transition_build(o->transition, req.progress, req.scene_time, first_boot,
                                          &borrowed) ||
                !borrowed)
                return -EINVAL;
            frame = *borrowed;
        } else if (o->transition && plain) {
            const struct gb_wall_vk_frame *borrowed = nullptr;
            if (!gb_wall_transition_build(o->transition, 1.0, req.scene_time, true, &borrowed) ||
                !borrowed)
                return -EINVAL;
            frame = *borrowed;
        }
        struct gb_wall_vk_backdrop crop = {.rect = req.crop, .slot = req.crop_slot, .fd = -1};
        if (req.crop.x1) {
            struct wm_backdrop_rect full = {0, 0, o->width, o->height};
            if (write_preview || plain || first_boot || !o->transition ||
                req.crop_slot >= GB_WALL_BACKDROP_SLOTS || !wm_backdrop_contains(full, req.crop))
                return -EINVAL;
            frame.backdrop = &crop;
        }
        if (write_preview) {
            if (!o->preview_enabled || !o->preview_pixels || !o->preview_bytes)
                return -EINVAL;
            frame.composition_readback = o->preview_pixels;
            frame.composition_readback_size = o->preview_bytes;
        }
        struct gb_wall_vk_slot_render slot_res = {};
        enum gb_wall_vk_frame_status st =
            gb_wall_vk_output_render_slot(o->vk_output, req.slot, &frame, &slot_res);
        if (st == GB_WALL_VK_FRAME_REPLAN && o->transition) {
            const struct gb_wall_vk_frame *recovered = nullptr;
            uint8_t *rb_ptr = frame.composition_readback;
            size_t rb_sz = frame.composition_readback_size;
            if (!gb_wall_transition_recover_analytic(o->transition, &recovered) || !recovered) {
                st = GB_WALL_VK_FRAME_FATAL;
            } else {
                frame = *recovered;
                frame.backdrop = req.crop.x1 ? &crop : nullptr;
                frame.composition_readback = rb_ptr;
                frame.composition_readback_size = rb_sz;
                st = gb_wall_vk_output_render_slot(o->vk_output, req.slot, &frame, &slot_res);
                if (st == GB_WALL_VK_FRAME_REPLAN)
                    st = GB_WALL_VK_FRAME_FATAL;
            }
        }
        reply->kind = GB_WALL_REPLY_STEP;
        reply->frame_status = st;
        if (st == GB_WALL_VK_FRAME_WAIT_MATERIAL)
            reply->missing_material_mask = gb_wall_vk_output_material_group(o->vk_output) &
                                           ~gb_wall_vk_renderer_material_ready(s->renderer);
        if (st == GB_WALL_VK_FRAME_OK) {
            if (o->transition)
                gb_wall_transition_commit(o->transition);
            if (write_preview &&
                !write_preview_frame_file(s->preview_dir_fd, req.preview_frame_index,
                                          o->preview_pixels, o->preview_bytes))
                return -EIO;
            if (slot_res.noop)
                reply->flags |= GB_WALL_REPLY_FLAG_NOOP;
            else if (crop.fd >= 0) {
                *out_fd = fcntl(crop.fd, F_DUPFD_CLOEXEC, 0);
                if (crop.dmabuf && *out_fd >= 0)
                    reply->flags |= GB_WALL_REPLY_FLAG_CROP_DMABUF;
            }
            reply->acquire_point = slot_res.acquire_point;
            reply->release_point = slot_res.release_point;
            memcpy(reply->damage, slot_res.damage, sizeof reply->damage);
        }
        fill_device_reply(s, reply);
        return st == GB_WALL_VK_FRAME_FATAL ? -EIO : 0;
    }

    case GB_WALL_OP_PROMOTE: {
        if (!s->renderer || *in_fd >= 0 || len != sizeof(struct gb_wall_req_slot))
            return -EPROTO;
        struct gb_wall_req_slot req = {};
        memcpy(&req, buf, sizeof req);
        struct wall_gpu_output *o = find_gpu_output(s, req.output_id);
        if (!o || !o->vk_output)
            return -ESTALE;
        clear_staged_current(o);
        gb_wall_transition_destroy(o->transition);
        o->transition = nullptr;
        gb_wall_vk_output_promote_slot(o->vk_output, req.slot);
        fill_device_reply(s, reply);
        return 0;
    }

    case GB_WALL_OP_ABORT_TRANSITION: {
        if (!s->renderer || *in_fd >= 0 || len != sizeof(struct gb_wall_req_slot))
            return -EPROTO;
        struct gb_wall_req_slot req = {};
        memcpy(&req, buf, sizeof req);
        struct wall_gpu_output *o = find_gpu_output(s, req.output_id);
        if (!o || !o->vk_output)
            return -ESTALE;
        clear_staged_current(o);
        gb_wall_transition_destroy(o->transition);
        o->transition = nullptr;
        gb_wall_vk_output_abort_transition(o->vk_output);
        fill_device_reply(s, reply);
        return 0;
    }
    }
    return -EPROTO;
}

static int run_prewarm_cli(const char *selector, const char *mask_arg)
{
    errno = 0;
    char *end = nullptr;
    unsigned long mask = strtoul(mask_arg, &end, 0);
    if (errno || end == mask_arg || *end || mask > UINT32_MAX)
        return 64;
    struct gb_wall_vk_renderer *r = nullptr;
    if (!gb_wall_vk_renderer_create_dmabuf(selector, &r))
        return 69;
    bool ok = gb_wall_vk_renderer_prepare_device(r);
    unsigned failed = ok ? gb_wall_vk_renderer_compile_material(r, (unsigned)mask, 1) : 1u;
    uint64_t val_errors = gb_wall_vk_renderer_destroy_checked(r);
    return (ok && failed == 0 && val_errors == 0) ? 0 : 70;
}

int main(int argc, char **argv)
{
    if (argc == 4 && strcmp(argv[1], "--prewarm") == 0)
        return run_prewarm_cli(argv[2], argv[3]);

    pid_t parent = 0;
    struct gb_worker_header h = {};
    struct gb_native_limits limits = {};
    uint8_t wire[GB_WORKER_LIMIT_BYTES] = {};
    if (gb_child_parent(argc, argv, &parent) || gb_child_bootstrap(parent, &h, wire, &limits) ||
        gb_get_u32(wire + 20) != GB_WORKER_GPU || gb_get_u64(wire) || gb_get_u32(wire + 16) ||
        !limits.resource_bytes || limits.resource_bytes > SIZE_MAX ||
        gb_get_u32(wire + 12) < GB_WALL_GPU_REPLY_WIRE)
        return 70;

    struct wall_gpu_service service = {
        .budget = (size_t)limits.resource_bytes,
        .preview_dir_fd = -1,
    };
    uint64_t epoch = h.epoch, sequence = 0;
    h.type = GB_WORKER_READY;
    h.status = 0;
    struct gb_wasm_error init_err = {.stage = GB_WASM_RUNTIME};
    if (gb_child_reply(&h, nullptr, 0, &init_err) < 0)
        return 70;

    uint8_t *buffer = nullptr;
    uint32_t capacity = 0;
    int exit_code = 70;
    for (;;) {
        uint8_t head[GB_WORKER_HEADER_BYTES];
        int in_fd = -1, out_fd = -1;
        int r = gb_child_receive_resource(head, sizeof head, &in_fd);
        if (r || gb_worker_decode(head, &h) || h.epoch != epoch || h.status ||
            sequence == UINT64_MAX || h.sequence != ++sequence || h.length > gb_get_u32(wire + 8)) {
            if (in_fd >= 0)
                close(in_fd);
            break;
        }
        if (h.type == GB_WORKER_STOP && !h.length && in_fd < 0) {
            exit_code = 0;
            break;
        }
        if ((h.type != GB_WORKER_INVOKE && h.type != GB_WORKER_RESOURCE) ||
            (h.type == GB_WORKER_RESOURCE) != (in_fd >= 0)) {
            if (in_fd >= 0)
                close(in_fd);
            break;
        }
        if (h.length && (!buffer || h.length > capacity)) {
            void *grown = realloc(buffer, h.length);
            if (!grown) {
                if (in_fd >= 0)
                    close(in_fd);
                break;
            }
            buffer = grown;
            capacity = h.length;
        }
        if (gb_child_receive_resource(buffer, h.length, nullptr) < 0) {
            if (in_fd >= 0)
                close(in_fd);
            break;
        }

        struct gb_wall_gpu_reply reply = {};
        reply.status = handle_request(&service, buffer, h.length, &in_fd, &out_fd, &reply);
        if (in_fd >= 0)
            close(in_fd);
        if (reply.status != 0 && out_fd >= 0) {
            close(out_fd);
            out_fd = -1;
        }

        uint8_t out_wire[GB_WALL_GPU_REPLY_WIRE];
        gb_put_u32(out_wire, (uint32_t)sizeof reply);
        memcpy(out_wire + 4, &reply, sizeof reply);
        h.status = 0;
        h.type = out_fd >= 0 ? GB_WORKER_RESOURCE : GB_WORKER_RESULT;
        r = out_fd >= 0 ? gb_child_reply_resource(&h, out_wire, sizeof out_wire, out_fd)
                        : gb_child_reply(&h, out_wire, sizeof out_wire, nullptr);
        if (out_fd >= 0)
            close(out_fd);
        if (r < 0)
            break;
    }

    for (size_t i = 0; i < service.output_count; ++i)
        destroy_gpu_output_entry(&service.outputs[i]);
    free(service.outputs);
    gb_gpu_feedback_destroy(&service.root_feedback);
    uint64_t val_errors = gb_wall_vk_renderer_destroy_checked(service.renderer);
    if (val_errors)
        fprintf(stderr, "[Vulkan] Validation failed: %llu errors.\n",
                (unsigned long long)val_errors);
    if (service.preview_dir_fd >= 0)
        close(service.preview_dir_fd);
    free(buffer);
    return (exit_code == 0 && val_errors == 0) ? 0 : 70;
}
