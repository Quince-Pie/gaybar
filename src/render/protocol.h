#ifndef GAYBAR_RENDER_PROTOCOL_H
#define GAYBAR_RENDER_PROTOCOL_H
#include "damage.h"
#include "protocol/caret.h"
#include "text.h"
#include "worker/wire.h"
#include <errno.h>
#include <string.h>
#ifdef __cplusplus
#define gb_render_ckd_add(out, a, b) __builtin_add_overflow((a), (b), (out))
#define gb_render_ckd_mul(out, a, b) __builtin_mul_overflow((a), (b), (out))
#else
#include <stdckdint.h>
#define gb_render_ckd_add(out, a, b) ckd_add((out), (a), (b))
#define gb_render_ckd_mul(out, a, b) ckd_mul((out), (a), (b))
#endif
enum {
    GB_RENDER_SCENE_LOAD = 0x314c5347,     /* GSL1, resource request */
    GB_RENDER_SCENE_PATCH = 0x32505347,    /* GSP2, inline same-topology patch */
    GB_RENDER_SCENE_FRAME = 0x36465347,    /* GSF6, includes glass appearance and feedback */
    GB_RENDER_GRAPHITE_FRAME = 0x34464747, /* GGF4. Slot at 24, reserved zero at 48. */
    GB_RENDER_SCENE_MEASURE = 0x314d5347,  /* GSM1, 40-byte geometry-only root measure */
    GB_RENDER_SCENE_DROP = 0x31445347,     /* GSD1, inline request */
    GB_RENDER_SCENE_ABORT = 0x31415347,    /* GSA1, discard only the staged revision */
    GB_RENDER_SCENE_BACKDROP = 0x31425347, /* GSB1, bind/update/detach output wallpaper backdrop */
    GB_RENDER_PIXELS_LOAD = 0x314c5047,    /* GPL1, sealed GPI1 resource */
    GB_RENDER_PIXELS_DROP = 0x31445047,    /* GPD1, retire resource name */
    GB_RENDER_RASTER_ARENA = 0x31415247,   /* GRA1, sealed dynamic software destination */
    GB_RENDER_CHANNEL_LIMITS = 0x314c4347, /* GCL1, next invocation/reply ceilings */
    GB_RENDER_META_BYTES = 24,
    GB_RENDER_MEASURE_BYTES = 40,
    GB_RENDER_BACKDROP_BYTES = 64,
    GB_RENDER_PATCH_BYTES = 40,
    GB_RENDER_PATCH_OP_BYTES = 16,
    GB_RENDER_PATCH_VISUAL_BYTES = 544,
    GB_RENDER_PATCH_SCROLL_BYTES = 16,
    GB_RENDER_PATCH_FOLLOWER_BYTES = 16,
    GB_RENDER_FRAME_BYTES = 160,
    GB_RENDER_FRAME_CROP_BYTES = 32,
    GB_RENDER_FRAME_CROP = 1,
    GB_RENDER_FRAME_CROP_DMA = 2,
    GB_RENDER_REPLY_BYTES = 56,
    GB_RENDER_REGIONS_FOOTER_BYTES = 12,
    GB_RENDER_REGION_RECT_BYTES = 16
};
enum : uint8_t {
    GB_PATCH_TEXT = 1,
    GB_PATCH_BG = 2,
    GB_PATCH_VISUAL = 3,
    GB_PATCH_SCROLL = 4,
    GB_PATCH_FOLLOWER = 5
};
enum : uint8_t { GB_PATCH_BG_CLEAR_VISUAL = 1u };
static inline int gb_render_channel_change(const uint8_t *p, uint32_t n, int fd, uint8_t *wire,
                                           uint32_t minimum_reply)
{
    if (n != 16 || fd >= 0 || gb_get_u32(p + 4) != 16 ||
        gb_get_u32(p + 8) < GB_RENDER_FRAME_BYTES || gb_get_u32(p + 12) < minimum_reply)
        return -EPROTO;
    gb_put_u32(wire + 8, gb_get_u32(p + 8));
    gb_put_u32(wire + 12, gb_get_u32(p + 12));
    return 0;
}
enum : uint32_t {
    GB_RENDER_HIT_IMAGE = 1,
    GB_RENDER_CARET = 2,
    GB_RENDER_DAMAGE = 4,
    GB_RENDER_FENCE_ERROR = 8,
    GB_RENDER_ANIMATING = 16,
    GB_RENDER_REGIONS = 32,
    GB_RENDER_GLASS_CACHED_SDF = 64
};
enum : uint32_t { GB_RENDER_REGIONS_INPUT_OVERFLOW = 1u, GB_RENDER_REGIONS_OPAQUE_OVERFLOW = 2u };
struct gb_render_region_rect {
    int32_t u0, v0, u1, v1;
};
static inline bool gb_render_region_rect_valid(struct gb_render_region_rect r)
{
    return r.u0 < r.u1 && r.v0 < r.v1;
}
static inline void gb_render_region_rect_write(uint8_t *p, struct gb_render_region_rect r)
{
    gb_put_u32(p, (uint32_t)r.u0);
    gb_put_u32(p + 4, (uint32_t)r.v0);
    gb_put_u32(p + 8, (uint32_t)r.u1);
    gb_put_u32(p + 12, (uint32_t)r.v1);
}
static inline struct gb_render_region_rect gb_render_region_rect_read(const uint8_t *p)
{
    struct gb_render_region_rect r = {(int32_t)gb_get_u32(p), (int32_t)gb_get_u32(p + 4),
                                      (int32_t)gb_get_u32(p + 8), (int32_t)gb_get_u32(p + 12)};
    return r;
}
struct gb_render_result {
    uint64_t sequence, scene, revision, node;
    union {
        uint64_t offset;       /* Diagnostic byte offset without HIT_IMAGE. */
        uint64_t hit_geometry; /* Successful immutable geometry identity with HIT_IMAGE. */
    };
    int error;
    uint32_t unresolved, flags;
    struct gb_cursor_rect cursor;
    struct gb_bytes positions;
    struct gb_damage damage;
    struct gb_bytes input_regions, opaque_regions;
    uint32_t region_flags;
};
/* All invocation results use this one record. Logical failures are negative
 * Linux errnos in the body; the worker transport remains usable. Transport
 * failures still terminate the worker and retain leases through CLOSED. */
