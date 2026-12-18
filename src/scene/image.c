#include "image.h"
#include "protocol/material.h"
#include "protocol/utf8.h"
#include "worker/wire.h"
#include <errno.h>
#include <fcntl.h>
#include <float.h>
#include <math.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

enum {
    MAGIC = 0x34495347,
    EXT_MAGIC = 0x31545845,
    HEADER = 72,
    EXT_HEADER = 48,
    WIDE = 1,
    IMPLICIT = 2,
    HIT_TEST = 4,
    EXT_PLANES = 8,
    EXT_HAS_BOX = 1
};
enum plane { SOURCES, PARENTS, OFFSETS, CHILDREN, BOXES, RUNS, PLANES };
static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__);
static_assert(sizeof(double) == 8 && DBL_MANT_DIG == 53 && DBL_MAX_EXP == 1024);
static_assert(sizeof(struct gb_box_style) == 192 && offsetof(struct gb_box_style, units) == 136 &&
              offsetof(struct gb_box_style, grow) == 144 &&
              offsetof(struct gb_box_style, shrink) == 152 &&
              offsetof(struct gb_box_style, priority) == 160 &&
              offsetof(struct gb_box_style, hysteresis) == 168 &&
              offsetof(struct gb_box_style, follower_tau) == 176 &&
              offsetof(struct gb_box_style, align) == 184 &&
              offsetof(struct gb_box_style, firewall) == 189 &&
              offsetof(struct gb_box_style, flags) == 190 &&
              offsetof(struct gb_box_style, ext_tag) == 191);

struct box_with_ext {
    struct gb_box_style style;
    struct gb_box_ext ext;
};
static_assert(sizeof(struct box_with_ext) % 8 == 0);
static_assert(offsetof(struct box_with_ext, ext) == sizeof(struct gb_box_style));

struct positions {
    size_t planes[PLANES], kinds, backgrounds, boxes, fonts, texts, pixels, payload;
};
struct gb_scene_image {
    struct gb_layout_input input;
    void *mapping;
    size_t bytes, allocation;
    uint64_t scene, revision, references, boxes;
    const struct gb_box_style *styles;
    const struct box_with_ext *ext_boxes;
    const uint32_t *backgrounds;
    const void *run_indexes;
    struct gb_text_run *runs;
    struct gb_image_run *pixels;
    const uint8_t *pixel_records;
    const uint32_t *visual_indexes;
    const struct gb_visual_style *visuals;
    uint64_t visual_count, marquee_nodes;
    uint32_t follower_count;
    const uint8_t *followers;
    bool follower_styles;
    const uint8_t *semantics;
    uint64_t semantic_count;
    const uint32_t *provider_indexes;
    const uint8_t *providers;
    uint64_t provider_count;
    const uint8_t *ext_blob;
    uint64_t ext_blob_bytes;
    uint64_t bound;
    bool hit_test;
    struct gb_bytes surface_elements;
};

