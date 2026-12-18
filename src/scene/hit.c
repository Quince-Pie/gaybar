#include "hit.h"
#include "worker/wire.h"
#include <errno.h>
#include <fcntl.h>
#include <float.h>
#include <limits.h>
#include <math.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

enum {
    MAGIC = 0x32494847,
    HEADER = 80,
    INDEXED = 1,
    SOURCE_WIDE = 2,
    FRAME_WIDE = 4,
    SCROLL_EXTENTS = 16,
    MATERIALS = 32,
    MATERIAL_ONLY = 64,
    LEAF = 8,
    DEPTH = sizeof(size_t) * CHAR_BIT
};
static_assert(sizeof(struct gb_hit_bounds) == 32 && sizeof(struct gb_geometry_record) == 40 &&
              sizeof(struct gb_hit_scroll) == 40 && sizeof(struct gb_material_box) == 32);
static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ && sizeof(double) == 8 &&
              DBL_MANT_DIG == 53 && DBL_MAX_EXP == 1024);
struct gb_hit_image {
    void *mapping;
    dev_t device;
    ino_t inode;
    uint64_t minimum_sources;
    size_t bytes, allocation, references;
    uint64_t count, groups, boxes, scroll_count;
    const struct gb_geometry_record *frames;
    const void *sources, *frame_indexes;
    const double (*padding)[4];
    const struct gb_hit_bounds *clips, *nodes;
    const struct gb_hit_scroll *scrolls;
    const struct gb_material_box *materials;
    uint32_t flags, material_count;
};
struct branch {
    uint64_t first, groups, root;
};
struct build_frame {
    struct branch branch;
    uint8_t phase;
};
struct positions {
    size_t frames, sources, padding, clips, indexes, nodes, scrolls, materials, bytes, rounded,
        allocation;
    uint64_t groups, branches;
};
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
static int plane(size_t *cursor, uint64_t count, size_t width, size_t *offset)
{
    size_t aligned, bytes;
    if (count > SIZE_MAX || ckd_add(&aligned, *cursor, 7) || ckd_mul(&bytes, (size_t)count, width))
        return -EOVERFLOW;
    aligned &= ~(size_t)7;
    *offset = aligned;
    return ckd_add(cursor, aligned, bytes) ? -EOVERFLOW : 0;
}
static int positions(uint64_t count, uint64_t boxes, uint64_t padding, uint64_t scrolls,
                     uint32_t materials, uint32_t flags, struct positions *p)
{
    if (!boxes || padding > boxes || scrolls > boxes ||
        (flags & ~(uint32_t)(INDEXED | SOURCE_WIDE | FRAME_WIDE | SCROLL_EXTENTS | MATERIALS |
                             MATERIAL_ONLY)) ||
        ((flags & MATERIALS) != 0) != (materials != 0) ||
        ((flags & MATERIAL_ONLY) && (!materials || count || padding || scrolls)) ||
        (!(flags & SCROLL_EXTENTS) && scrolls != 0) || ((flags & SCROLL_EXTENTS) && !scrolls) ||
        (!(flags & FRAME_WIDE) && boxes - 1 > UINT32_MAX))
        return -EPROTO;
    *p = (struct positions){.bytes = HEADER + (materials ? 8u : 0u)};
    if (flags & MATERIAL_ONLY)
        boxes = 0;
    p->groups = flags & INDEXED ? count / LEAF + (count % LEAF != 0) : 0;
    if (p->groups && ckd_mul(&p->branches, p->groups, 2))
        return -EOVERFLOW;
    if (p->branches)
        --p->branches;
    int r;
    if ((r = plane(&p->bytes, boxes, sizeof(struct gb_geometry_record), &p->frames)) ||
        (r = plane(&p->bytes, boxes, flags & SOURCE_WIDE ? 8 : 4, &p->sources)) ||
        (r = plane(&p->bytes, padding, 4 * sizeof(double), &p->padding)) ||
        (r = plane(&p->bytes, count, sizeof(struct gb_hit_bounds), &p->clips)) ||
        (r = plane(&p->bytes, count, flags & FRAME_WIDE ? 8 : 4, &p->indexes)) ||
        (r = plane(&p->bytes, p->branches, sizeof(struct gb_hit_bounds), &p->nodes)) ||
        (r = plane(&p->bytes, scrolls, sizeof(struct gb_hit_scroll), &p->scrolls)))
        return r;
    if (materials &&
        (r = plane(&p->bytes, materials, sizeof(struct gb_material_box), &p->materials)))
        return r;
    if (p->bytes > INT64_MAX)
        return -EOVERFLOW;
    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0 || ((size_t)page & ((size_t)page - 1)))
        return -EINVAL;
    if (ckd_add(&p->rounded, p->bytes, (size_t)page - 1))
        return -EOVERFLOW;
    p->rounded &= ~((size_t)page - 1);
    return ckd_add(&p->allocation, p->rounded, sizeof(struct gb_hit_image)) ? -EOVERFLOW : 0;
}
static uint32_t flags_for(const struct gb_paint_frame *paint, enum gb_hit_index strategy)
{
    const struct gb_geometry_frame *geometry = gb_paint_frame_geometry(paint);
    if (gb_paint_material_only(paint))
        return MATERIAL_ONLY | MATERIALS |
               (gb_geometry_frame_count(geometry) - 1 > UINT32_MAX ? FRAME_WIDE : 0u);
    return (gb_paint_material_count(paint) ? MATERIALS : 0u) |
           (strategy == GB_HIT_ORDERED ? INDEXED : 0u) |
           (gb_geometry_frame_input(geometry)->wide ? SOURCE_WIDE : 0u) |
           (gb_geometry_frame_count(geometry) - 1 > UINT32_MAX ? FRAME_WIDE : 0u) |
           (gb_geometry_frame_scroll_count(geometry) ? SCROLL_EXTENTS : 0u);
}
static struct gb_hit_bounds joined(struct gb_hit_bounds a, struct gb_hit_bounds b)
{
    return (struct gb_hit_bounds){fmin(a.left, b.left), fmin(a.top, b.top), fmax(a.right, b.right),
                                  fmax(a.bottom, b.bottom)};
}
static struct branch left(struct branch parent)
{
    uint64_t half = parent.groups / 2;
    return (struct branch){parent.first, half, parent.root - 2 * (parent.groups - half)};
}
static struct branch right(struct branch parent)
{
    uint64_t half = parent.groups / 2;
    return (struct branch){parent.first + half, parent.groups - half, parent.root - 1};
}
static bool same(struct gb_hit_bounds a, struct gb_hit_bounds b)
{
    return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
}
/* Postorder aggregates, independently validated before any query. Control depth
 * follows binary subdivision of representable indexes, not source scene depth. */