static inline void gb_render_result_write(uint8_t bytes[GB_RENDER_REPLY_BYTES],
                                          const struct gb_render_result *result)
{
    memset(bytes, 0, GB_RENDER_REPLY_BYTES);
    gb_put_u32(bytes, GB_RENDER_REPLY_BYTES - 4);
    gb_put_u32(bytes + 4, (uint32_t)result->error);
    gb_put_u64(bytes + 8, result->sequence);
    gb_put_u64(bytes + 16, result->scene);
    gb_put_u64(bytes + 24, result->revision);
    gb_put_u64(bytes + 32, result->node);
    gb_put_u32(bytes + 40, result->unresolved);
    gb_put_u32(bytes + 44, result->flags);
    gb_put_u64(bytes + 48,
               result->flags & GB_RENDER_HIT_IMAGE ? result->hit_geometry : result->offset);
}
static inline int gb_render_result_read(const uint8_t *bytes, uint32_t length, uint64_t sequence,
                                        struct gb_render_result *out)
{
    if (!bytes || !out || length < GB_RENDER_REPLY_BYTES || gb_get_u32(bytes) != length - 4 ||
        (gb_get_u32(bytes + 44) &
         ~(uint32_t)(GB_RENDER_HIT_IMAGE | GB_RENDER_CARET | GB_RENDER_DAMAGE |
                     GB_RENDER_FENCE_ERROR | GB_RENDER_ANIMATING | GB_RENDER_REGIONS |
                     GB_RENDER_GLASS_CACHED_SDF)) ||
        !sequence || gb_get_u64(bytes + 8) != sequence)
        return -EPROTO;
    int32_t error = (int32_t)gb_get_u32(bytes + 4);
    uint32_t flags = gb_get_u32(bytes + 44);
    if (error > 0 || error < -4095 ||
        (error && (gb_get_u32(bytes + 40) || (flags & ~(uint32_t)GB_RENDER_FENCE_ERROR))))
        return -EPROTO;
    if ((flags & GB_RENDER_FENCE_ERROR) &&
        (!error || flags != GB_RENDER_FENCE_ERROR || length != GB_RENDER_REPLY_BYTES ||
         !gb_get_u64(bytes + 16) || !gb_get_u64(bytes + 24) || !gb_get_u64(bytes + 32) ||
         !gb_get_u64(bytes + 48)))
        return -EPROTO;
    if ((flags & GB_RENDER_GLASS_CACHED_SDF) &&
        (!gb_get_u64(bytes + 16) || !gb_get_u64(bytes + 24)))
        return -EPROTO;
    if ((flags & GB_RENDER_HIT_IMAGE) &&
        (!gb_get_u64(bytes + 16) || !gb_get_u64(bytes + 24) || !gb_get_u64(bytes + 48)))
        return -EPROTO;
    struct gb_bytes input_regions = {};
    struct gb_bytes opaque_regions = {};
    uint32_t region_flags = 0;
    if (flags & GB_RENDER_REGIONS) {
        if (!gb_get_u64(bytes + 16) || !gb_get_u64(bytes + 24) ||
            length < GB_RENDER_REPLY_BYTES + GB_RENDER_REGIONS_FOOTER_BYTES)
            return -EPROTO;
        uint32_t input_count = gb_get_u32(bytes + length - 12);
        uint32_t opaque_count = gb_get_u32(bytes + length - 8);
        region_flags = gb_get_u32(bytes + length - 4);
        if (region_flags &
            ~(uint32_t)(GB_RENDER_REGIONS_INPUT_OVERFLOW | GB_RENDER_REGIONS_OPAQUE_OVERFLOW))
            return -EPROTO;
        uint32_t input_bytes = 0, opaque_bytes = 0, rect_bytes = 0, trailer_bytes = 0,
                 min_length = 0;
        if (gb_render_ckd_mul(&input_bytes, input_count, (uint32_t)GB_RENDER_REGION_RECT_BYTES) ||
            gb_render_ckd_mul(&opaque_bytes, opaque_count, (uint32_t)GB_RENDER_REGION_RECT_BYTES) ||
            gb_render_ckd_add(&rect_bytes, input_bytes, opaque_bytes) ||
            gb_render_ckd_add(&trailer_bytes, rect_bytes,
                              (uint32_t)GB_RENDER_REGIONS_FOOTER_BYTES) ||
            gb_render_ckd_add(&min_length, (uint32_t)GB_RENDER_REPLY_BYTES, trailer_bytes) ||
            length < min_length)
            return -EPROTO;
        length -= trailer_bytes;
        const uint8_t *region_base = bytes + length;
        for (uint32_t i = 0; i < rect_bytes; i += GB_RENDER_REGION_RECT_BYTES) {
            if (!gb_render_region_rect_valid(gb_render_region_rect_read(region_base + i)))
                return -EPROTO;
        }
        input_regions.data = input_bytes ? region_base : nullptr;
        input_regions.length = input_bytes;
        opaque_regions.data = opaque_bytes ? region_base + input_bytes : nullptr;
        opaque_regions.length = opaque_bytes;
    }
    struct gb_damage damage = {.count = GB_DAMAGE_FULL};
    if (flags & GB_RENDER_DAMAGE) {
        if (!gb_get_u64(bytes + 16) || !gb_get_u64(bytes + 24) ||
            length < GB_RENDER_REPLY_BYTES + 4)
            return -EPROTO;
        damage.count = gb_get_u32(bytes + length - 4);
        if (damage.count > GB_DAMAGE_RECTS ||
            length < GB_RENDER_REPLY_BYTES + 4 + 16 * damage.count)
            return -EPROTO;
        length -= 4 + 16 * damage.count;
        for (uint32_t i = 0; i < damage.count; ++i) {
            const uint8_t *p = bytes + length + 16 * i;
            damage.rects[i] =
                (struct gb_damage_rect){(int32_t)gb_get_u32(p), (int32_t)gb_get_u32(p + 4),
                                        (int32_t)gb_get_u32(p + 8), (int32_t)gb_get_u32(p + 12)};
        }
        if (!gb_damage_valid(&damage, INT32_MAX, INT32_MAX))
            return -EPROTO;
    }
    struct gb_cursor_rect caret = {};
    struct gb_bytes positions = {};
    if (flags & GB_RENDER_CARET) {
        if (!gb_get_u64(bytes + 16) || !gb_get_u64(bytes + 24) ||
            length < GB_RENDER_REPLY_BYTES + 16 || (length - GB_RENDER_REPLY_BYTES - 16) % 24)
            return -EPROTO;
        caret = gb_cursor_rect_read(bytes + GB_RENDER_REPLY_BYTES);
        if (!gb_cursor_rect_valid(caret))
            return -EPROTO;
        positions = (struct gb_bytes){bytes + GB_RENDER_REPLY_BYTES + 16,
                                      length - GB_RENDER_REPLY_BYTES - 16};
        uint64_t prev = 0;
        for (uint32_t i = 0; i < positions.length; i += 24) {
            uint64_t seat = gb_get_u64(positions.data + i);
            if (seat <= prev || !gb_cursor_rect_valid(gb_cursor_rect_read(positions.data + i + 8)))
                return -EPROTO;
            prev = seat;
        }
    } else if (length != GB_RENDER_REPLY_BYTES)
        return -EPROTO;
    *out = (struct gb_render_result){.sequence = sequence,
                                     .scene = gb_get_u64(bytes + 16),
                                     .revision = gb_get_u64(bytes + 24),
                                     .node = gb_get_u64(bytes + 32),
                                     .error = error,
                                     .unresolved = gb_get_u32(bytes + 40),
                                     .flags = flags,
                                     .cursor = caret,
                                     .positions = positions,
                                     .damage = damage,
                                     .input_regions = input_regions,
                                     .opaque_regions = opaque_regions,
                                     .region_flags = region_flags};
    if (out->flags & GB_RENDER_HIT_IMAGE)
        out->hit_geometry = gb_get_u64(bytes + 48);
    else
        out->offset = gb_get_u64(bytes + 48);
    return 0;
}
static inline int gb_render_scene_meta(uint8_t bytes[GB_RENDER_META_BYTES], uint32_t operation,
                                       uint64_t scene, uint64_t revision)
{
    if (!bytes || !scene || !revision ||
        (operation != GB_RENDER_SCENE_LOAD && operation != GB_RENDER_SCENE_DROP &&
         operation != GB_RENDER_SCENE_ABORT))
        return -EINVAL;
    gb_put_u32(bytes, operation);
    gb_put_u32(bytes + 4, GB_RENDER_META_BYTES);
    gb_put_u64(bytes + 8, scene);
    gb_put_u64(bytes + 16, revision);
    return 0;
}
static inline int gb_render_scene_measure(uint8_t bytes[GB_RENDER_MEASURE_BYTES], uint64_t scene,
                                          uint64_t revision, uint32_t max_width,
                                          uint32_t max_height, gb_raster_scale scale)
{
    if (!bytes || !scene || !revision || !max_width || !max_height || !gb_scale_canonical(scale) ||
        !gb_scale_extent(scale, max_width) || !gb_scale_extent(scale, max_height))
        return -EINVAL;
    gb_put_u32(bytes, GB_RENDER_SCENE_MEASURE);
    gb_put_u32(bytes + 4, GB_RENDER_MEASURE_BYTES);
    gb_put_u64(bytes + 8, scene);
    gb_put_u64(bytes + 16, revision);
    gb_put_u32(bytes + 24, max_width);
    gb_put_u32(bytes + 28, max_height);
    gb_put_u64(bytes + 32, scale);
    return 0;
}
static inline void gb_render_measure_unpack(uint64_t node, uint32_t *width, uint32_t *height)
{
    if (width)
        *width = (uint32_t)(node >> 32);
    if (height)
        *height = (uint32_t)node;
}
static inline int gb_render_scene_backdrop(uint8_t bytes[GB_RENDER_BACKDROP_BYTES], uint64_t scene,
                                           const struct gb_surface_backdrop *backdrop)
{
    if (!bytes || !scene || !backdrop)
        return -EINVAL;
    if (backdrop->revision) {
        if (!backdrop->wall_px_w || !backdrop->wall_px_h || !backdrop->wall_wl_w ||
            !backdrop->wall_wl_h || !gb_scale_canonical(backdrop->wall_scale) ||
            !isfinite(backdrop->bar_wl_x) || !isfinite(backdrop->bar_wl_y))
            return -EINVAL;
    } else if (backdrop->wall_px_w || backdrop->wall_px_h || backdrop->wall_wl_w ||
               backdrop->wall_wl_h || backdrop->wall_scale || backdrop->bar_wl_x != 0.0 ||
               backdrop->bar_wl_y != 0.0) {
        return -EINVAL;
    }
    memset(bytes, 0, GB_RENDER_BACKDROP_BYTES);
    gb_put_u32(bytes, GB_RENDER_SCENE_BACKDROP);
    gb_put_u32(bytes + 4, GB_RENDER_BACKDROP_BYTES);
    gb_put_u64(bytes + 8, scene);
    gb_put_u64(bytes + 16, backdrop->revision);
    gb_put_u32(bytes + 24, backdrop->wall_px_w);
    gb_put_u32(bytes + 28, backdrop->wall_px_h);
    gb_put_u32(bytes + 32, backdrop->wall_wl_w);
    gb_put_u32(bytes + 36, backdrop->wall_wl_h);
    gb_put_u64(bytes + 40, backdrop->wall_scale);
    memcpy(bytes + 48, &backdrop->bar_wl_x, 8);
    memcpy(bytes + 56, &backdrop->bar_wl_y, 8);
    return 0;
}
static inline int gb_render_decode_backdrop(const uint8_t *bytes, uint32_t length,
                                            uint64_t *scene_out, struct gb_surface_backdrop *out)
{
    if (!bytes || !scene_out || !out || length != GB_RENDER_BACKDROP_BYTES ||
        gb_get_u32(bytes) != GB_RENDER_SCENE_BACKDROP ||
        gb_get_u32(bytes + 4) != GB_RENDER_BACKDROP_BYTES)
        return -EPROTO;
    uint64_t scene = gb_get_u64(bytes + 8);
    if (!scene)
        return -EPROTO;
    struct gb_surface_backdrop b = {
        .fd = -1,
        .revision = gb_get_u64(bytes + 16),
        .wall_px_w = gb_get_u32(bytes + 24),
        .wall_px_h = gb_get_u32(bytes + 28),
        .wall_wl_w = gb_get_u32(bytes + 32),
        .wall_wl_h = gb_get_u32(bytes + 36),
        .wall_scale = gb_get_u64(bytes + 40),
    };
    memcpy(&b.bar_wl_x, bytes + 48, 8);
    memcpy(&b.bar_wl_y, bytes + 56, 8);
    if (b.revision) {
        if (!b.wall_px_w || !b.wall_px_h || !b.wall_wl_w || !b.wall_wl_h ||
            !gb_scale_canonical(b.wall_scale) || !isfinite(b.bar_wl_x) || !isfinite(b.bar_wl_y))
            return -EINVAL;
    } else if (b.wall_px_w || b.wall_px_h || b.wall_wl_w || b.wall_wl_h || b.wall_scale ||
               b.bar_wl_x != 0.0 || b.bar_wl_y != 0.0) {
        return -EINVAL;
    }
    *scene_out = scene;
    *out = b;
    return 0;
}
/* Pixel commands use the resource identity in the scene word and zero in the
 * revision word, including replies. Names are never reused within one worker
 * epoch. DROP removes lookup authority; previously bound scenes retain pixels. */