static int mapping_size(size_t bytes, size_t *rounded)
{
    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0 || ((size_t)page & ((size_t)page - 1)))
        return -EINVAL;
    if (ckd_add(rounded, bytes, (size_t)page - 1))
        return -EOVERFLOW;
    *rounded &= ~((size_t)page - 1);
    return 0;
}
static int fail(struct gb_scene_image_error *error, int code, uint64_t node, uint64_t offset)
{
    if (error)
        *error = (struct gb_scene_image_error){code, node, offset};
    return code;
}
static uint64_t index_at(const void *array, uint64_t at, bool wide)
{
    return wide ? ((const uint64_t *)array)[at] : ((const uint32_t *)array)[at];
}
static void index_put(void *array, uint64_t at, bool wide, uint64_t value)
{
    if (wide)
        ((uint64_t *)array)[at] = value;
    else
        ((uint32_t *)array)[at] = (uint32_t)value;
}
static int region(size_t *cursor, uint64_t count, size_t width, size_t alignment, size_t *at)
{
    size_t rounded, bytes;
    if (count > SIZE_MAX || ckd_add(&rounded, *cursor, alignment - 1) ||
        ckd_mul(&bytes, (size_t)count, width))
        return -EOVERFLOW;
    rounded &= ~(alignment - 1);
    *at = rounded;
    return ckd_add(cursor, rounded, bytes) ? -EOVERFLOW : 0;
}
static int positions(uint64_t nodes, uint64_t boxes, uint64_t texts, uint64_t fonts,
                     uint64_t pixels, uint32_t flags, struct positions *out)
{
    if (!nodes || !boxes || texts > nodes || pixels > nodes - texts ||
        flags & ~(uint32_t)(WIDE | IMPLICIT | HIT_TEST | EXT_PLANES) ||
        (!(flags & WIDE) && (nodes > UINT32_MAX || boxes > UINT32_MAX)))
        return -EPROTO;
    size_t cursor = HEADER, width = flags & WIDE ? 8 : 4;
    for (unsigned i = 0; i < PLANES; ++i) {
        uint64_t count = nodes;
        if (!(flags & IMPLICIT)) {
            if (i == OFFSETS && ckd_add(&count, nodes, 1))
                return -EOVERFLOW;
            if (i == CHILDREN)
                --count;
        }
        int r = region(&cursor, count, width, 8, &out->planes[i]);
        if (r)
            return r;
    }
    int r;
    if ((r = region(&cursor, nodes, 1, 1, &out->kinds)) ||
        (r = region(&cursor, nodes, 4, 4, &out->backgrounds)) ||
        (r = region(&cursor, boxes, sizeof(struct gb_box_style), 8, &out->boxes)) ||
        (r = region(&cursor, fonts, 16, 8, &out->fonts)) ||
        (r = region(&cursor, texts, 32, 8, &out->texts)) ||
        (r = region(&cursor, pixels, 16, 8, &out->pixels)) ||
        (r = region(&cursor, 0, 1, 8, &out->payload)))
        return r;
    return 0;
}
static int box_ext_valid(const struct gb_box_ext *ext)
{
    return gb_box_ext_validate(ext);
}
static int box_valid(const struct gb_box_style *s, const struct gb_box_ext *ext, bool allow_ext)
{
    if (s->units >> (3 * GB_BOX_LENGTH_COUNT) || !isfinite(s->grow) || s->grow < 0 ||
        !isfinite(s->shrink) || s->shrink < 0 || !isfinite(s->hysteresis) || s->hysteresis < 0 ||
        !isfinite(s->follower_tau) || s->follower_tau < 0 || s->align > GB_FLOW_BASELINE ||
        (s->align_self > GB_FLOW_BASELINE && s->align_self != GB_BOX_ALIGN_AUTO) ||
        s->justify > GB_FLOW_PACK_EVENLY || s->align_content > GB_FLOW_PACK_STRETCH ||
        s->overflow > GB_BOX_SCROLL || s->firewall > GB_BOX_FIREWALL_HYSTERESIS ||
        s->flags & ~(GB_BOX_WRAP | GB_BOX_ELIDABLE | GB_BOX_FOLLOWER | GB_BOX_GLASS |
                     GB_BOX_GLASS_ROUNDED) ||
        ((s->flags & GB_BOX_GLASS_ROUNDED) && !(s->flags & GB_BOX_GLASS)))
        return -EINVAL;
    if (s->ext_tag != 0 && (!allow_ext || s->ext_tag != GB_BOX_EXT_MAGIC))
        return -EINVAL;
    if (ext) {
        int er = box_ext_valid(ext);
        if (er)
            return er;
    }
    for (unsigned i = 0; i < GB_BOX_LENGTH_COUNT; ++i) {
        struct gb_box_length l = gb_box_length_get(s, (enum gb_box_length_slot)i);
        bool margin = i >= GB_BOX_MARGIN_TOP && i <= GB_BOX_MARGIN_LEFT;
        if (l.unit > GB_BOX_NONE || !isfinite(l.value) || (!margin && l.value < 0) ||
            (l.unit > GB_BOX_PERCENT && l.value != 0) ||
            (i > GB_BOX_BASIS && l.unit > GB_BOX_PERCENT) ||
            (l.unit == GB_BOX_NONE && i != GB_BOX_MAX_WIDTH && i != GB_BOX_MAX_HEIGHT))
            return -EINVAL;
    }
    for (unsigned axis = 0; axis < 2; ++axis) {
        struct gb_box_length minimum =
            gb_box_length_get(s, (enum gb_box_length_slot)(GB_BOX_MIN_WIDTH + axis));
        struct gb_box_length maximum =
            gb_box_length_get(s, (enum gb_box_length_slot)(GB_BOX_MAX_WIDTH + axis));
        bool min_constant =
            minimum.unit == GB_BOX_PX || (minimum.unit == GB_BOX_PERCENT && minimum.value == 0);
        bool max_constant =
            maximum.unit == GB_BOX_PX || (maximum.unit == GB_BOX_PERCENT && maximum.value == 0);
        if (min_constant && max_constant && minimum.value > maximum.value)
            return -EINVAL;
        struct gb_box_length a =
            gb_box_length_get(s, axis ? GB_BOX_PADDING_TOP : GB_BOX_PADDING_LEFT);
        struct gb_box_length b =
            gb_box_length_get(s, axis ? GB_BOX_PADDING_BOTTOM : GB_BOX_PADDING_RIGHT);
        if ((a.unit == GB_BOX_PX || a.value == 0) && (b.unit == GB_BOX_PX || b.value == 0)) {
            long double bw = ext ? (long double)ext->border[axis ? 0 : 3] +
                                       (long double)ext->border[axis ? 2 : 1]
                                 : 0;
            long double sum = (long double)a.value + (long double)b.value + bw;
            if (sum > (long double)DBL_MAX)
                return -ERANGE;
            if (max_constant && (double)sum > maximum.value)
                return -EINVAL;
        }
    }
    return 0;
}
static const struct gb_box_style *style_at(const void *owner, uint64_t index)
{
    const struct gb_scene_image *image = owner;
    if (index >= image->boxes)
        return nullptr;
    return image->ext_boxes ? &image->ext_boxes[index].style : &image->styles[index];
}
static void acquire(void *owner)
{
    gb_scene_image_acquire(owner);
}
static void release(void *owner)
{
    gb_scene_image_release(owner);
}
static void sift(uint64_t *values, size_t count, size_t root)
{
    while (root < count / 2) {
        size_t child = root * 2 + 1;
        if (child + 1 < count && values[child] < values[child + 1])
            ++child;
        if (values[root] >= values[child])
            break;
        uint64_t value = values[root];
        values[root] = values[child];
        values[child] = value;
        root = child;
    }
}
static int identities(struct gb_text_run *runs, const uint8_t *records, size_t count)
{
    uint64_t *values = (void *)runs;
    for (size_t i = 0; i < count; ++i) {
        values[i] = gb_get_u64(records + i * 32);
        if (!values[i])
            return -EINVAL;
    }
    for (size_t i = count / 2; i;)
        sift(values, count, --i);
    for (size_t n = count; n > 1;) {
        uint64_t value = values[0];
        values[0] = values[--n];
        values[n] = value;
        sift(values, n, 0);
    }
    for (size_t i = 1; i < count; ++i)
        if (values[i - 1] == values[i])
            return -EINVAL;
    return 0;
}
static bool supported_kind(uint8_t kind)
{
    return kind == GB_VIEW_ROW || kind == GB_VIEW_COLUMN || kind == GB_VIEW_GRID ||
           kind == GB_VIEW_OVERLAY || kind == GB_VIEW_SCROLL || kind == GB_VIEW_TRIBAND ||
           kind == GB_VIEW_FITS || kind == GB_VIEW_TEXT || kind == GB_VIEW_IMAGE ||
           kind == GB_VIEW_PROVIDER;
}
static bool leaf_kind(uint8_t kind)
{
    return kind == GB_VIEW_TEXT || kind == GB_VIEW_IMAGE || kind == GB_VIEW_PROVIDER;
}
static int hierarchy(struct gb_scene_image *image, uint64_t texts, uint64_t pixels, uint8_t *seen,
                     struct gb_scene_image_error *error)
{
    const struct gb_layout_input *in = &image->input;
    bool wide = in->wide;
    uint64_t count = in->count, used = 0, images = 0, none = wide ? UINT64_MAX : UINT32_MAX;
    if (!in->implicit &&
        (index_at(in->offsets, 0, wide) || index_at(in->offsets, count, wide) != count - 1))
        return fail(error, -EPROTO, 0, UINT64_MAX);
    for (uint64_t i = 0; i < count; ++i) {
        uint8_t tag = in->kinds[i], kind = tag & GB_LAYOUT_KIND_MASK;
        uint64_t parent = index_at(in->parents, i, wide);
        uint64_t profile = index_at(in->profiles, i, wide);
        uint64_t run = index_at(image->run_indexes, i, wide);
        if (tag & ~(GB_LAYOUT_KIND_MASK | GB_LAYOUT_DIRECT_CHILDREN) || profile >= image->boxes ||
            (i ? !parent || parent > i : parent != 0))
            return fail(error, -EPROTO, i, UINT64_MAX);
        if (!supported_kind(kind))
            return fail(error, -ENOTSUP, i, UINT64_MAX);
        if (kind == GB_VIEW_TEXT    ? run != used++ || run >= texts
            : kind == GB_VIEW_IMAGE ? run != images++ || run >= pixels
                                    : run != none)
            return fail(error, -EPROTO, i, UINT64_MAX);
        uint64_t first, end, arity;
        if (in->implicit) {
            arity = index_at(in->offsets, i, wide);
            uint64_t extent = index_at(in->children, i, wide);
            if (!extent || extent > count - i || (!i && extent != count))
                return fail(error, -EPROTO, i, UINT64_MAX);
            first = i + 1;
            end = i + extent;
        } else {
            first = index_at(in->offsets, i, wide);
            end = index_at(in->offsets, i + 1, wide);
            if (first > end || end > count - 1)
                return fail(error, -EPROTO, i, UINT64_MAX);
            arity = end - first;
        }
        if ((leaf_kind(kind) && arity) || (kind == GB_VIEW_TRIBAND && arity > 3) ||
            arity > count - 1)
            return fail(error, -EPROTO, i, UINT64_MAX);
        uint64_t at = first;
        for (uint64_t ordinal = 0; ordinal < arity; ++ordinal) {
            if (at >= end)
                return fail(error, -EPROTO, i, UINT64_MAX);
            uint64_t child = in->implicit ? at : index_at(in->children, at, wide);
            if (child <= i || child >= count || index_at(in->parents, child, wide) != child - i ||
                ((tag & GB_LAYOUT_DIRECT_CHILDREN) && child != i + 1 + ordinal))
                return fail(error, -EPROTO, i, UINT64_MAX);
            if (in->implicit) {
                uint64_t extent = index_at(in->children, child, wide);
                if (!extent || extent > end - child)
                    return fail(error, -EPROTO, child, UINT64_MAX);
                at += extent;
            } else {
                uint8_t mask = (uint8_t)(1u << (child % 8));
                if (seen[child / 8] & mask)
                    return fail(error, -EPROTO, child, UINT64_MAX);
                seen[child / 8] |= mask;
                ++at;
            }
        }
        if (at != end)
            return fail(error, -EPROTO, i, UINT64_MAX);
    }
    return used == texts && images == pixels ? 0 : fail(error, -EPROTO, UINT64_MAX, UINT64_MAX);
}

