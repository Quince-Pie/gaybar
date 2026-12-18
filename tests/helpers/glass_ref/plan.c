#include "plan.h"
#include <errno.h>
#include <math.h>
#include <stdckdint.h>
#include <string.h>

void gb_glass_plan_record(const struct gb_glass_plan *p, uint32_t i, struct gb_glass_record *out)
{
    memcpy(out, p->records + (size_t)i * sizeof(*out), sizeof(*out));
}
static bool span(const uint32_t pair[2], uint32_t alignment, uint32_t total)
{
    return pair[0] % alignment == 0 && pair[0] <= total && pair[1] <= total - pair[0];
}
int gb_glass_plan_open(struct gb_glass_plan *out, const void *source, size_t bytes)
{
    /* 8-byte magic/version, 12 little-endian words, and the captured 28-byte
     * Metal parameters. Decode the one-byte bool independently of its padding. */
    if (!out || !source || bytes < 88)
        return -EINVAL;
    const uint8_t *s = source;
    if (memcmp(s, "GGL1\3\0\0\0", 8))
        return -EPROTONOSUPPORT;
    uint32_t h[12];
    memcpy(h, s + 8, sizeof(h));
    struct gb_glass_plan p = {.width = h[0],
                              .height = h[1],
                              .capture_width = h[2],
                              .capture_height = h[3],
                              .capture_extent = {h[4], h[5]},
                              .pyramid = {.width = h[6], .height = h[7], .levels = h[8]},
                              .capture_count = h[9],
                              .final_count = h[10],
                              .arena_size = h[11],
                              .records = s + 88};
    memcpy(&p.pyramid.copy, s + 56, 26);
    p.pyramid.copy.no_base = s[82];
    uint32_t flags;
    memcpy(&flags, s + 84, 4);
    if (flags == 2) {
        static const uint8_t empty[68] = {};
        if (bytes != 88 || memcmp(s + 16, empty, sizeof(empty)) || !p.width || !p.height ||
            p.width > 16384 || p.height > 16384)
            return -EPROTO;
        p.arena = p.records;
        *out = p;
        return 0;
    }
    if (!p.final_count)
        return -EPROTO;
    size_t header = 88;
    if (flags == 1) {
        uint32_t ext[6];
        if (bytes - header < sizeof(ext))
            return -EPROTO;
        memcpy(ext, s + header, sizeof(ext));
        p.sdf_size = (VkExtent2D){ext[0], ext[1]};
        p.sdf_extent = (VkExtent2D){ext[2], ext[3]};
        p.sdf_count = ext[4];
        p.key_count = ext[5];
        if (!p.key_count ||
            (p.sdf_count &&
             (!p.capture_count || !ext[2] || ext[2] > ext[0] || !ext[3] || ext[3] > ext[1])) ||
            (!p.sdf_count && (p.capture_count || ext[0] || ext[1] || ext[2] || ext[3])))
            return -EPROTO;
        header += sizeof(ext);
        p.records = s + header;
    } else if (flags)
        return -EPROTO;
    uint32_t n, distances;
    size_t records;
    if (ckd_add(&distances, p.sdf_count, p.key_count) ||
        ckd_add(&n, p.capture_count, p.final_count) || ckd_add(&n, n, distances) ||
        ckd_mul(&records, (size_t)n, sizeof(struct gb_glass_record)) || records > bytes - header ||
        bytes - header - records != p.arena_size)
        return -EPROTO;
    p.arena = p.records + records;
    if (!p.width || !p.height || p.width > INT32_MAX || p.height > INT32_MAX)
        return -ERANGE;
    if (p.capture_count) {
        if (!p.capture_width || !p.capture_height || !p.capture_extent.width ||
            !p.capture_extent.height || p.capture_extent.width > p.capture_width ||
            p.capture_extent.height > p.capture_height)
            return -ERANGE;
    } else {
        static const uint8_t empty_copy[28] = {};
        if (p.capture_width || p.capture_height || p.capture_extent.width ||
            p.capture_extent.height || p.pyramid.width || p.pyramid.height || p.pyramid.levels ||
            memcmp(s + 56, empty_copy, sizeof(empty_copy)))
            return -EPROTO;
    }
    const struct gb_glass_copy *c = &p.pyramid.copy;
    if (p.pyramid.levels) {
        if (!p.pyramid.width || !p.pyramid.height || c->no_base > 1 ||
            c->first_level != (uint16_t)!c->no_base ||
            (uint64_t)p.pyramid.width * (1 + c->no_base) != c->size[0] ||
            (uint64_t)p.pyramid.height * (1 + c->no_base) != c->size[1] ||
            c->half_size[0] != c->size[0] / 2 || c->half_size[1] != c->size[1] / 2 ||
            c->clamp[0] < 0 || c->clamp[1] < 0 || c->clamp[2] < c->clamp[0] ||
            c->clamp[3] < c->clamp[1] || (uint32_t)c->clamp[2] >= p.capture_width ||
            (uint32_t)c->clamp[3] >= p.capture_height)
            return -EPROTO;
        uint32_t max = p.pyramid.width > p.pyramid.height ? p.pyramid.width : p.pyramid.height;
        if (p.pyramid.levels > 16 || (max >> (p.pyramid.levels - 1)) == 0)
            return -ERANGE;
    }
    for (uint32_t i = 0; i < n; ++i) {
        struct gb_glass_record v;
        gb_glass_plan_record(&p, i, &v);
        uint32_t w = i < p.capture_count ? p.capture_width : p.width;
        uint32_t ht = i < p.capture_count ? p.capture_height : p.height;
        bool distance = i >= p.capture_count && i < p.capture_count + distances;
        if (i >= p.capture_count && i < p.capture_count + p.sdf_count) {
            w = p.sdf_size.width;
            ht = p.sdf_size.height;
        }
        if (v.shader >= GB_GLASS_SHADER_COUNT || distance != gb_glass_distance_shader(v.shader) ||
            (!p.capture_count &&
             (v.shader == GB_GLASS_ANALYTIC || v.shader == GB_GLASS_ANALYTIC_NO_BLEED)) ||
            (!p.sdf_count &&
             (v.shader == GB_GLASS_TEXTURE || v.shader == GB_GLASS_TEXTURE_NO_BLEED)) ||
            (!p.key_count && v.shader == GB_GLASS_KEY_FROM_MAP) ||
            (v.shader <= GB_GLASS_COPY) != (i < p.capture_count) ||
            !span(v.vertices, 4, p.arena_size) || !span(v.indices, 2, p.arena_size) ||
            v.vertices[1] % 48 || v.count % 3 || (uint64_t)v.count * 2 != v.indices[1] ||
            v.scissor[0] > w || v.scissor[2] > w - v.scissor[0] || v.scissor[1] > ht ||
            v.scissor[3] > ht - v.scissor[1])
            return -EPROTO;
        for (unsigned j = 0; j < 4; ++j)
            if (!isfinite(v.viewport[j]))
                return -ERANGE;
        if (v.viewport[2] <= 0 || v.viewport[3] <= 0 || v.viewport[2] > 16384 ||
            v.viewport[3] > 16384 || v.viewport[0] > 0 || v.viewport[1] > 0 ||
            v.viewport[0] < -v.viewport[2] || v.viewport[1] < -v.viewport[3])
            return -ERANGE;
        for (unsigned j = 0; j < 5; ++j)
            if (!span(v.uniforms[j], 256, p.arena_size))
                return -EPROTO;
        /* All referenced shader members have uniform storage at least this
         * large; tail padding in the Metal structure is never read. */
        uint32_t fragment_min =
            v.shader == GB_GLASS_ANALYTIC || v.shader == GB_GLASS_ANALYTIC_NO_BLEED ? 264
            : v.shader == GB_GLASS_TEXTURE || v.shader == GB_GLASS_TEXTURE_NO_BLEED ? 216
            : v.shader >= GB_GLASS_FACE || v.shader == GB_GLASS_COPY                ? 256
                                                                                    : 80;
        if (v.uniforms[0][1] < 64 || v.uniforms[1][1] < 32 || v.uniforms[2][1] < fragment_min ||
            v.uniforms[3][1] < (i < p.capture_count ? 16u : 8u) || v.uniforms[4][1] < 2)
            return -EPROTO;
        for (uint32_t j = 0; j < v.count; ++j) {
            uint16_t index;
            memcpy(&index, p.arena + v.indices[0] + (size_t)j * 2, 2);
            if (index >= v.vertices[1] / 48)
                return -EPROTO;
        }
    }
    *out = p;
    return 0;
}