static inline int gb_render_pixels_meta(uint8_t bytes[GB_RENDER_META_BYTES], uint32_t operation,
                                        uint64_t resource)
{
    if (!bytes || !resource ||
        (operation != GB_RENDER_PIXELS_LOAD && operation != GB_RENDER_PIXELS_DROP))
        return -EINVAL;
    gb_put_u32(bytes, operation);
    gb_put_u32(bytes + 4, GB_RENDER_META_BYTES);
    gb_put_u64(bytes + 8, resource);
    gb_put_u64(bytes + 16, 0);
    return 0;
}
static inline bool gb_render_glass_valid(const struct gb_surface_face *f, gb_raster_scale scale)
{
    if (f->delegated &&
        (!f->layout || !f->material.kind || f->backdrop.revision || f->crop.rect.x1))
        return false;
    if (f->layout && (!gb_scale_canonical(f->ui_scale) || !gb_scale_canonical(f->backing) ||
                      gb_scale_combine(f->backing, f->ui_scale) != scale))
        return false;
    const struct gb_glass_feedback *p = &f->feedback;
    if (!isfinite(f->material.tint_amount) || f->material.tint_amount < 0 ||
        f->material.tint_amount > 1 || p->contact > GB_GLASS_DOWN || !isfinite(p->x) ||
        !isfinite(p->y) || !isfinite(p->press_x) || !isfinite(p->press_y) || !isfinite(p->lift) ||
        p->lift < -0.25f || p->lift > 1.5f || !isfinite(p->glow) || p->glow < 0 || p->glow > 1 ||
        !isfinite(p->spread) || p->spread < 0 || p->spread > 4)
        return false;
    if (p->press_source && !f->layout)
        return false;
    if (p->contact == GB_GLASS_IDLE && (p->x != 0 || p->y != 0))
        return false;
    if (!f->material.kind)
        return !f->interactive && f->material.tint_amount == 0 && !p->contact && p->press_x == 0 &&
               p->press_y == 0 && p->lift == 0 && p->glow == 0 && p->spread == 0;
    return true;
}
static inline void gb_render_frame_write(uint8_t bytes[GB_RENDER_FRAME_BYTES], uint32_t op,
                                         const struct gb_text_geometry *target, uint64_t revision,
                                         uint64_t destination)
{
    struct gb_text_geometry t = *target;
    memset(bytes, 0, GB_RENDER_FRAME_BYTES);
    gb_put_u32(bytes, op);
    gb_put_u32(bytes + 4, GB_RENDER_FRAME_BYTES);
    gb_put_u64(bytes + 8, t.identity);
    gb_put_u64(bytes + 16, revision);
    gb_put_u64(bytes + 24, destination);
    gb_put_u32(bytes + 32, t.width);
    gb_put_u32(bytes + 36, t.height);
    /* A layout material needs both factors at full precision. Its
     * combined raster scale is implied by this word and backing at 104. */
    gb_put_u64(bytes + 40, t.face.layout ? t.face.ui_scale : t.scale);
    gb_put_u32(bytes + 48, t.stride);
    gb_put_u32(bytes + 52, t.background);
    gb_put_u32(bytes + 96, (uint32_t)t.face.material.kind | (t.face.layout ? 256u : 0u) |
                               ((uint32_t)t.face.feedback.contact << 9) |
                               (t.face.interactive ? 2048u : 0u) | (t.face.delegated ? 4096u : 0u));
    memcpy(bytes + 100, &t.face.material.radius, 4);
    gb_put_u64(bytes + 104, t.face.backing);
    gb_put_u32(bytes + 112, t.face.width);
    gb_put_u32(bytes + 116, t.face.height);
    memcpy(bytes + 120, &t.face.material.tint_amount, 4);
    memcpy(bytes + 124, &t.face.feedback.x, 4);
    memcpy(bytes + 128, &t.face.feedback.y, 4);
    memcpy(bytes + 132, &t.face.feedback.press_x, 4);
    memcpy(bytes + 136, &t.face.feedback.press_y, 4);
    memcpy(bytes + 140, &t.face.feedback.lift, 4);
    memcpy(bytes + 144, &t.face.feedback.glow, 4);
    memcpy(bytes + 148, &t.face.feedback.spread, 4);
    gb_put_u64(bytes + 152, t.face.feedback.press_source);
}
static inline int gb_render_scene_frame(uint8_t bytes[GB_RENDER_FRAME_BYTES],
                                        const struct gb_text_geometry *target, uint64_t revision)
{
    if (!bytes || !revision || gb_text_geometry_validate(target) || target->padding != 0 ||
        !gb_render_glass_valid(&target->face, target->scale))
        return -EINVAL;
    gb_render_frame_write(bytes, GB_RENDER_SCENE_FRAME, target, revision, target->offset);
    return 0;
}
static inline int gb_render_gpu_frame(uint8_t bytes[GB_RENDER_FRAME_BYTES],
                                      const struct gb_text_geometry *target, uint64_t revision,
                                      uint64_t slot)
{
    if (!bytes || !target || !target->identity || !revision || !slot || target->offset ||
        target->stride || target->padding != 0 || !gb_scale_canonical(target->scale) ||
        !target->pixel_width || !target->pixel_height ||
        !gb_render_glass_valid(&target->face, target->scale) ||
        gb_scale_extent(target->scale, target->width) != target->pixel_width ||
        gb_scale_extent(target->scale, target->height) != target->pixel_height)
        return -EINVAL;
    gb_render_frame_write(bytes, GB_RENDER_GRAPHITE_FRAME, target, revision, slot);
    return 0;
}
static inline void gb_render_frame_bases(uint8_t bytes[GB_RENDER_FRAME_BYTES], uint64_t buffer,
                                         uint64_t display)
{
    gb_put_u64(bytes + 76, buffer);
    gb_put_u64(bytes + 84, display);
}
static inline void gb_render_frame_anchor(uint8_t bytes[GB_RENDER_FRAME_BYTES],
                                          struct gb_text_anchor anchor, uint32_t count)
{
    uint32_t sub = bytes[75];
    gb_put_u64(bytes + 56, anchor.identity);
    gb_put_u32(bytes + 64, anchor.byte);
    gb_put_u32(bytes + 68, anchor.spaces);
    gb_put_u32(bytes + 72, (count & 0x00ffffffu) | (sub << 24));
}
static inline int gb_render_frame_set_subpixel(uint8_t bytes[GB_RENDER_FRAME_BYTES],
                                               uint32_t subpixel)
{
    if (!bytes || subpixel > GB_SUBPIXEL_VERTICAL_BGR)
        return -EINVAL;
    bytes[75] = (uint8_t)(subpixel + 1u);
    return 0;
}
static inline bool gb_render_frame_has_subpixel(const uint8_t bytes[GB_RENDER_FRAME_BYTES],
                                                uint32_t *out)
{
    if (!bytes)
        return false;
    uint32_t raw = bytes[75];
    if (!raw || raw > GB_SUBPIXEL_VERTICAL_BGR + 1u)
        return false;
    if (out)
        *out = raw - 1u;
    return true;
}
static inline uint32_t gb_render_frame_flags(const uint8_t bytes[GB_RENDER_FRAME_BYTES])
{
    return bytes ? gb_get_u32(bytes + 92) : 0;
}
static inline int gb_render_frame_set_flags(uint8_t bytes[GB_RENDER_FRAME_BYTES], uint32_t flags)
{
    if (!bytes || flags)
        return -EINVAL;
    gb_put_u32(bytes + 92, 0);
    return 0;
}
/* A crop belongs to one draw. The bound full image supplies the immutable
 * output geometry and remains available for other frames and recovery. */