static int parse_ext_planes(struct gb_scene_image *image, const uint8_t *mapping, size_t bytes,
                            size_t *cursor_io, struct gb_scene_image_error *error)
{
    size_t cursor = *cursor_io, ext_pos;
    int r = region(&cursor, 1, EXT_HEADER, 8, &ext_pos);
    if (r || cursor > bytes)
        return fail(error, -EPROTO, UINT64_MAX, UINT64_MAX);
    const uint8_t *eh = mapping + ext_pos;
    uint32_t ext_flags = gb_get_u32(eh + 4);
    uint64_t vcount = gb_get_u64(eh + 8), scount = gb_get_u64(eh + 16),
             pcount = gb_get_u64(eh + 24), blob_bytes = gb_get_u64(eh + 32);
    uint32_t fcount = gb_get_u32(eh + 44);
    if (gb_get_u32(eh) != EXT_MAGIC || (ext_flags & ~(uint32_t)EXT_HAS_BOX) ||
        fcount > image->input.count || vcount > image->input.count || scount > image->input.count ||
        pcount > image->input.count)
        return fail(error, -EPROTO, UINT64_MAX, ext_pos);
    size_t box_pos = 0, vidx_pos = 0, vis_pos = 0, sem_pos = 0, pidx_pos = 0, prov_pos = 0,
           blob_pos = 0;
    if ((ext_flags & EXT_HAS_BOX) &&
        (r = region(&cursor, image->boxes, sizeof(struct box_with_ext), 8, &box_pos)))
        return r;
    if (vcount && ((r = region(&cursor, image->input.count, 4, 4, &vidx_pos)) ||
                   (r = region(&cursor, vcount, sizeof(struct gb_visual_style), 8, &vis_pos))))
        return r;
    if (scount && (r = region(&cursor, scount, 32, 8, &sem_pos)))
        return r;
    if (pcount && ((r = region(&cursor, image->input.count, 4, 4, &pidx_pos)) ||
                   (r = region(&cursor, pcount, 24, 8, &prov_pos))))
        return r;
    size_t element_pos, follower_pos = 0;
    uint32_t element_bytes = gb_get_u32(eh + 40);
    if ((fcount && (r = region(&cursor, fcount, image->input.wide ? 24 : 16, 8, &follower_pos))) ||
        (r = region(&cursor, blob_bytes, 1, 8, &blob_pos)) ||
        (r = region(&cursor, element_bytes, 1, 1, &element_pos)) || cursor != bytes)
        return fail(error, -EPROTO, UINT64_MAX, ext_pos);
    image->follower_count = fcount;
    image->followers = mapping + follower_pos;
    if (element_bytes) {
        image->surface_elements = (struct gb_bytes){mapping + element_pos, element_bytes};
        if (!gb_material_group_valid(image->surface_elements))
            return fail(error, -EPROTO, UINT64_MAX, element_pos);
    }
    if (ext_flags & EXT_HAS_BOX) {
        const struct box_with_ext *eb = (const void *)(mapping + box_pos);
        for (uint64_t i = 0; i < image->boxes; ++i) {
            image->follower_styles |= (eb[i].style.flags & GB_BOX_FOLLOWER) != 0;
            if ((r = box_valid(&eb[i].style,
                               eb[i].style.ext_tag == GB_BOX_EXT_MAGIC ? &eb[i].ext : nullptr,
                               true)))
                return fail(error, r, UINT64_MAX, box_pos + i * sizeof(*eb));
        }
        image->ext_boxes = eb;
    }
    if (vcount) {
        const uint32_t *vidx = (const void *)(mapping + vidx_pos);
        const struct gb_visual_style *vis = (const void *)(mapping + vis_pos);
        for (uint64_t i = 0; i < image->input.count; ++i) {
            if (vidx[i] == UINT32_MAX)
                continue;
            if (vidx[i] >= vcount)
                return fail(error, -EPROTO, i, vidx_pos + i * 4);
            if ((image->input.kinds[i] & GB_LAYOUT_KIND_MASK) == GB_VIEW_TEXT &&
                (vis[vidx[i]].flags & GB_VISUAL_HAS_MARQUEE) && vis[vidx[i]].marquee_speed > 0)
                ++image->marquee_nodes;
        }
        for (uint64_t i = 0; i < vcount; ++i)
            if ((r = gb_visual_style_validate(&vis[i])))
                return fail(error, r, UINT64_MAX, vis_pos + i * sizeof(*vis));
        image->visual_indexes = vidx;
        image->visuals = vis;
        image->visual_count = vcount;
    }
    const uint8_t *blob = mapping + blob_pos;
    if (scount) {
        for (uint64_t i = 0; i < scount; ++i) {
            const uint8_t *rec = mapping + sem_pos + i * 32;
            uint64_t node = gb_get_u64(rec);
            uint32_t role = gb_get_u32(rec + 8), id_off = gb_get_u32(rec + 12),
                     id_len = gb_get_u32(rec + 16), lbl_off = gb_get_u32(rec + 20),
                     lbl_len = gb_get_u32(rec + 24);
            if (node >= image->input.count || role >= GB_ROLE_COUNT || gb_get_u32(rec + 28) != 0 ||
                id_off > blob_bytes || id_len > blob_bytes - id_off || lbl_off > blob_bytes ||
                lbl_len > blob_bytes - lbl_off)
                return fail(error, -EPROTO, node, sem_pos + i * 32);
            if (id_len && gb_utf8_portable_prefix(blob + id_off, id_len) != id_len)
                return fail(error, -EILSEQ, node, blob_pos + id_off);
            if (lbl_len && gb_utf8_portable_prefix(blob + lbl_off, lbl_len) != lbl_len)
                return fail(error, -EILSEQ, node, blob_pos + lbl_off);
        }
        image->semantics = mapping + sem_pos;
        image->semantic_count = scount;
    }
    if (pcount) {
        const uint32_t *pidx = (const void *)(mapping + pidx_pos);
        for (uint64_t i = 0; i < image->input.count; ++i) {
            if (pidx[i] == UINT32_MAX)
                continue;
            if (pidx[i] >= pcount ||
                (image->input.kinds[i] & GB_LAYOUT_KIND_MASK) != GB_VIEW_PROVIDER)
                return fail(error, -EPROTO, i, pidx_pos + i * 4);
        }
        for (uint64_t i = 0; i < pcount; ++i) {
            const uint8_t *rec = mapping + prov_pos + i * 24;
            uint64_t off = gb_get_u64(rec);
            uint32_t len = gb_get_u32(rec + 8);
            if (gb_get_u32(rec + 12) != 0 || off > blob_bytes || len > blob_bytes - off)
                return fail(error, -EPROTO, UINT64_MAX, prov_pos + i * 24);
            if ((r = gb_provider_subtree_validate((struct gb_bytes){blob + off, len})))
                return fail(error, r, UINT64_MAX, blob_pos + (size_t)off);
        }
        image->provider_indexes = pidx;
        image->providers = mapping + prov_pos;
        image->provider_count = pcount;
    }
    image->ext_blob = blob;
    image->ext_blob_bytes = blob_bytes;
    *cursor_io = cursor;
    return 0;
}

