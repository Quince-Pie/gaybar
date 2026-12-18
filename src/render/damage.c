#include "damage.h"
#include <stdlib.h>
#include <string.h>

static int32_t lo(int32_t a, int32_t b)
{
    return a < b ? a : b;
}
static int32_t hi(int32_t a, int32_t b)
{
    return a > b ? a : b;
}
static bool empty(struct gb_damage_rect a)
{
    return a.l >= a.r || a.t >= a.b;
}
static struct gb_damage_rect box(struct gb_damage_rect a, struct gb_damage_rect b)
{
    return (struct gb_damage_rect){lo(a.l, b.l), lo(a.t, b.t), hi(a.r, b.r), hi(a.b, b.b)};
}
static struct gb_damage_rect intersect(struct gb_damage_rect a, struct gb_damage_rect b)
{
    return (struct gb_damage_rect){hi(a.l, b.l), hi(a.t, b.t), lo(a.r, b.r), lo(a.b, b.b)};
}
static bool contains(struct gb_damage_rect a, struct gb_damage_rect b)
{
    return a.l <= b.l && a.t <= b.t && a.r >= b.r && a.b >= b.b;
}
static uint64_t pixels(struct gb_damage_rect a)
{
    return empty(a) ? 0 : (uint64_t)(a.r - a.l) * (uint32_t)(a.b - a.t);
}
static uint64_t excess(struct gb_damage_rect a, struct gb_damage_rect b)
{
    return pixels(box(a, b)) + pixels(intersect(a, b)) - pixels(a) - pixels(b);
}
static void combine(struct gb_damage_rect *rs, uint32_t *count)
{
    uint32_t left = 0, right = 1;
    uint64_t best = UINT64_MAX, area = UINT64_MAX;
    for (uint32_t i = 0; i < *count; ++i)
        for (uint32_t j = i + 1; j < *count; ++j) {
            uint64_t cost = excess(rs[i], rs[j]), size = pixels(box(rs[i], rs[j]));
            if (cost < best || (cost == best && size < area)) {
                best = cost;
                area = size;
                left = i;
                right = j;
            }
        }
    rs[left] = box(rs[left], rs[right]);
    rs[right] = rs[--*count];
}
void gb_damage_add(struct gb_damage *a, struct gb_damage_rect r)
{
    r.l = hi(0, r.l);
    r.t = hi(0, r.t);
    if (a->count == GB_DAMAGE_FULL || empty(r))
        return;
    for (uint32_t i = 0; i < a->count;) {
        struct gb_damage_rect v = a->rects[i];
        if (contains(v, r))
            return;
        if (contains(r, v) || !excess(r, v)) {
            r = box(r, v);
            a->rects[i] = a->rects[--a->count];
            i = 0;
        } else
            ++i;
    }
    if (a->count < GB_DAMAGE_RECTS) {
        a->rects[a->count++] = r;
        return;
    }
    struct gb_damage_rect rs[GB_DAMAGE_RECTS + 1];
    memcpy(rs, a->rects, sizeof(a->rects));
    rs[GB_DAMAGE_RECTS] = r;
    uint32_t n = GB_DAMAGE_RECTS + 1;
    combine(rs, &n);
    memcpy(a->rects, rs, sizeof(a->rects));
}
void gb_damage_join(struct gb_damage *a, const struct gb_damage *b)
{
    if (a->count == GB_DAMAGE_FULL || a == b)
        return;
    if (b->count == GB_DAMAGE_FULL) {
        a->count = GB_DAMAGE_FULL;
        return;
    }
    for (uint32_t i = 0; i < b->count; ++i)
        gb_damage_add(a, b->rects[i]);
}
bool gb_damage_intersects(const struct gb_damage *a, struct gb_damage_rect r)
{
    if (empty(r))
        return false;
    if (a->count == GB_DAMAGE_FULL)
        return true;
    for (uint32_t i = 0; i < a->count; ++i)
        if (!empty(intersect(a->rects[i], r)))
            return true;
    return false;
}
bool gb_damage_valid(const struct gb_damage *a, uint32_t w, uint32_t h)
{
    if (!a || a->count == GB_DAMAGE_FULL)
        return true;
    if (a->count > GB_DAMAGE_RECTS)
        return false;
    for (uint32_t i = 0; i < a->count; ++i) {
        struct gb_damage_rect v = a->rects[i];
        if (v.l < 0 || v.t < 0 || empty(v) || (uint32_t)v.r > w || (uint32_t)v.b > h)
            return false;
    }
    return true;
}
void gb_damage_limit(struct gb_damage *a, uint32_t n)
{
    if (!n && a->count) {
        a->count = GB_DAMAGE_FULL;
        return;
    }
    while (a->count != GB_DAMAGE_FULL && a->count > n)
        combine(a->rects, &a->count);
}
static void insert(int32_t *v, unsigned n, int32_t value)
{
    while (n && v[n - 1] > value) {
        v[n] = v[n - 1];
        --n;
    }
    v[n] = value;
}
uint64_t gb_damage_pixels(const struct gb_damage *a, uint32_t w, uint32_t h)
{
    if (!a || a->count == GB_DAMAGE_FULL)
        return (uint64_t)w * h;
    if (a->count == 1)
        return pixels(a->rects[0]);
    int32_t xs[2 * GB_DAMAGE_RECTS];
    unsigned nx = 0;
    for (uint32_t i = 0; i < a->count; ++i) {
        insert(xs, nx++, a->rects[i].l);
        insert(xs, nx++, a->rects[i].r);
    }
    uint64_t total = 0;
    for (unsigned x = 1; x < nx; ++x)
        if (xs[x] > xs[x - 1]) {
            unsigned order[GB_DAMAGE_RECTS], n = 0;
            for (uint32_t i = 0; i < a->count; ++i)
                if (a->rects[i].l < xs[x] && a->rects[i].r > xs[x - 1]) {
                    unsigned j = n++;
                    while (j && a->rects[order[j - 1]].t > a->rects[i].t) {
                        order[j] = order[j - 1];
                        --j;
                    }
                    order[j] = i;
                }
            int32_t end = 0;
            uint32_t height = 0;
            for (unsigned i = 0; i < n; ++i) {
                struct gb_damage_rect v = a->rects[order[i]];
                int32_t top = hi(end, v.t);
                if (top < v.b)
                    height += (uint32_t)(v.b - top);
                end = hi(end, v.b);
            }
            total += (uint64_t)(xs[x] - xs[x - 1]) * height;
        }
    return total;
}
/* A level holds at most two chronological intervals. Promote the two old
 * intervals when a third arrives, retaining the newest at its own level.
 * Queries crossing a compaction boundary include the whole intersected
 * interval. Never discard changes needed by an old buffer. */