static int index_build(const struct gb_hit_bounds *clips, uint64_t count,
                       struct gb_hit_bounds *output, const struct gb_hit_bounds *validated,
                       const struct positions *p)
{
    if (!p->groups)
        return 0;
    struct build_frame stack[DEPTH] = {{{0, p->groups, p->branches - 1}, 0}};
    size_t depth = 1;
    while (depth) {
        struct build_frame *f = &stack[depth - 1];
        struct branch b = f->branch;
        if (b.groups > 1 && f->phase < 2) {
            struct branch child = f->phase++ ? right(b) : left(b);
            if (depth == DEPTH)
                return -EOVERFLOW;
            stack[depth++] = (struct build_frame){child, 0};
            continue;
        }
        struct gb_hit_bounds box;
        if (b.groups == 1) {
            uint64_t first = b.first * LEAF, end = count - first < LEAF ? count : first + LEAF;
            box = clips[first];
            for (uint64_t i = first + 1; i < end; ++i)
                box = joined(box, clips[i]);
        } else {
            const struct gb_hit_bounds *nodes = validated ? validated : output;
            box = joined(nodes[left(b).root], nodes[right(b).root]);
        }
        if (validated) {
            if (!same(box, validated[b.root]))
                return -EPROTO;
        } else
            output[b.root] = box;
        --depth;
    }
    return 0;
}
static bool valid_clip(struct gb_hit_bounds b, double width, double height)
{
    return isfinite(b.left) && isfinite(b.top) && isfinite(b.right) && isfinite(b.bottom) &&
           b.left >= 0 && b.top >= 0 && b.left < b.right && b.top < b.bottom && b.right <= width &&
           b.bottom <= height;
}
static bool valid_record(const struct gb_geometry_record *r, uint64_t padding)
{
    if (!isfinite(r->x) || !isfinite(r->y) || !isfinite(r->width) || !isfinite(r->height) ||
        r->width < 0 || r->height < 0 || (r->meta >> 1) > padding)
        return false;
    return !(r->meta & GB_GEOMETRY_HIDDEN) || (r->meta == GB_GEOMETRY_HIDDEN && r->x == 0 &&
                                               r->y == 0 && r->width == 0 && r->height == 0);
}
int gb_hit_image_required(const struct gb_paint_frame *paint, enum gb_hit_index strategy,
                          size_t *bytes)
{
    if (!paint || !bytes || (strategy != GB_HIT_LINEAR && strategy != GB_HIT_ORDERED))
        return -EINVAL;
    const struct gb_geometry_frame *geom = gb_paint_frame_geometry(paint);
    struct gb_geometry_storage g = gb_geometry_frame_storage(geom);
    struct positions p;
    bool only = gb_paint_material_only(paint);
    int r = positions(gb_paint_frame_hit_count(paint), g.count, only ? 0 : g.padding_count,
                      only ? 0 : gb_geometry_frame_scroll_count(geom),
                      gb_paint_material_count(paint), flags_for(paint, strategy), &p);
    if (!r)
        *bytes = p.allocation;
    return r;
}
int gb_hit_image_prepare(int *out, const struct gb_paint_frame *paint, uint64_t geometry,
                         enum gb_hit_index strategy, size_t budget)
{
    if (!out || !paint || !geometry || (strategy != GB_HIT_LINEAR && strategy != GB_HIT_ORDERED))
        return -EINVAL;
    const struct gb_geometry_frame *frame = gb_paint_frame_geometry(paint);
    const struct gb_layout_input *input = gb_geometry_frame_input(frame);
    struct gb_geometry_storage g = gb_geometry_frame_storage(frame);
    uint64_t count = gb_paint_frame_hit_count(paint);
    uint64_t scroll_count = gb_geometry_frame_scroll_count(frame);
    const struct gb_geometry_scroll *gscrolls = gb_geometry_frame_scrolls(frame);
    uint32_t flags = flags_for(paint, strategy);
    if (flags & MATERIAL_ONLY)
        g.padding_count = scroll_count = 0;
    uint32_t material_count = gb_paint_material_count(paint);
    struct positions p;
    int r = positions(count, g.count, g.padding_count, scroll_count, material_count, flags, &p);
    if (r || p.allocation > budget)
        return r ? r : -ENOSPC;
    int fd = memfd_create("gaybar-hit", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    if (fd < 0)
        return -errno;
    void *mapping = MAP_FAILED;
    if (ftruncate(fd, (off_t)p.bytes)) {
        r = -errno;
        goto done;
    }
    mapping = mmap(nullptr, p.bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mapping == MAP_FAILED) {
        r = -errno;
        goto done;
    }
    uint8_t *bytes = mapping;
    double viewport[2];
    gb_geometry_frame_viewport(frame, viewport);
    gb_put_u32(bytes, MAGIC);
    gb_put_u32(bytes + 4, flags);
    gb_put_u64(bytes + 8, p.bytes);
    gb_put_u64(bytes + 16, gb_paint_frame_scene(paint));
    gb_put_u64(bytes + 24, geometry);
    gb_put_u64(bytes + 32, count);
    gb_put_u64(bytes + 40, g.count);
    gb_put_u64(bytes + 48, g.padding_count);
    memcpy(bytes + 56, viewport, sizeof(viewport));
    gb_put_u64(bytes + 72, scroll_count);
    if (material_count) {
        gb_put_u64(bytes + HEADER, material_count);
        memcpy(bytes + p.materials, gb_paint_material_boxes(paint),
               (size_t)material_count * sizeof(struct gb_material_box));
    }
    if (flags & MATERIAL_ONLY)
        goto seal;
    struct gb_geometry_record *frames = (void *)(bytes + p.frames);
    memcpy(frames, g.boxes, (size_t)g.count * sizeof(*g.boxes));
    size_t override_count = gb_paint_frame_box_override_count(paint);
    for (size_t i = 0; i < override_count; ++i) {
        uint64_t node = 0;
        struct gb_layout_log_box sp = {0};
        if (gb_paint_frame_box_override_at(paint, i, &node, &sp) && node < g.count &&
            !(frames[node].meta & GB_GEOMETRY_HIDDEN)) {
            frames[node].x = (double)sp.u0 / 120.0;
            frames[node].y = (double)sp.v0 / 120.0;
            frames[node].width = fmax(0.0, (double)((int64_t)sp.u1 - (int64_t)sp.u0) / 120.0);
            frames[node].height = fmax(0.0, (double)((int64_t)sp.v1 - (int64_t)sp.v0) / 120.0);
        }
    }
    memcpy(bytes + p.sources, input->sources, (size_t)g.count * (input->wide ? 8u : 4u));
    if (g.padding_count)
        memcpy(bytes + p.padding, g.padding, (size_t)g.padding_count * sizeof(*g.padding));
    struct gb_hit_bounds *clips = (void *)(bytes + p.clips);
    const struct gb_paint_hit *hits = gb_paint_frame_hits(paint);
    for (uint64_t i = 0; i < count; ++i) {
        if (hits[i].frame >= g.count || (g.boxes[hits[i].frame].meta & GB_GEOMETRY_HIDDEN) ||
            !valid_clip(hits[i].box, viewport[0], viewport[1])) {
            r = -EPROTO;
            goto done;
        }
        clips[i] = hits[i].box;
        index_put(bytes + p.indexes, i, (flags & FRAME_WIDE) != 0, hits[i].frame);
    }
    if (scroll_count) {
        struct gb_hit_scroll *out_scrolls = (void *)(bytes + p.scrolls);
        for (uint64_t i = 0; i < scroll_count; ++i) {
            if (gscrolls[i].node >= g.count || (i && gscrolls[i].node <= gscrolls[i - 1].node) ||
                !isfinite(gscrolls[i].max_x) || gscrolls[i].max_x < 0 ||
                !isfinite(gscrolls[i].max_y) || gscrolls[i].max_y < 0 ||
                (gscrolls[i].axes & ~(uint32_t)(GB_SCROLL_AXIS_X | GB_SCROLL_AXIS_Y))) {
                r = -EPROTO;
                goto done;
            }
            out_scrolls[i] = (struct gb_hit_scroll){
                .box = gscrolls[i].node,
                .source = index_at(input->sources, gscrolls[i].node, input->wide),
                .max_x = gscrolls[i].max_x,
                .max_y = gscrolls[i].max_y,
                .axes = gscrolls[i].axes};
        }
    }
    r = index_build(clips, count, (void *)(bytes + p.nodes), nullptr, &p);
    if (r)
        goto done;
seal:
    if (munmap(mapping, p.bytes)) {
        r = -errno;
        goto done;
    }
    mapping = MAP_FAILED;
    if (fcntl(fd, F_ADD_SEALS, F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_WRITE | F_SEAL_SEAL))
        r = -errno;
done:
    if (mapping != MAP_FAILED)
        (void)munmap(mapping, p.bytes);
    if (r)
        (void)close(fd);
    else
        *out = fd;
    return r;
}
static int map_image(struct gb_hit_image **out, int fd, const struct gb_hit_context *expected,
                     size_t budget, bool reuse)
{
    if (!out || !expected || !expected->scene || !expected->geometry || !expected->sources ||
        !expected->boxes || !isfinite(expected->width) || !isfinite(expected->height) ||
        expected->width < 0 || expected->height < 0)
        return -EINVAL;
    struct stat info;
    if (fstat(fd, &info))
        return -errno;
    if (!S_ISREG(info.st_mode) || info.st_size < HEADER || (uint64_t)info.st_size > SIZE_MAX)
        return -EPROTO;
    /* The previous mapping pins this inode. Immutability and full validation
     * therefore hold for another fd to the same file and the same frame context. */
    struct gb_hit_image *prior = reuse ? *out : nullptr;
    if (prior && prior->device == info.st_dev && prior->inode == info.st_ino) {
        const uint8_t *h = prior->mapping;
        double viewport[2];
        memcpy(viewport, h + 56, sizeof(viewport));
        if (expected->scene != gb_get_u64(h + 16) || expected->geometry != gb_get_u64(h + 24) ||
            expected->boxes != gb_get_u64(h + 40) || expected->sources < prior->minimum_sources ||
            expected->width != viewport[0] || expected->height != viewport[1])
            return -EPROTO;
        return prior->allocation <= budget ? 0 : -ENOSPC;
    }
    int seals = fcntl(fd, F_GET_SEALS);
    if (seals < 0)
        return -errno;
    int required = F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_WRITE | F_SEAL_SEAL;
    if ((seals & required) != required)
        return -EPERM;
    uint8_t header[HEADER];
    ssize_t got;
    do {
        got = pread(fd, header, sizeof(header), 0);
    } while (got < 0 && errno == EINTR);
    if (got != HEADER)
        return got < 0 ? -errno : -EPROTO;
    uint64_t count = gb_get_u64(header + 32), boxes = gb_get_u64(header + 40),
             padding = gb_get_u64(header + 48), scroll_count = gb_get_u64(header + 72);
    uint32_t flags = gb_get_u32(header + 4);
    struct positions p;
    uint32_t material_count = 0;
    if (flags & MATERIALS) {
        uint8_t extra[8];
        do {
            got = pread(fd, extra, sizeof(extra), HEADER);
        } while (got < 0 && errno == EINTR);
        if (got != sizeof(extra) || gb_get_u64(extra) > UINT32_MAX)
            return -EPROTO;
        material_count = gb_get_u32(extra);
        if (material_count > boxes)
            return -EPROTO;
    }
    int r = positions(count, boxes, padding, scroll_count, material_count, flags, &p);
    if (r)
        return r;
    double viewport[2];
    memcpy(viewport, header + 56, sizeof(viewport));
    if (gb_get_u32(header) != MAGIC || gb_get_u64(header + 8) != p.bytes ||
        (uint64_t)info.st_size != p.bytes || gb_get_u64(header + 16) != expected->scene ||
        gb_get_u64(header + 24) != expected->geometry || boxes != expected->boxes ||
        viewport[0] != expected->width || viewport[1] != expected->height)
        return -EPROTO;
    if (p.allocation > budget)
        return -ENOSPC;
    void *mapping = mmap(nullptr, p.bytes, PROT_READ, MAP_SHARED, fd, 0);
    if (mapping == MAP_FAILED)
        return -errno;
    const uint8_t *bytes = mapping;
    const struct gb_geometry_record *frames = (const void *)(bytes + p.frames);
    const void *sources = bytes + p.sources, *indexes = bytes + p.indexes;
    const double (*pads)[4] = (const void *)(bytes + p.padding);
    const struct gb_hit_bounds *clips = (const void *)(bytes + p.clips),
                               *nodes = (const void *)(bytes + p.nodes);
    const struct gb_hit_scroll *scrolls =
        scroll_count ? (const void *)(bytes + p.scrolls) : nullptr;
    for (uint64_t i = 0; i < padding; ++i)
        for (unsigned axis = 0; axis < 4; ++axis)
            if (!isfinite(pads[i][axis]) || pads[i][axis] < 0) {
                r = -EPROTO;
                goto done;
            }
    const struct gb_material_box *materials =
        material_count ? (const void *)(bytes + p.materials) : nullptr;
    uint64_t minimum_sources = 0;
    for (uint32_t i = 0; i < material_count; ++i) {
        struct gb_layout_log_box b = materials[i].rect;
        if (materials[i].source >= expected->sources || !isfinite(materials[i].radius) ||
            (materials[i].radius < 0 && materials[i].radius != -1) || b.u0 < 0 || b.v0 < 0 ||
            b.u0 >= b.u1 || b.v0 >= b.v1 || (double)b.u1 > ceil(viewport[0] * 120) ||
            (double)b.v1 > ceil(viewport[1] * 120)) {
            r = -EPROTO;
            goto done;
        }
        if (materials[i].source >= minimum_sources)
            minimum_sources = materials[i].source + 1;
    }
    if (flags & MATERIAL_ONLY)
        boxes = 0;
    for (uint64_t i = 0; i < boxes; ++i) {
        uint64_t source = index_at(sources, i, (flags & SOURCE_WIDE) != 0);
        if (source >= expected->sources || !valid_record(&frames[i], padding)) {
            r = -EPROTO;
            goto done;
        }
        if (source >= minimum_sources)
            minimum_sources = source + 1;
    }
    for (uint64_t i = 0; i < scroll_count; ++i) {
        const struct gb_hit_scroll *sc = &scrolls[i];
        if (sc->box >= boxes || (i && sc->box <= scrolls[i - 1].box) ||
            sc->source != index_at(sources, sc->box, (flags & SOURCE_WIDE) != 0) ||
            !isfinite(sc->max_x) || sc->max_x < 0 || !isfinite(sc->max_y) || sc->max_y < 0 ||
            (sc->axes & ~(uint32_t)(GB_SCROLL_AXIS_X | GB_SCROLL_AXIS_Y)) || sc->pad != 0) {
            r = -EPROTO;
            goto done;
        }
    }
    for (uint64_t i = 0; i < count; ++i) {
        uint64_t node = index_at(indexes, i, (flags & FRAME_WIDE) != 0);
        if (node >= boxes || !valid_clip(clips[i], viewport[0], viewport[1])) {
            r = -EPROTO;
            goto done;
        }
        const struct gb_geometry_record *box = &frames[node];
        if ((box->meta & GB_GEOMETRY_HIDDEN) || clips[i].left < box->x || clips[i].top < box->y ||
            clips[i].right > box->x + box->width || clips[i].bottom > box->y + box->height) {
            r = -EPROTO;
            goto done;
        }
    }
    r = index_build(clips, count, nullptr, nodes, &p);
    if (r)
        goto done;
    struct gb_hit_image *image = malloc(sizeof(*image));
    if (!image) {
        r = -ENOMEM;
        goto done;
    }
    *image = (struct gb_hit_image){.mapping = mapping,
                                   .device = info.st_dev,
                                   .inode = info.st_ino,
                                   .minimum_sources = minimum_sources,
                                   .bytes = p.bytes,
                                   .allocation = p.allocation,
                                   .references = 1,
                                   .count = count,
                                   .groups = p.groups,
                                   .boxes = boxes,
                                   .scroll_count = scroll_count,
                                   .frames = frames,
                                   .sources = sources,
                                   .frame_indexes = indexes,
                                   .padding = pads,
                                   .clips = clips,
                                   .nodes = p.groups ? nodes : nullptr,
                                   .scrolls = scrolls,
                                   .materials = materials,
                                   .material_count = material_count,
                                   .flags = flags};
    struct gb_hit_image *old = *out;
    *out = image;
    gb_hit_image_release(old);
    return 0;
done:
    (void)munmap(mapping, p.bytes);
    return r;
}
int gb_hit_image_map(struct gb_hit_image **out, int fd, const struct gb_hit_context *expected,
                     size_t budget)
{
    return map_image(out, fd, expected, budget, false);
}
int gb_hit_image_refresh(struct gb_hit_image **out, int fd, const struct gb_hit_context *expected,
                         size_t budget)
{
    return map_image(out, fd, expected, budget, true);
}
void gb_hit_image_acquire(struct gb_hit_image *image)
{
    if (image && image->references++ == SIZE_MAX)
        abort();
}
void gb_hit_image_release(struct gb_hit_image *image)
{
    if (!image || --image->references)
        return;
    (void)munmap(image->mapping, image->bytes);
    free(image);
}
size_t gb_hit_image_allocation(const struct gb_hit_image *image)
{
    return image ? image->allocation : 0;
}
const struct gb_material_box *gb_hit_image_materials(const struct gb_hit_image *image,
                                                     uint32_t *count)
{
    *count = image ? image->material_count : 0;
    return image ? image->materials : nullptr;
}
bool gb_hit_image_material_only(const struct gb_hit_image *image)
{
    return image && (image->flags & MATERIAL_ONLY);
}
uint64_t gb_hit_image_count(const struct gb_hit_image *image)
{
    return image ? image->count : 0;
}
static bool contains(struct gb_hit_bounds b, double x, double y)
{
    return x >= b.left && x < b.right && y >= b.top && y < b.bottom;
}
static int scan(const struct gb_hit_image *image, uint64_t first, uint64_t end, double x, double y,
                uint64_t *box)
{
    if (!first)
        first = 1; /* The frontmost region was already tested by locate(). */
    while (first < end) {
        uint64_t index = first++;
        if (contains(image->clips[index], x, y)) {
            *box = index_at(image->frame_indexes, index, (image->flags & FRAME_WIDE) != 0);
            return 1;
        }
    }
    return 0;
}
int gb_hit_image_locate(const struct gb_hit_image *image, double x, double y, uint64_t *box)
{
    if (!image || !box || !isfinite(x) || !isfinite(y))
        return -EINVAL;
    if (!image->count)
        return 0;
    double viewport[2];
    memcpy(viewport, (const uint8_t *)image->mapping + 56, sizeof(viewport));
    if (x < 0 || y < 0 || x >= viewport[0] || y >= viewport[1])
        return 0;
    if (contains(image->clips[0], x, y)) {
        *box = index_at(image->frame_indexes, 0, (image->flags & FRAME_WIDE) != 0);
        return 1;
    }
    if (image->count == 1)
        return 0;
    if (!image->groups)
        return scan(image, 0, image->count, x, y, box);
    struct branch stack[DEPTH];
    size_t depth = 0;
    struct branch b = {0, image->groups, 2 * image->groups - 2};
    for (;;) {
        if (contains(image->nodes[b.root], x, y)) {
            if (b.groups > 1) {
                if (depth == DEPTH)
                    abort();
                stack[depth++] = right(b);
                b = left(b);
                continue;
            }
            uint64_t first = b.first * LEAF;
            uint64_t end = image->count - first < LEAF ? image->count : first + LEAF;
            if (scan(image, first, end, x, y, box))
                return 1;
        }
        if (!depth)
            return 0;
        b = stack[--depth];
    }
}
int gb_hit_image_query(const struct gb_hit_image *image, double x, double y, uint64_t *source)
{
    if (!source)
        return -EINVAL;
    uint64_t box;
    int r = gb_hit_image_locate(image, x, y, &box);
    if (r == 1)
        *source = index_at(image->sources, box, (image->flags & SOURCE_WIDE) != 0);
    return r;
}
int gb_hit_image_target(const struct gb_hit_image *image, uint64_t box, struct gb_hit_target *out)
{
    if (!image || !out || box >= image->boxes)
        return -EINVAL;
    const struct gb_geometry_record *r = &image->frames[box];
    struct gb_hit_target target = {
        .source = index_at(image->sources, box, (image->flags & SOURCE_WIDE) != 0),
        .geometry = {.x = r->x,
                     .y = r->y,
                     .width = r->width,
                     .height = r->height,
                     .flags = r->meta & GB_GEOMETRY_HIDDEN}};
    uint64_t padding = r->meta >> 1;
    if (padding)
        memcpy(target.geometry.padding, image->padding[padding - 1],
               sizeof(target.geometry.padding));
    *out = target;
    return 0;
}
uint64_t gb_hit_image_scroll_count(const struct gb_hit_image *image)
{
    return image ? image->scroll_count : 0;
}
int gb_hit_image_scroll(const struct gb_hit_image *image, uint64_t box, struct gb_hit_scroll *out)
{
    if (!image || !out || box >= image->boxes)
        return -EINVAL;
    uint64_t low = 0, high = image->scroll_count;
    while (low < high) {
        uint64_t mid = low + (high - low) / 2;
        if (image->scrolls[mid].box < box)
            low = mid + 1;
        else
            high = mid;
    }
    if (low < image->scroll_count && image->scrolls[low].box == box) {
        *out = image->scrolls[low];
        return 1;
    }
    return 0;
}
int gb_hit_image_source_scroll(const struct gb_hit_image *image, uint64_t source,
                               struct gb_hit_scroll *out)
{
    if (!image || !out)
        return -EINVAL;
    for (uint64_t i = 0; i < image->scroll_count; ++i) {
        if (image->scrolls[i].source == source &&
            !(image->frames[image->scrolls[i].box].meta & GB_GEOMETRY_HIDDEN)) {
            *out = image->scrolls[i];
            return 1;
        }
    }
    return 0;
}