int gb_scene_image_map(struct gb_scene_image **out, int fd, size_t budget,
                       struct gb_scene_image_error *error)
{
    if (error)
        *error = (struct gb_scene_image_error){0};
    if (!out || fd < 0)
        return fail(error, -EINVAL, UINT64_MAX, UINT64_MAX);
    int seals = fcntl(fd, F_GET_SEALS);
    if (seals < 0)
        return fail(error, -errno, UINT64_MAX, UINT64_MAX);
    const int required = F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL;
    if ((seals & required) != required)
        return fail(error, -EPERM, UINT64_MAX, UINT64_MAX);
    struct stat info;
    if (fstat(fd, &info) < 0)
        return fail(error, -errno, UINT64_MAX, UINT64_MAX);
    if (!S_ISREG(info.st_mode) || info.st_size < HEADER || (uint64_t)info.st_size > SIZE_MAX)
        return fail(error, -EPROTO, UINT64_MAX, UINT64_MAX);
    size_t bytes = (size_t)info.st_size, rounded;
    int sized = mapping_size(bytes, &rounded);
    if (sized)
        return fail(error, sized, UINT64_MAX, UINT64_MAX);
    if (budget < sizeof(struct gb_scene_image) || rounded > budget - sizeof(struct gb_scene_image))
        return fail(error, -ENOSPC, UINT64_MAX, UINT64_MAX);
    uint8_t *mapping = mmap(nullptr, bytes, PROT_READ, MAP_SHARED, fd, 0);
    if (mapping == MAP_FAILED)
        return fail(error, -errno, UINT64_MAX, UINT64_MAX);
    struct gb_scene_image *image = nullptr;
    uint8_t *scratch = nullptr;
    size_t scratch_bytes = 0;
    int r = -EPROTO;
    uint64_t nodes = gb_get_u64(mapping + 32), boxes = gb_get_u64(mapping + 40),
             texts = gb_get_u64(mapping + 48), fonts = gb_get_u64(mapping + 56),
             pixels = gb_get_u64(mapping + 64);
    uint32_t flags = gb_get_u32(mapping + 4);
    struct positions p;
    if (gb_get_u32(mapping) != MAGIC || gb_get_u64(mapping + 8) != bytes ||
        !gb_get_u64(mapping + 16) || !gb_get_u64(mapping + 24))
        goto done;
    if ((r = positions(nodes, boxes, texts, fonts, pixels, flags, &p)))
        goto done;
    if (p.payload > bytes) {
        r = -EPROTO;
        goto done;
    }
    size_t run_bytes, pixel_bytes, charge;
    if (texts > SIZE_MAX || ckd_mul(&run_bytes, (size_t)texts, sizeof(struct gb_text_run)) ||
        pixels > SIZE_MAX || ckd_mul(&pixel_bytes, (size_t)pixels, sizeof(struct gb_image_run)) ||
        ckd_add(&charge, rounded, sizeof(*image)) || ckd_add(&charge, charge, run_bytes) ||
        ckd_add(&charge, charge, pixel_bytes)) {
        r = -EOVERFLOW;
        goto done;
    }
    if (charge > budget) {
        r = -ENOSPC;
        goto done;
    }
    image = calloc(1, sizeof(*image));
    if (!image) {
        r = -ENOMEM;
        goto done;
    }
    *image = (struct gb_scene_image){.mapping = mapping,
                                     .bytes = bytes,
                                     .allocation = charge,
                                     .scene = gb_get_u64(mapping + 16),
                                     .revision = gb_get_u64(mapping + 24),
                                     .references = 1,
                                     .hit_test = (flags & HIT_TEST) != 0,
                                     .boxes = boxes,
                                     .styles = (const void *)(mapping + p.boxes),
                                     .backgrounds = (const void *)(mapping + p.backgrounds),
                                     .pixel_records = mapping + p.pixels,
                                     .run_indexes = mapping + p.planes[RUNS]};
    image->input = (struct gb_layout_input){.count = nodes,
                                            .sources = mapping + p.planes[SOURCES],
                                            .parents = mapping + p.planes[PARENTS],
                                            .offsets = mapping + p.planes[OFFSETS],
                                            .children = mapping + p.planes[CHILDREN],
                                            .profiles = mapping + p.planes[BOXES],
                                            .kinds = mapping + p.kinds,
                                            .owner = image,
                                            .style = style_at,
                                            .acquire = acquire,
                                            .release = release,
                                            .wide = (flags & WIDE) != 0,
                                            .implicit = (flags & IMPLICIT) != 0};
    if (run_bytes && !(image->runs = malloc(run_bytes))) {
        r = -ENOMEM;
        goto done;
    }
    if (pixel_bytes && !(image->pixels = malloc(pixel_bytes))) {
        r = -ENOMEM;
        goto done;
    }
    size_t mark_bytes =
        (flags & IMPLICIT) || nodes == 1 ? 0 : (size_t)(nodes / 8 + (nodes % 8 != 0));
    size_t temporary = run_bytes > pixel_bytes ? run_bytes : pixel_bytes;
    uint8_t *seen = run_bytes >= pixel_bytes ? (void *)image->runs : (void *)image->pixels;
    if (mark_bytes > temporary) {
        if (mark_bytes > budget - charge) {
            r = -ENOSPC;
            goto done;
        }
        scratch_bytes = mark_bytes;
        scratch = malloc(scratch_bytes);
        if (!scratch) {
            r = -ENOMEM;
            goto done;
        }
        seen = scratch;
    }
    if (mark_bytes)
        memset(seen, 0, mark_bytes);
    if ((r = hierarchy(image, texts, pixels, seen, error)))
        goto done;
    for (uint64_t i = 0; i < boxes; ++i) {
        image->follower_styles |= (image->styles[i].flags & GB_BOX_FOLLOWER) != 0;
        if ((r = box_valid(&image->styles[i], nullptr, false))) {
            fail(error, r, UINT64_MAX, p.boxes + i * sizeof(struct gb_box_style));
            goto done;
        }
    }
    size_t cursor = p.payload;
    for (uint64_t i = 0; i < fonts; ++i) {
        const uint8_t *entry = mapping + p.fonts + i * 16;
        uint32_t size = gb_get_u32(entry + 8), checked;
        struct gb_text_style style;
        if (gb_get_u64(entry) != cursor || gb_get_u32(entry + 12) || size > bytes - cursor) {
            r = -EPROTO;
            goto done;
        }
        if ((r = gb_text_profile_decode((struct gb_bytes){mapping + cursor, size}, &style)) ||
            (r = gb_text_profile_size(&style, &checked))) {
            fail(error, r, UINT64_MAX, cursor);
            goto done;
        }
        if (checked != size) {
            r = -EPROTO;
            goto done;
        }
        cursor += size;
    }
    if ((r = identities(image->runs, mapping + p.texts, (size_t)texts)))
        goto done;
    for (uint64_t i = 0; i < texts; ++i) {
        const uint8_t *entry = mapping + p.texts + i * 32;
        uint64_t font = gb_get_u64(entry + 8);
        uint32_t size = gb_get_u32(entry + 24);
        if (font >= fonts || gb_get_u64(entry + 16) != cursor || gb_get_u32(entry + 28) ||
            size > bytes - cursor) {
            r = -EPROTO;
            goto done;
        }
        if (size && gb_utf8_portable_prefix(mapping + cursor, size) != size) {
            r = -EILSEQ;
            fail(error, r, UINT64_MAX, cursor);
            goto done;
        }
        const uint8_t *profile = mapping + p.fonts + font * 16;
        image->runs[i] = (struct gb_text_run){
            .identity = gb_get_u64(entry),
            .profile = {mapping + gb_get_u64(profile), gb_get_u32(profile + 8)},
            .text = {mapping + cursor, size}};
        cursor += size;
    }
    if (flags & EXT_PLANES) {
        if ((r = parse_ext_planes(image, mapping, bytes, &cursor, error)))
            goto done;
    } else if (cursor != bytes) {
        r = -EPROTO;
        goto done;
    }
    if (image->follower_styles || image->follower_count) {
        uint32_t f = 0;
        for (uint64_t i = 0; i < nodes; ++i) {
            uint64_t profile = index_at(image->input.profiles, i, image->input.wide);
            if (!(image->input.style(image, profile)->flags & GB_BOX_FOLLOWER))
                continue;
            struct gb_scene_follower bind = gb_scene_image_follower(image, f);
            if (bind.box != i || (bind.target != UINT64_MAX && bind.target >= nodes)) {
                r = fail(error, -EPROTO, i, UINT64_MAX);
                goto done;
            }
            ++f;
        }
        if (f != image->follower_count) {
            r = -EPROTO;
            goto done;
        }
    }
    for (uint64_t i = 0; i < pixels; ++i) {
        const uint8_t *entry = image->pixel_records + i * 16;
        if ((!gb_get_u64(entry) && gb_get_u32(entry + 8)) || gb_get_u32(entry + 12)) {
            r = fail(error, -EPROTO, UINT64_MAX, p.pixels + i * 16);
            goto done;
        }
    }
    r = 0;
done:
    free(scratch);
    if (r) {
        if (!error || error->error != r)
            fail(error, r, UINT64_MAX, UINT64_MAX);
        if (image)
            gb_scene_image_release(image);
        else
            (void)munmap(mapping, bytes);
        return r;
    }
    *out = image;
    if (error)
        *error = (struct gb_scene_image_error){0};
    return 0;
}