struct block {
    uint64_t end;
    struct gb_damage area;
};
struct gb_damage_level {
    unsigned count;
    struct block block[2];
};
void gb_damage_since(const struct gb_damage_history *h, uint64_t base,
                     const struct gb_damage *change, struct gb_damage *out)
{
    out->count = 0;
    if (!base || !h->epoch || base < h->epoch || base > h->last) {
        out->count = GB_DAMAGE_FULL;
        return;
    }
    gb_damage_join(out, change);
    if (base == h->last)
        return;
    for (unsigned i = 0; i < h->used && out->count != GB_DAMAGE_FULL; ++i) {
        const struct gb_damage_level *level = h->levels + i;
        for (unsigned j = level->count; j--;) {
            if (level->block[j].end <= base)
                return;
            gb_damage_join(out, &level->block[j].area);
        }
    }
}
bool gb_damage_display_base(const struct gb_damage_history *h, uint64_t base)
{
    return base && (base == h->last || base == h->display);
}
static void restart(struct gb_damage_history *h, uint64_t seq)
{
    h->used = 0;
    h->epoch = seq;
}
void gb_damage_advance(struct gb_damage_history *h, uint64_t seq, uint64_t display,
                       const struct gb_damage *change, size_t extra)
{
    h->display = gb_damage_display_base(h, display) ? display : 0;
    h->last = seq;
    if (change->count == GB_DAMAGE_FULL || !h->epoch) {
        restart(h, seq);
        return;
    }
    if (!change->count)
        return;
    struct block carry = {.end = seq, .area = *change};
    for (unsigned i = 0;; ++i) {
        if (i == h->used) {
            if (i == h->capacity) {
                size_t unit = sizeof(*h->levels);
                unsigned add = h->capacity ? h->capacity : 1;
                if (extra / unit < add)
                    add = (unsigned)(extra / unit);
                if (!add) {
                    restart(h, seq);
                    return;
                }
                size_t bytes = (i + add) * unit;
                struct gb_damage_level *m = realloc(h->levels, bytes);
                if (!m) {
                    restart(h, seq);
                    return;
                }
                h->levels = m;
                h->bytes = bytes;
                h->capacity += add;
            }
            h->levels[h->used++].count = 0;
        }
        struct gb_damage_level *l = h->levels + i;
        if (l->count < 2) {
            l->block[l->count++] = carry;
            return;
        }
        struct block older = l->block[1];
        gb_damage_join(&older.area, &l->block[0].area);
        l->count = 1;
        l->block[0] = carry;
        carry = older;
    }
}
void gb_damage_history_free(struct gb_damage_history *h)
{
    free(h->levels);
    *h = (struct gb_damage_history){};
}