static inline void gb_render_frame_crop(uint8_t *bytes, uint64_t base, uint64_t revision,
                                        struct wm_backdrop_rect crop, bool dma)
{
    gb_put_u32(bytes + 92, GB_RENDER_FRAME_CROP | (dma ? GB_RENDER_FRAME_CROP_DMA : 0));
    uint8_t *p = bytes + GB_RENDER_FRAME_BYTES;
    gb_put_u64(p, base);
    gb_put_u64(p + 8, revision);
    gb_put_u32(p + 16, crop.x0);
    gb_put_u32(p + 20, crop.y0);
    gb_put_u32(p + 24, crop.x1);
    gb_put_u32(p + 28, crop.y1);
}
static inline int gb_render_frame_target(const uint8_t bytes[GB_RENDER_FRAME_BYTES],
                                         struct gb_text_geometry *out)
{
    struct gb_text_geometry target = {.offset = gb_get_u64(bytes + 24),
                                      .identity = gb_get_u64(bytes + 8),
                                      .width = gb_get_u32(bytes + 32),
                                      .height = gb_get_u32(bytes + 36),
                                      .stride = gb_get_u32(bytes + 48),
                                      .scale = gb_get_u64(bytes + 40),
                                      .background = gb_get_u32(bytes + 52)};
    uint32_t face = gb_get_u32(bytes + 96);
    target.face.material.kind = (enum gb_material_kind)(face & 255u);
    target.face.layout = (face & 256u) != 0;
    memcpy(&target.face.material.radius, bytes + 100, 4);
    target.face.backing = gb_get_u64(bytes + 104);
    if (target.face.layout) {
        target.face.ui_scale = target.scale;
        if (!gb_scale_canonical(target.scale) || !gb_scale_canonical(target.face.backing))
            return -EINVAL;
        target.scale = gb_scale_combine(target.face.backing, target.face.ui_scale);
    }
    target.face.width = gb_get_u32(bytes + 112);
    target.face.height = gb_get_u32(bytes + 116);
    target.face.interactive = (face & 2048u) != 0;
    target.face.delegated = (face & 4096u) != 0;
    target.face.feedback.contact = (enum gb_glass_contact)((face & ~6144u) >> 9);
    memcpy(&target.face.material.tint_amount, bytes + 120, 4);
    memcpy(&target.face.feedback.x, bytes + 124, 4);
    memcpy(&target.face.feedback.y, bytes + 128, 4);
    memcpy(&target.face.feedback.press_x, bytes + 132, 4);
    memcpy(&target.face.feedback.press_y, bytes + 136, 4);
    memcpy(&target.face.feedback.lift, bytes + 140, 4);
    memcpy(&target.face.feedback.glow, bytes + 144, 4);
    memcpy(&target.face.feedback.spread, bytes + 148, 4);
    target.face.feedback.press_source = gb_get_u64(bytes + 152);
    if ((target.face.delegated && (gb_get_u32(bytes + 92) & GB_RENDER_FRAME_CROP)) ||
        !gb_render_glass_valid(&target.face, target.scale) ||
        target.face.material.kind > GB_MATERIAL_CLEAR_DARK_INACTIVE ||
        !isfinite(target.face.material.radius) ||
        (target.face.material.radius < 0 && target.face.material.radius != -1) ||
        (face && (!target.face.material.kind || !gb_scale_canonical(target.face.backing) ||
                  !target.face.width || !target.face.height || target.face.width > INT32_MAX ||
                  target.face.height > INT32_MAX)))
        return -EINVAL;
    if (gb_get_u32(bytes) == GB_RENDER_GRAPHITE_FRAME) {
        if (!target.identity || !target.offset || target.stride ||
            !gb_scale_canonical(target.scale))
            return -EINVAL;
        target.offset = 0;
        target.pixel_width = gb_scale_extent(target.scale, target.width);
        target.pixel_height = gb_scale_extent(target.scale, target.height);
        if (!target.pixel_width || !target.pixel_height)
            return -ERANGE;
        *out = target;
        return 0;
    }
    int r = gb_text_geometry_resolve(&target);
    if (!r)
        *out = target;
    return r;
}
/* Same-topology incremental scene patch (GSP2). Header (40 B) followed by
 * op_count 8-byte-aligned records. All reserved bytes, flags and padding must
 * be zero. */