int gb_scene_image_prepare(int *out, const struct gb_scene_image_source *source, uint64_t scene,
                           uint64_t revision, size_t budget, struct gb_scene_image_error *error)
{
    if (error)
        *error = (struct gb_scene_image_error){0};
    if (!out || !source || !source->item || !source->layout.style ||
        (source->fonts && !source->font) || !scene || !revision)
        return fail(error, -EINVAL, UINT64_MAX, UINT64_MAX);
    const struct gb_layout_input *in = &source->layout;
    uint32_t flags =
        (in->wide ? WIDE : 0) | (in->implicit ? IMPLICIT : 0) | (source->hit_test ? HIT_TEST : 0);
    if (in->count > UINT32_MAX || source->boxes > UINT32_MAX)
        flags |= WIDE;
    bool has_box_ext = false;
    for (uint64_t i = 0; i < source->boxes; ++i) {
        const struct gb_box_style *st = in->style(in->owner, i);
        if (!st)
            return fail(error, -EINVAL, UINT64_MAX, UINT64_MAX);
        const struct gb_box_ext *ext =
            st->ext_tag == GB_BOX_EXT_MAGIC ? gb_box_style_ext(st) : nullptr;
        int r = box_valid(st, ext, true);
        if (r)
            return fail(error, r, UINT64_MAX, UINT64_MAX);
        has_box_ext |= ext != nullptr;
    }
    struct positions p;
    int r = positions(in->count, source->boxes, 0, source->fonts, 0, flags, &p);
    if (r || p.payload > budget)
        return fail(error, r ? r : -ENOSPC, UINT64_MAX, UINT64_MAX);
    uint64_t texts = 0, pixels = 0, vcount = 0, scount = 0, pcount = 0;
    uint32_t fcount = 0;
    size_t payload = 0, ext_blob_bytes = 0;
    for (uint64_t i = 0; i < in->count; ++i) {
        struct gb_layout_node node;
        struct gb_scene_image_item item = {0};
        if ((r = gb_layout_input_node(in, i, &node)) ||
            (r = source->item(source->owner, i, node.source, &item)))
            return fail(error, r < 0 ? r : -EPROTO, i, UINT64_MAX);
        if ((node.style->flags & GB_BOX_FOLLOWER) && ckd_add(&fcount, fcount, 1))
            return fail(error, -EOVERFLOW, i, UINT64_MAX);
        if (!supported_kind(node.kind))
            return fail(error, -ENOTSUP, i, UINT64_MAX);
        if (node.kind == GB_VIEW_TRIBAND && node.children > 3)
            return fail(error, -EINVAL, i, UINT64_MAX);
        if (node.kind == GB_VIEW_IMAGE) {
            if (!item.pixels.resource && item.pixels.representation)
                return fail(error, -EINVAL, i, UINT64_MAX);
            ++pixels;
        } else if (item.pixels.resource || item.pixels.representation)
            return fail(error, -EINVAL, i, UINT64_MAX);
        if (node.kind == GB_VIEW_TEXT) {
            if (!item.identity || item.font >= source->fonts ||
                (item.text.length && !item.text.data))
                return fail(error, -EINVAL, i, UINT64_MAX);
            if (item.text.length &&
                gb_utf8_portable_prefix(item.text.data, item.text.length) != item.text.length)
                return fail(error, -EILSEQ, i, UINT64_MAX);
            ++texts;
            if (ckd_add(&payload, payload, item.text.length))
                return fail(error, -EOVERFLOW, i, UINT64_MAX);
        } else if ((node.kind != GB_VIEW_PROVIDER && item.identity) || item.font ||
                   item.text.length)
            return fail(error, -EINVAL, i, UINT64_MAX);
        if (item.visual && !gb_visual_style_is_plain(item.visual)) {
            if ((r = gb_visual_style_validate(item.visual)))
                return fail(error, r, i, UINT64_MAX);
            ++vcount;
        }
        if (item.semantic.role != GB_ROLE_NONE || item.semantic.accessibility_id.length ||
            item.semantic.label.length) {
            if (item.semantic.role >= GB_ROLE_COUNT)
                return fail(error, -EINVAL, i, UINT64_MAX);
            if (item.semantic.accessibility_id.length &&
                (!item.semantic.accessibility_id.data ||
                 gb_utf8_portable_prefix(item.semantic.accessibility_id.data,
                                         item.semantic.accessibility_id.length) !=
                     item.semantic.accessibility_id.length))
                return fail(error, -EILSEQ, i, UINT64_MAX);
            if (item.semantic.label.length &&
                (!item.semantic.label.data ||
                 gb_utf8_portable_prefix(item.semantic.label.data, item.semantic.label.length) !=
                     item.semantic.label.length))
                return fail(error, -EILSEQ, i, UINT64_MAX);
            ++scount;
            if (ckd_add(&ext_blob_bytes, ext_blob_bytes, item.semantic.accessibility_id.length) ||
                ckd_add(&ext_blob_bytes, ext_blob_bytes, item.semantic.label.length))
                return fail(error, -EOVERFLOW, i, UINT64_MAX);
        }
        if (node.kind == GB_VIEW_PROVIDER) {
            if (item.provider_subtree.length) {
                if ((r = gb_provider_subtree_validate(item.provider_subtree)))
                    return fail(error, r, i, UINT64_MAX);
                ++pcount;
                size_t dummy;
                if ((r = region(&ext_blob_bytes, 1, item.provider_subtree.length, 8, &dummy)))
                    return fail(error, r, i, UINT64_MAX);
            }
        } else if (item.provider_subtree.length)
            return fail(error, -EINVAL, i, UINT64_MAX);
    }
    for (uint64_t i = 0; i < source->fonts; ++i) {
        uint32_t size;
        if ((r = gb_text_profile_size(source->font(source->owner, i), &size)))
            return fail(error, r, UINT64_MAX, UINT64_MAX);
        if (ckd_add(&payload, payload, size))
            return fail(error, -EOVERFLOW, UINT64_MAX, UINT64_MAX);
    }
    bool need_ext =
        fcount || has_box_ext || vcount || scount || pcount || source->surface_elements.length;
    if (source->surface_elements.length && !gb_material_group_valid(source->surface_elements))
        return fail(error, -EINVAL, UINT64_MAX, UINT64_MAX);
    if (need_ext) {
        if ((vcount > UINT32_MAX || pcount > UINT32_MAX))
            return fail(error, -EOVERFLOW, UINT64_MAX, UINT64_MAX);
        flags |= EXT_PLANES;
    }
    size_t total;
    if ((r = positions(in->count, source->boxes, texts, source->fonts, pixels, flags, &p)) ||
        ckd_add(&total, p.payload, payload))
        return fail(error, r ? r : -EOVERFLOW, UINT64_MAX, UINT64_MAX);
    size_t ext_pos = 0, box_ext_pos = 0, vidx_pos = 0, vis_pos = 0, sem_pos = 0, pidx_pos = 0,
           prov_pos = 0, blob_pos = 0, element_pos = 0, follower_pos = 0;
    if (need_ext) {
        if ((r = region(&total, 1, EXT_HEADER, 8, &ext_pos)))
            return fail(error, r, UINT64_MAX, UINT64_MAX);
        if (has_box_ext &&
            (r = region(&total, source->boxes, sizeof(struct box_with_ext), 8, &box_ext_pos)))
            return fail(error, r, UINT64_MAX, UINT64_MAX);
        if (vcount && ((r = region(&total, in->count, 4, 4, &vidx_pos)) ||
                       (r = region(&total, vcount, sizeof(struct gb_visual_style), 8, &vis_pos))))
            return fail(error, r, UINT64_MAX, UINT64_MAX);
        if (scount && (r = region(&total, scount, 32, 8, &sem_pos)))
            return fail(error, r, UINT64_MAX, UINT64_MAX);
        if (pcount && ((r = region(&total, in->count, 4, 4, &pidx_pos)) ||
                       (r = region(&total, pcount, 24, 8, &prov_pos))))
            return fail(error, r, UINT64_MAX, UINT64_MAX);
        if ((fcount && (r = region(&total, fcount, (flags & WIDE) ? 24 : 16, 8, &follower_pos))) ||
            (r = region(&total, ext_blob_bytes, 1, 8, &blob_pos)) ||
            (r = region(&total, source->surface_elements.length, 1, 1, &element_pos)))
            return fail(error, r, UINT64_MAX, UINT64_MAX);
    }
    if (total > INT64_MAX)
        return fail(error, -EOVERFLOW, UINT64_MAX, UINT64_MAX);
    if (total > budget)
        return fail(error, -ENOSPC, UINT64_MAX, UINT64_MAX);
    size_t rounded, run_bytes, pixel_bytes, required;
    if ((r = mapping_size(total, &rounded)) || texts > SIZE_MAX ||
        ckd_mul(&run_bytes, (size_t)texts, sizeof(struct gb_text_run)) || pixels > SIZE_MAX ||
        ckd_mul(&pixel_bytes, (size_t)pixels, sizeof(struct gb_image_run)) ||
        ckd_add(&required, rounded, sizeof(struct gb_scene_image)) ||
        ckd_add(&required, required, run_bytes) || ckd_add(&required, required, pixel_bytes))
        return fail(error, r ? r : -EOVERFLOW, UINT64_MAX, UINT64_MAX);
    size_t marks =
        (flags & IMPLICIT) || in->count == 1 ? 0 : (size_t)(in->count / 8 + (in->count % 8 != 0));
    if (marks > run_bytes && marks > pixel_bytes && ckd_add(&required, required, marks))
        return fail(error, -EOVERFLOW, UINT64_MAX, UINT64_MAX);
    if (required > budget)
        return fail(error, -ENOSPC, UINT64_MAX, UINT64_MAX);
    int fd = memfd_create("gaybar-scene", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    if (fd < 0)
        return fail(error, -errno, UINT64_MAX, UINT64_MAX);
    uint8_t *mapping = MAP_FAILED;
    if (ftruncate(fd, (off_t)total) < 0) {
        r = -errno;
        goto done;
    }
    mapping = mmap(nullptr, total, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mapping == MAP_FAILED) {
        r = -errno;
        goto done;
    }
    gb_put_u32(mapping, MAGIC);
    gb_put_u32(mapping + 4, flags);
    gb_put_u64(mapping + 8, total);
    gb_put_u64(mapping + 16, scene);
    gb_put_u64(mapping + 24, revision);
    gb_put_u64(mapping + 32, in->count);
    gb_put_u64(mapping + 40, source->boxes);
    gb_put_u64(mapping + 48, texts);
    gb_put_u64(mapping + 56, source->fonts);
    gb_put_u64(mapping + 64, pixels);
    const void *planes[] = {in->sources, in->parents, in->offsets, in->children, in->profiles};
    for (unsigned plane = 0; plane < RUNS; ++plane) {
        uint64_t count = in->count;
        if (!in->implicit && plane == OFFSETS)
            ++count;
        if (!in->implicit && plane == CHILDREN)
            --count;
        for (uint64_t i = 0; i < count; ++i)
            index_put(mapping + p.planes[plane], i, flags & WIDE,
                      index_at(planes[plane], i, in->wide));
    }
    memcpy(mapping + p.kinds, in->kinds, (size_t)in->count);
    for (uint64_t i = 0; i < source->boxes; ++i) {
        const struct gb_box_style *style = in->style(in->owner, i);
        struct gb_box_style base = *style;
        if (source->omit_materials)
            base.flags &= (uint8_t)~(GB_BOX_GLASS | GB_BOX_GLASS_ROUNDED);
        base.ext_tag = 0; /* Base GSI4 plane keeps ext_tag == 0; EXT1 holds gb_box_ext. */
        memcpy(mapping + p.boxes + i * sizeof(base), &base, sizeof(base));
        if (has_box_ext) {
            struct box_with_ext full = {.style = *style, .ext = *gb_box_style_ext(style)};
            full.style.flags = base.flags;
            memcpy(mapping + box_ext_pos + i * sizeof(full), &full, sizeof(full));
        }
    }
    size_t cursor = p.payload;
    for (uint64_t i = 0; i < source->fonts; ++i) {
        uint32_t size,
            capacity = total - cursor > UINT32_MAX ? UINT32_MAX : (uint32_t)(total - cursor);
        r = gb_text_profile_write(source->font(source->owner, i), mapping + cursor, capacity,
                                  &size);
        if (r)
            goto done;
        gb_put_u64(mapping + p.fonts + i * 16, cursor);
        gb_put_u32(mapping + p.fonts + i * 16 + 8, size);
        cursor += size;
    }
    if (need_ext) {
        uint8_t *eh = mapping + ext_pos;
        gb_put_u32(eh, EXT_MAGIC);
        gb_put_u32(eh + 40, source->surface_elements.length);
        gb_put_u32(eh + 44, fcount);
        if (source->surface_elements.length)
            memcpy(mapping + element_pos, source->surface_elements.data,
                   source->surface_elements.length);
        gb_put_u32(eh + 4, has_box_ext ? EXT_HAS_BOX : 0);
        gb_put_u64(eh + 8, vcount);
        gb_put_u64(eh + 16, scount);
        gb_put_u64(eh + 24, pcount);
        gb_put_u64(eh + 32, ext_blob_bytes);
        if (vcount)
            memset(mapping + vidx_pos, 0xff, (size_t)in->count * 4);
        if (pcount)
            memset(mapping + pidx_pos, 0xff, (size_t)in->count * 4);
    }
    uint64_t run = 0, pixel = 0, v_at = 0, s_at = 0, p_at = 0;
    uint32_t f_at = 0;
    size_t b_at = 0;
    for (uint64_t i = 0; i < in->count; ++i) {
        struct gb_scene_image_item item = {0};
        r = source->item(source->owner, i, index_at(in->sources, i, in->wide), &item);
        if (r) {
            r = r < 0 ? r : -EPROTO;
            goto done;
        }
        if (fcount &&
            (in->style(in->owner, index_at(in->profiles, i, in->wide))->flags & GB_BOX_FOLLOWER)) {
            bool wide = (flags & WIDE) != 0;
            struct gb_scene_follower bind = {.box = i, .target = i};
            if (f_at >= fcount ||
                (source->follower && (r = source->follower(source->follower_owner, f_at, &bind))) ||
                bind.box != i || (bind.target != UINT64_MAX && bind.target >= in->count)) {
                if (!r)
                    r = -EPROTO;
                goto done;
            }
            uint8_t *record = mapping + follower_pos + (size_t)f_at++ * (wide ? 24 : 16);
            index_put(record, 0, wide, i);
            index_put(record, 1, wide, bind.target);
            gb_put_u64(record + (wide ? 16 : 8), bind.identity);
        }
        gb_put_u32(mapping + p.backgrounds + i * 4, item.background);
        uint8_t kind = in->kinds[i] & GB_LAYOUT_KIND_MASK;
        if (kind == GB_VIEW_TEXT) {
            if (run >= texts || item.text.length > total - cursor ||
                (item.text.length && !item.text.data)) {
                r = -EPROTO;
                goto done;
            }
            index_put(mapping + p.planes[RUNS], i, flags & WIDE, run);
            uint8_t *entry = mapping + p.texts + run++ * 32;
            gb_put_u64(entry, item.identity);
            gb_put_u64(entry + 8, item.font);
            gb_put_u64(entry + 16, cursor);
            gb_put_u32(entry + 24, item.text.length);
            if (item.text.length)
                memcpy(mapping + cursor, item.text.data, item.text.length);
            cursor += item.text.length;
        } else if (kind == GB_VIEW_IMAGE) {
            if (pixel >= pixels || (!item.pixels.resource && item.pixels.representation)) {
                r = -EPROTO;
                goto done;
            }
            index_put(mapping + p.planes[RUNS], i, flags & WIDE, pixel);
            uint8_t *entry = mapping + p.pixels + pixel++ * 16;
            gb_put_u64(entry, item.pixels.resource);
            gb_put_u32(entry + 8, item.pixels.representation);
        } else
            index_put(mapping + p.planes[RUNS], i, flags & WIDE,
                      flags & WIDE ? UINT64_MAX : UINT32_MAX);
        if (need_ext) {
            if (item.visual && !gb_visual_style_is_plain(item.visual)) {
                if (v_at >= vcount) {
                    r = -EPROTO;
                    goto done;
                }
                gb_put_u32(mapping + vidx_pos + i * 4, (uint32_t)v_at);
                memcpy(mapping + vis_pos + v_at * sizeof(struct gb_visual_style), item.visual,
                       sizeof(struct gb_visual_style));
                ++v_at;
            }
            if (item.semantic.role != GB_ROLE_NONE || item.semantic.accessibility_id.length ||
                item.semantic.label.length) {
                if (s_at >= scount ||
                    b_at + item.semantic.accessibility_id.length + item.semantic.label.length >
                        ext_blob_bytes) {
                    r = -EPROTO;
                    goto done;
                }
                uint32_t id_off = (uint32_t)b_at, id_len = item.semantic.accessibility_id.length;
                if (id_len)
                    memcpy(mapping + blob_pos + b_at, item.semantic.accessibility_id.data, id_len);
                b_at += id_len;
                uint32_t lbl_off = (uint32_t)b_at, lbl_len = item.semantic.label.length;
                if (lbl_len)
                    memcpy(mapping + blob_pos + b_at, item.semantic.label.data, lbl_len);
                b_at += lbl_len;
                uint8_t *srec = mapping + sem_pos + s_at++ * 32;
                gb_put_u64(srec, i);
                gb_put_u32(srec + 8, item.semantic.role);
                gb_put_u32(srec + 12, id_off);
                gb_put_u32(srec + 16, id_len);
                gb_put_u32(srec + 20, lbl_off);
                gb_put_u32(srec + 24, lbl_len);
                gb_put_u32(srec + 28, 0);
            }
            if (kind == GB_VIEW_PROVIDER && item.provider_subtree.length) {
                size_t p_off;
                if (p_at >= pcount || region(&b_at, 1, item.provider_subtree.length, 8, &p_off) ||
                    b_at > ext_blob_bytes) {
                    r = -EPROTO;
                    goto done;
                }
                memcpy(mapping + blob_pos + p_off, item.provider_subtree.data,
                       item.provider_subtree.length);
                gb_put_u32(mapping + pidx_pos + i * 4, (uint32_t)p_at);
                uint8_t *prec = mapping + prov_pos + p_at++ * 24;
                gb_put_u64(prec, p_off);
                gb_put_u32(prec + 8, item.provider_subtree.length);
                gb_put_u32(prec + 12, 0);
                gb_put_u64(prec + 16, item.identity);
            }
        }
    }
    if ((!need_ext && cursor != total) ||
        (need_ext && (cursor > ext_pos || b_at != ext_blob_bytes || v_at != vcount ||
                      s_at != scount || p_at != pcount || f_at != fcount)) ||
        run != texts || pixel != pixels) {
        r = -EPROTO;
        goto done;
    }
    if (munmap(mapping, total) < 0) {
        r = -errno;
        mapping = MAP_FAILED;
        goto done;
    }
    mapping = MAP_FAILED;
    if (fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL) < 0) {
        r = -errno;
        goto done;
    }
    struct gb_scene_image *checked = nullptr;
    r = gb_scene_image_map(&checked, fd, budget, error);
    gb_scene_image_release(checked);
done:
    if (mapping != MAP_FAILED)
        (void)munmap(mapping, total);
    if (r) {
        (void)close(fd);
        if (!error || error->error != r)
            fail(error, r, UINT64_MAX, UINT64_MAX);
    } else
        *out = fd;
    return r;
}