#include "patch.h"
static void overlap(const struct gb_damage *a, const struct gb_damage *b, struct gb_damage *out)
{
    if (a->count == GB_DAMAGE_FULL) {
        *out = *b;
        return;
    }
    if (b->count == GB_DAMAGE_FULL) {
        *out = *a;
        return;
    }
    out->count = 0;
    for (uint32_t i = 0; i < a->count; ++i)
        for (uint32_t j = 0; j < b->count; ++j)
            gb_damage_add(out, intersect(a->rects[i], b->rects[j]));
}
static void subtract(const struct gb_damage *owed, const struct gb_damage *written, uint32_t w,
                     uint32_t h, struct gb_damage *out)
{
    if (written->count == GB_DAMAGE_FULL) {
        out->count = 0;
        return;
    }
    *out = *owed;
    if (!written->count)
        return;
    if (out->count == GB_DAMAGE_FULL) {
        out->count = 1;
        out->rects[0] = (struct gb_damage_rect){0, 0, (int32_t)w, (int32_t)h};
    }
    for (uint32_t j = 0; j < written->count; ++j) {
        struct gb_damage remainder = {};
        for (uint32_t i = 0; i < out->count; ++i) {
            struct gb_damage_rect a = out->rects[i], v = intersect(a, written->rects[j]);
            if (empty(v)) {
                gb_damage_add(&remainder, a);
                continue;
            }
            gb_damage_add(&remainder, (struct gb_damage_rect){a.l, a.t, a.r, v.t});
            gb_damage_add(&remainder, (struct gb_damage_rect){a.l, v.b, a.r, a.b});
            gb_damage_add(&remainder, (struct gb_damage_rect){a.l, v.t, v.l, v.b});
            gb_damage_add(&remainder, (struct gb_damage_rect){v.r, v.t, a.r, v.b});
        }
        *out = remainder;
    }
}
void gb_damage_tiles(struct gb_damage *a, uint32_t w, uint32_t h)
{
    if (a->count == GB_DAMAGE_FULL)
        return;
    struct gb_damage tiles = {};
    for (uint32_t i = 0; i < a->count; ++i) {
        struct gb_damage_rect v = a->rects[i];
        uint32_t r = ((uint32_t)v.r + 15) & ~15u, b = ((uint32_t)v.b + 15) & ~15u;
        gb_damage_add(&tiles,
                      (struct gb_damage_rect){v.l & ~15, v.t & ~15, (int32_t)(r > w ? w : r),
                                              (int32_t)(b > h ? h : b)});
    }
    *a = tiles;
}
static void native_edges(struct gb_damage *area, uint32_t w, uint32_t h)
{
    /* SkRegion reserves INT32_MAX for an internal run sentinel. Drawing
     * the complete surface bypasses the optional clip at that exact edge. */
    if ((w == INT32_MAX || h == INT32_MAX) && area->count != GB_DAMAGE_FULL)
        for (uint32_t i = 0; i < area->count; ++i)
            if (area->rects[i].r == INT32_MAX || area->rects[i].b == INT32_MAX) {
                area->count = GB_DAMAGE_FULL;
                return;
            }
}
void gb_damage_working(struct gb_render_patch *p, uint32_t w, uint32_t h,
                       const struct gb_working_stamp *old, struct gb_damage *draw,
                       struct gb_working_stamp *next)
{
    native_edges(&p->repair, w, h);
    if (p->mode == GB_REDRAW_PRESENT_FULL || p->mode == GB_REDRAW_PRESENT_LAYER)
        p->repair.count = GB_DAMAGE_FULL;
    struct gb_damage owed = {.count = GB_DAMAGE_FULL};
    if (p->mode >= GB_REDRAW_LAYER && old && old->scene == p->scene) {
        gb_damage_since(p->history, old->sequence, &p->change, &owed);
        gb_damage_join(&owed, &old->missing);
    }
    if (p->mode == GB_REDRAW_PRESENT_FULL)
        draw->count = owed.count ? GB_DAMAGE_FULL : 0;
    else if (p->mode < GB_REDRAW_LAYER)
        *draw = p->repair;
    else if (gb_scene_layer_mode(p->mode))
        *draw = owed;
    else
        overlap(&owed, &p->repair, draw);
    if (p->extend_draw && draw->count && draw->count != GB_DAMAGE_FULL)
        p->extend_draw(p->visual, draw);
    native_edges(draw, w, h);
    next->scene = p->scene;
    next->sequence = p->sequence;
    subtract(&owed, draw, w, h, &next->missing);
    p->painted_pixels = gb_damage_pixels(draw, w, h);
    p->copied_pixels = gb_damage_pixels(&p->repair, w, h);
}
void gb_damage_direct_output(struct gb_render_patch *p, uint32_t w, uint32_t h,
                             struct gb_damage *draw)
{
    native_edges(&p->repair, w, h);
    *draw = p->repair;
    if (p->mode == GB_REDRAW_PRESENT_FULL)
        draw->count = GB_DAMAGE_FULL;
    if (p->extend_draw && draw->count && draw->count != GB_DAMAGE_FULL)
        p->extend_draw(p->visual, draw);
    native_edges(draw, w, h);
    p->painted_pixels = gb_damage_pixels(draw, w, h);
    p->copied_pixels = 0;
}