struct gb_render_patch_header {
    uint64_t scene, revision, base_revision;
    uint32_t total_length, op_count, flags;
};
struct gb_render_patch_scroll {
    double x, y;
};
struct gb_render_patch_follower {
    uint64_t target_box; /* UINT64_MAX detaches. */
    uint32_t tau_usec;
};
struct gb_render_patch_op {
    uint64_t node;
    uint8_t kind, flags;
    uint32_t param;
    union {
        struct gb_bytes text;
        struct gb_bytes visual;
        struct gb_render_patch_scroll scroll;
        struct gb_render_patch_follower follower;
    };
};
static inline bool gb_render_f64_nonneg(double v)
{
    static_assert(sizeof(double) == sizeof(uint64_t));
    uint64_t bits = 0;
    memcpy(&bits, &v, sizeof(bits));
    return (bits & UINT64_C(0x7ff0000000000000)) != UINT64_C(0x7ff0000000000000) && v >= 0.0;
}
static inline void gb_render_put_f64(uint8_t *p, double v)
{
    static_assert(sizeof(double) == sizeof(uint64_t));
    uint64_t bits = 0;
    memcpy(&bits, &v, sizeof(bits));
    gb_put_u64(p, bits);
}
static inline double gb_render_get_f64(const uint8_t *p)
{
    static_assert(sizeof(double) == sizeof(uint64_t));
    uint64_t bits = gb_get_u64(p);
    double v = 0.0;
    memcpy(&v, &bits, sizeof(v));
    return v;
}
static inline int gb_render_patch_header_write(uint8_t bytes[GB_RENDER_PATCH_BYTES],
                                               const struct gb_render_patch_header *h)
{
    if (!bytes || !h || !h->scene || !h->revision || !h->base_revision ||
        h->revision <= h->base_revision || h->total_length < GB_RENDER_PATCH_BYTES ||
        (h->total_length & 7u) || h->flags ||
        (!h->op_count && h->total_length != GB_RENDER_PATCH_BYTES))
        return -EINVAL;
    uint32_t min_ops_bytes = 0, min_total = 0;
    if (gb_render_ckd_mul(&min_ops_bytes, h->op_count, (uint32_t)GB_RENDER_PATCH_OP_BYTES) ||
        gb_render_ckd_add(&min_total, (uint32_t)GB_RENDER_PATCH_BYTES, min_ops_bytes) ||
        h->total_length < min_total)
        return -EINVAL;
    gb_put_u32(bytes, GB_RENDER_SCENE_PATCH);
    gb_put_u32(bytes + 4, h->total_length);
    gb_put_u64(bytes + 8, h->scene);
    gb_put_u64(bytes + 16, h->revision);
    gb_put_u64(bytes + 24, h->base_revision);
    gb_put_u32(bytes + 32, h->op_count);
    gb_put_u32(bytes + 36, h->flags);
    return 0;
}
static inline int gb_render_patch_header_read(const uint8_t *bytes, uint32_t length,
                                              struct gb_render_patch_header *out)
{
    if (!bytes || !out || length < GB_RENDER_PATCH_BYTES || (length & 7u) ||
        gb_get_u32(bytes) != GB_RENDER_SCENE_PATCH || gb_get_u32(bytes + 4) != length)
        return -EPROTO;
    struct gb_render_patch_header h = {.scene = gb_get_u64(bytes + 8),
                                       .revision = gb_get_u64(bytes + 16),
                                       .base_revision = gb_get_u64(bytes + 24),
                                       .total_length = length,
                                       .op_count = gb_get_u32(bytes + 32),
                                       .flags = gb_get_u32(bytes + 36)};
    if (!h.scene || !h.revision || !h.base_revision || h.revision <= h.base_revision || h.flags ||
        (!h.op_count && length != GB_RENDER_PATCH_BYTES))
        return -EPROTO;
    uint32_t min_ops_bytes = 0, min_total = 0;
    if (gb_render_ckd_mul(&min_ops_bytes, h.op_count, (uint32_t)GB_RENDER_PATCH_OP_BYTES) ||
        gb_render_ckd_add(&min_total, (uint32_t)GB_RENDER_PATCH_BYTES, min_ops_bytes) ||
        length < min_total)
        return -EPROTO;
    *out = h;
    return 0;
}
static inline int gb_render_patch_op_size(const struct gb_render_patch_op *op, uint32_t *out_bytes)
{
    if (!op || !out_bytes)
        return -EINVAL;
    switch (op->kind) {
    case GB_PATCH_TEXT: {
        if (op->flags || (op->text.length && !op->text.data) ||
            (op->param && op->param != op->text.length))
            return -EINVAL;
        uint32_t padded = 0, total = 0;
        if (gb_render_ckd_add(&padded, op->text.length, 7u))
            return -EOVERFLOW;
        padded &= ~7u;
        if (gb_render_ckd_add(&total, (uint32_t)GB_RENDER_PATCH_OP_BYTES, padded))
            return -EOVERFLOW;
        *out_bytes = total;
        return 0;
    }
    case GB_PATCH_BG:
        if (op->flags & ~(uint8_t)GB_PATCH_BG_CLEAR_VISUAL)
            return -EINVAL;
        *out_bytes = GB_RENDER_PATCH_OP_BYTES;
        return 0;
    case GB_PATCH_VISUAL:
        if (op->flags || !op->visual.data || op->visual.length != GB_RENDER_PATCH_VISUAL_BYTES)
            return -EINVAL;
        *out_bytes = GB_RENDER_PATCH_OP_BYTES + GB_RENDER_PATCH_VISUAL_BYTES;
        return 0;
    case GB_PATCH_SCROLL:
        if (op->flags || op->param || !gb_render_f64_nonneg(op->scroll.x) ||
            !gb_render_f64_nonneg(op->scroll.y))
            return -EINVAL;
        *out_bytes = GB_RENDER_PATCH_OP_BYTES + GB_RENDER_PATCH_SCROLL_BYTES;
        return 0;
    case GB_PATCH_FOLLOWER:
        if (op->flags || op->param)
            return -EINVAL;
        *out_bytes = GB_RENDER_PATCH_OP_BYTES + GB_RENDER_PATCH_FOLLOWER_BYTES;
        return 0;
    default:
        return -EINVAL;
    }
}
static inline int gb_render_patch_op_write(uint8_t *bytes, uint32_t capacity,
                                           const struct gb_render_patch_op *op, uint32_t *written)
{
    if (!bytes)
        return -EINVAL;
    uint32_t size = 0;
    int r = gb_render_patch_op_size(op, &size);
    if (r)
        return r;
    if (size > capacity)
        return -ENOSPC;
    bytes[0] = op->kind;
    bytes[1] = op->flags;
    bytes[2] = 0;
    bytes[3] = 0;
    gb_put_u32(bytes + 4, op->kind == GB_PATCH_TEXT ? op->text.length : op->param);
    gb_put_u64(bytes + 8, op->node);
    switch (op->kind) {
    case GB_PATCH_TEXT:
        if (op->text.length)
            memcpy(bytes + GB_RENDER_PATCH_OP_BYTES, op->text.data, op->text.length);
        if (size > GB_RENDER_PATCH_OP_BYTES + op->text.length)
            memset(bytes + GB_RENDER_PATCH_OP_BYTES + op->text.length, 0,
                   size - GB_RENDER_PATCH_OP_BYTES - op->text.length);
        break;
    case GB_PATCH_BG:
        break;
    case GB_PATCH_VISUAL:
        memcpy(bytes + GB_RENDER_PATCH_OP_BYTES, op->visual.data, GB_RENDER_PATCH_VISUAL_BYTES);
        break;
    case GB_PATCH_SCROLL:
        gb_render_put_f64(bytes + GB_RENDER_PATCH_OP_BYTES, op->scroll.x);
        gb_render_put_f64(bytes + GB_RENDER_PATCH_OP_BYTES + 8, op->scroll.y);
        break;
    case GB_PATCH_FOLLOWER:
        gb_put_u64(bytes + GB_RENDER_PATCH_OP_BYTES, op->follower.target_box);
        gb_put_u32(bytes + GB_RENDER_PATCH_OP_BYTES + 8, op->follower.tau_usec);
        gb_put_u32(bytes + GB_RENDER_PATCH_OP_BYTES + 12, 0);
        break;
    default:
        return -EINVAL;
    }
    if (written)
        *written = size;
    return 0;
}
static inline int gb_render_patch_op_decode(const uint8_t *bytes, uint32_t remaining,
                                            struct gb_render_patch_op *out, uint32_t *consumed,
                                            bool checked)
{
    if (checked && (!bytes || !out || !consumed))
        return -EINVAL;
    if (checked &&
        (remaining < GB_RENDER_PATCH_OP_BYTES || (remaining & 7u) || bytes[2] || bytes[3]))
        return -EPROTO;
    uint8_t kind = bytes[0], flags = bytes[1];
    uint32_t param = gb_get_u32(bytes + 4);
    uint64_t node = gb_get_u64(bytes + 8);
    struct gb_render_patch_op op = {};
    op.node = node;
    op.kind = kind;
    op.flags = flags;
    op.param = param;
    switch (kind) {
    case GB_PATCH_TEXT: {
        if (checked && flags)
            return -EPROTO;
        uint32_t padded = (param + 7u) & ~7u;
        uint32_t size = GB_RENDER_PATCH_OP_BYTES + padded;
        if (checked) {
            if (padded < param || size < padded || remaining < size)
                return -EPROTO;
            for (uint32_t i = GB_RENDER_PATCH_OP_BYTES + param; i < size; i++)
                if (bytes[i])
                    return -EPROTO;
        }
        op.text.data = param ? bytes + GB_RENDER_PATCH_OP_BYTES : nullptr;
        op.text.length = param;
        *out = op;
        *consumed = size;
        return 0;
    }
    case GB_PATCH_BG:
        if (checked && (flags & ~(uint8_t)GB_PATCH_BG_CLEAR_VISUAL))
            return -EPROTO;
        *out = op;
        *consumed = GB_RENDER_PATCH_OP_BYTES;
        return 0;
    case GB_PATCH_VISUAL: {
        uint32_t size = GB_RENDER_PATCH_OP_BYTES + GB_RENDER_PATCH_VISUAL_BYTES;
        if (checked && (flags || remaining < size))
            return -EPROTO;
        op.visual.data = bytes + GB_RENDER_PATCH_OP_BYTES;
        op.visual.length = GB_RENDER_PATCH_VISUAL_BYTES;
        *out = op;
        *consumed = size;
        return 0;
    }
    case GB_PATCH_SCROLL: {
        uint32_t size = GB_RENDER_PATCH_OP_BYTES + GB_RENDER_PATCH_SCROLL_BYTES;
        if (checked && (flags || param || remaining < size))
            return -EPROTO;
        double sx = gb_render_get_f64(bytes + GB_RENDER_PATCH_OP_BYTES);
        double sy = gb_render_get_f64(bytes + GB_RENDER_PATCH_OP_BYTES + 8);
        if (checked && (!gb_render_f64_nonneg(sx) || !gb_render_f64_nonneg(sy)))
            return -EPROTO;
        op.scroll.x = sx;
        op.scroll.y = sy;
        *out = op;
        *consumed = size;
        return 0;
    }
    case GB_PATCH_FOLLOWER: {
        uint32_t size = GB_RENDER_PATCH_OP_BYTES + GB_RENDER_PATCH_FOLLOWER_BYTES;
        if (checked && (flags || param || remaining < size ||
                        gb_get_u32(bytes + GB_RENDER_PATCH_OP_BYTES + 12)))
            return -EPROTO;
        op.follower.target_box = gb_get_u64(bytes + GB_RENDER_PATCH_OP_BYTES);
        op.follower.tau_usec = gb_get_u32(bytes + GB_RENDER_PATCH_OP_BYTES + 8);
        *out = op;
        *consumed = size;
        return 0;
    }
    default:
        return -EPROTO;
    }
}
static inline int gb_render_patch_op_read(const uint8_t *bytes, uint32_t remaining,
                                          struct gb_render_patch_op *out, uint32_t *consumed)
{
    return gb_render_patch_op_decode(bytes, remaining, out, consumed, true);
}
/* The caller owns immutable bytes already accepted by gb_render_patch_validate. */
static inline struct gb_render_patch_op gb_render_patch_op_validated(const uint8_t *bytes,
                                                                     uint32_t *consumed)
{
    struct gb_render_patch_op op = {};
    uint32_t step;
    (void)gb_render_patch_op_decode(bytes, 0, &op, consumed ? consumed : &step, false);
    return op;
}
static inline int gb_render_patch_validate(const uint8_t *bytes, uint32_t length,
                                           struct gb_render_patch_header *out)
{
    struct gb_render_patch_header h;
    int r = gb_render_patch_header_read(bytes, length, &h);
    if (r)
        return r;
    uint32_t offset = GB_RENDER_PATCH_BYTES;
    for (uint32_t i = 0; i < h.op_count; ++i) {
        struct gb_render_patch_op op;
        uint32_t consumed = 0;
        r = gb_render_patch_op_read(bytes + offset, length - offset, &op, &consumed);
        if (r)
            return r;
        offset += consumed;
    }
    if (offset != length)
        return -EPROTO;
    if (out)
        *out = h;
    return 0;
}
#undef gb_render_ckd_add
#undef gb_render_ckd_mul
#endif