void gb_scene_image_acquire(struct gb_scene_image *image)
{
    if (image && image->references++ == UINT64_MAX)
        abort();
}
void gb_scene_image_release(struct gb_scene_image *image)
{
    if (!image || --image->references)
        return;
    for (uint64_t i = 0; i < image->bound; ++i)
        gb_pixel_asset_release(image->pixels[i].asset);
    (void)munmap(image->mapping, image->bytes);
    free(image->pixels);
    free(image->runs);
    free(image);
}
size_t gb_scene_image_allocation(const struct gb_scene_image *image)
{
    return image ? image->allocation : 0;
}
uint64_t gb_scene_image_id(const struct gb_scene_image *image)
{
    return image ? image->scene : 0;
}
uint32_t gb_scene_image_followers(const struct gb_scene_image *image)
{
    return image ? image->follower_count : 0;
}
struct gb_scene_follower gb_scene_image_follower(const struct gb_scene_image *image,
                                                 uint32_t ordinal)
{
    if (!image || ordinal >= image->follower_count)
        return (struct gb_scene_follower){.box = UINT64_MAX, .target = UINT64_MAX};
    bool wide = image->input.wide;
    const uint8_t *p = image->followers + (size_t)ordinal * (wide ? 24 : 16);
    uint64_t target = index_at(p, 1, wide);
    return (struct gb_scene_follower){.box = index_at(p, 0, wide),
                                      .target =
                                          (!wide && target == UINT32_MAX) ? UINT64_MAX : target,
                                      .identity = gb_get_u64(p + (wide ? 16 : 8))};
}
uint64_t gb_scene_image_marquee_nodes(const struct gb_scene_image *image)
{
    return image ? image->marquee_nodes : 0;
}
uint64_t gb_scene_image_revision(const struct gb_scene_image *image)
{
    return image ? image->revision : 0;
}
const struct gb_layout_input *gb_scene_image_layout(const struct gb_scene_image *image)
{
    return image ? &image->input : nullptr;
}
const struct gb_text_run *gb_scene_image_text(const struct gb_scene_image *image, uint64_t node)
{
    if (!image || node >= image->input.count)
        return nullptr;
    uint64_t index = index_at(image->run_indexes, node, image->input.wide);
    return (image->input.kinds[node] & GB_LAYOUT_KIND_MASK) == GB_VIEW_TEXT ? &image->runs[index]
                                                                            : nullptr;
}
uint64_t gb_scene_image_pixel_count(const struct gb_scene_image *image)
{
    return image ? gb_get_u64((const uint8_t *)image->mapping + 64) : 0;
}
int gb_scene_image_pixel_reference(const struct gb_scene_image *image, uint64_t index,
                                   struct gb_scene_pixel_reference *out)
{
    if (!image || !out || index >= gb_scene_image_pixel_count(image))
        return -EINVAL;
    const uint8_t *entry = image->pixel_records + index * 16;
    *out = (struct gb_scene_pixel_reference){gb_get_u64(entry), gb_get_u32(entry + 8)};
    return 0;
}
int gb_scene_image_bind_pixel(struct gb_scene_image *image, uint64_t index,
                              struct gb_pixel_asset *asset)
{
    struct gb_scene_pixel_reference reference;
    if (!image || image->references != 1 || index != image->bound ||
        gb_scene_image_pixel_reference(image, index, &reference))
        return -EINVAL;
    const struct gb_pixel_family *family = gb_pixel_asset_family(asset);
    if (!reference.resource) {
        if (asset)
            return -EINVAL;
    } else {
        if (!family || (reference.representation != GB_PIXEL_AUTO &&
                        reference.representation >= family->count))
            return -ERANGE;
        gb_pixel_asset_acquire(asset);
    }
    image->pixels[image->bound++] = (struct gb_image_run){asset, reference.representation};
    return 0;
}
const struct gb_image_run *gb_scene_image_pixels(const struct gb_scene_image *image, uint64_t node)
{
    if (!image || node >= image->input.count || image->bound != gb_scene_image_pixel_count(image) ||
        (image->input.kinds[node] & GB_LAYOUT_KIND_MASK) != GB_VIEW_IMAGE)
        return nullptr;
    return &image->pixels[index_at(image->run_indexes, node, image->input.wide)];
}
uint32_t gb_scene_image_background(const struct gb_scene_image *image, uint64_t node)
{
    return image && node < image->input.count ? image->backgrounds[node] : 0;
}
const struct gb_visual_style *gb_scene_image_visual(const struct gb_scene_image *image,
                                                    uint64_t node)
{
    if (!image || node >= image->input.count)
        return nullptr;
    if (!image->visual_indexes)
        return nullptr;
    uint32_t idx = image->visual_indexes[node];
    return idx < image->visual_count ? &image->visuals[idx] : nullptr;
}
struct gb_bytes gb_scene_image_provider(const struct gb_scene_image *image, uint64_t node)
{
    if (!image || !image->provider_indexes || node >= image->input.count)
        return (struct gb_bytes){0};
    uint32_t idx = image->provider_indexes[node];
    if (idx >= image->provider_count)
        return (struct gb_bytes){0};
    const uint8_t *rec = image->providers + (size_t)idx * 24;
    uint64_t off = gb_get_u64(rec);
    uint32_t len = gb_get_u32(rec + 8);
    return (struct gb_bytes){len ? image->ext_blob + off : nullptr, len};
}
uint64_t gb_scene_image_provider_id(const struct gb_scene_image *image, uint64_t node)
{
    if (!image || !image->provider_indexes || node >= image->input.count)
        return 0;
    uint32_t idx = image->provider_indexes[node];
    if (idx >= image->provider_count)
        return 0;
    const uint8_t *rec = image->providers + (size_t)idx * 24;
    return gb_get_u64(rec + 16);
}
uint64_t gb_scene_image_semantic_count(const struct gb_scene_image *image)
{
    return image ? image->semantic_count : 0;
}
int gb_scene_image_semantic_at(const struct gb_scene_image *image, uint64_t index,
                               struct gb_semantic_node *out)
{
    if (!image || !out || index >= image->semantic_count)
        return -EINVAL;
    const uint8_t *rec = image->semantics + (size_t)index * 32;
    uint32_t id_off = gb_get_u32(rec + 12), id_len = gb_get_u32(rec + 16);
    uint32_t lbl_off = gb_get_u32(rec + 20), lbl_len = gb_get_u32(rec + 24);
    *out = (struct gb_semantic_node){
        .node = gb_get_u64(rec),
        .role = (enum gb_semantic_role)gb_get_u32(rec + 8),
        .accessibility_id = {id_len ? image->ext_blob + id_off : nullptr, id_len},
        .label = {lbl_len ? image->ext_blob + lbl_off : nullptr, lbl_len}};
    return 0;
}
static int paint_item(const void *owner, uint64_t node, uint64_t source, struct gb_paint_item *out)
{
    (void)source;
    const struct gb_scene_image *image = owner;
    if (!out || node >= image->input.count)
        return -EINVAL;
    if (image->bound != gb_scene_image_pixel_count(image))
        return -EAGAIN;
    const struct gb_image_run *pixels = gb_scene_image_pixels(image, node);
    *out = (struct gb_paint_item){.background = image->backgrounds[node],
                                  .text = gb_scene_image_text(image, node),
                                  .image = pixels && pixels->asset ? pixels : nullptr,
                                  .visual = gb_scene_image_visual(image, node),
                                  .provider_subtree = gb_scene_image_provider(image, node),
                                  .provider_admitted = true,
                                  .provider_identity = gb_scene_image_provider_id(image, node)};
    return 0;
}
struct gb_bytes gb_scene_image_surface_elements(const struct gb_scene_image *image)
{
    return image->surface_elements;
}
struct gb_paint_source gb_scene_image_paint(struct gb_scene_image *image)
{
    return (struct gb_paint_source){image,  acquire, release, paint_item, image && image->hit_test,
                                    nullptr};
}
static void ovr_acquire(void *owner)
{
    struct gb_scene_paint_override *ovr = owner;
    gb_scene_image_acquire(ovr->image);
}
static void ovr_release(void *owner)
{
    struct gb_scene_paint_override *ovr = owner;
    gb_scene_image_release(ovr->image);
}
static int ovr_paint_item(const void *owner, uint64_t node, uint64_t source,
                          struct gb_paint_item *out)
{
    const struct gb_scene_paint_override *ovr = owner;
    int r = paint_item(ovr->image, node, source, out);
    if (r)
        return r;
    if (ovr->backgrounds)
        out->background = ovr->backgrounds[node];
    if (ovr->visuals)
        out->visual = gb_visual_style_is_plain(&ovr->visuals[node]) ? nullptr : &ovr->visuals[node];
    if (ovr->marquee_cycles && ovr->marquee_cycles[node] > 0.0) {
        out->marquee_offset = ovr->marquee_offsets ? ovr->marquee_offsets[node] : 0.0;
        out->marquee_cycle = ovr->marquee_cycles[node];
    }
    if (ovr->box_override_mask && ovr->box_override_mask[node]) {
        out->has_box_override = true;
        if (ovr->box_override_sp120)
            out->box_override_sp120 = ovr->box_override_sp120[node];
        if (ovr->box_override_phys) {
            out->has_box_override_phys = true;
            out->box_override_phys = ovr->box_override_phys[node];
        }
    }
    return 0;
}
struct gb_paint_source gb_scene_image_paint_override(struct gb_scene_paint_override *ovr)
{
    return (struct gb_paint_source){
        ovr,    ovr_acquire, ovr_release, ovr_paint_item, ovr && ovr->image && ovr->image->hit_test,
        nullptr};
}
void gb_scene_image_rebind_paint(struct gb_paint_frame *frame, struct gb_scene_image *image)
{
    gb_paint_frame_rebind_owner(frame, image, acquire, release);
}
