#include "flow.h"
#include <errno.h>
#include <float.h>
#include <math.h>
#include <stdalign.h>
#include <stdckdint.h>
#include <string.h>

struct line {
    size_t end;
    double cross, baseline;
};
struct cross_bounds {
    double minimum, maximum;
};
static_assert(sizeof(struct cross_bounds) <= sizeof(struct gb_flex_scratch));
enum phase : uint8_t {
    FLOW_LINE,
    FLOW_MEASURE,
    FLOW_WAIT_NATURAL,
    FLOW_PLACE_LINE,
    FLOW_PLACE,
    FLOW_WAIT_STRETCH,
    FLOW_COMMIT,
    FLOW_DONE,
    FLOW_FAILED
};
struct gb_flow_cursor {
    const struct gb_flow_item *items;
    struct gb_flow_options options;
    struct gb_flow_box *output, *boxes;
    struct gb_flow_result *result, answer;
    struct gb_flex_scratch *flex_scratch;
    struct gb_flex_item *flex;
    double *sizes;
    size_t *indices;
    struct line *lines;
    size_t bytes, count, visible, line_count, start, end, current, line_index, serial;
    long double total_cross, largest_main, offset, extra, cross, ascent, descent, stretch;
    struct gb_flow_query pending;
    enum phase phase;
    int error;
};
static_assert(sizeof(struct gb_flow_cursor) % alignof(struct gb_flex_scratch) == 0);
static_assert(alignof(struct gb_flow_cursor) <= alignof(max_align_t));
static_assert(alignof(struct gb_flex_scratch) <= alignof(max_align_t));
static_assert(sizeof(struct gb_flex_scratch) % alignof(struct gb_flex_item) == 0);
static_assert(sizeof(struct gb_flex_item) % alignof(double) == 0);
static_assert(sizeof(double) % alignof(struct gb_flow_box) == 0);
static_assert(sizeof(struct gb_flow_box) % alignof(size_t) == 0);
static_assert(sizeof(size_t) % alignof(struct line) == 0);
int gb_flow_scratch_size(size_t count, size_t *bytes)
{
    if (!bytes)
        return -EINVAL;
    size_t n;
    if (ckd_mul(&n, count,
                sizeof(struct gb_flex_scratch) + sizeof(struct gb_flex_item) + sizeof(double) +
                    sizeof(struct gb_flow_box) + sizeof(size_t) + sizeof(struct line)) ||
        ckd_add(&n, n, sizeof(struct gb_flow_cursor)))
        return -EOVERFLOW;
    *bytes = n;
    return 0;
}
static bool extent(double value)
{
    return !isnan(value) && value >= 0;
}
static bool finite_nonnegative(double value)
{
    return isfinite(value) && value >= 0;
}
static double bounded(double value, double minimum, double maximum)
{
    return fmax(minimum, fmin(value, maximum));
}
static long double wide(double value)
{
    return (long double)value;
}
static bool disjoint(const void *a, size_t an, const void *b, size_t bn)
{
    if (!an || !bn)
        return true;
    uintptr_t ap = (uintptr_t)a, bp = (uintptr_t)b;
    return ap <= bp ? an <= bp - ap : bn <= ap - bp;
}
static int narrow(long double value, double *out)
{
    if (!isfinite(value) || fabsl(value) > (long double)DBL_MAX)
        return -EOVERFLOW;
    *out = (double)value;
    return 0;
}
static long double margins(const struct gb_flow_item *item)
{
    return wide(item->main_before) + wide(item->main_after);
}
static bool less(const struct gb_flow_item *items, size_t a, size_t b)
{
    return items[a].priority < items[b].priority ||
           (items[a].priority == items[b].priority && a > b);
}
static void sift(const struct gb_flow_item *items, size_t *heap, size_t count, size_t root)
{
    while (root < count / 2) {
        size_t child = root * 2 + 1;
        if (child + 1 < count && less(items, heap[child + 1], heap[child]))
            ++child;
        if (!less(items, heap[child], heap[root]))
            break;
        size_t swap = heap[root];
        heap[root] = heap[child];
        heap[child] = swap;
        root = child;
    }
}
static size_t select_visible(const struct gb_flow_item *items, size_t count,
                             const struct gb_flow_options *o, struct gb_flow_box *boxes,
                             size_t *indices)
{
    size_t visible = count, eligible = 0;
    long double minimum = count ? (long double)(count - 1) * wide(o->gap) : 0;
    for (size_t i = 0; i < count; ++i) {
        boxes[i] = (struct gb_flow_box){};
        long double outer = (long double)items[i].main.minimum + margins(&items[i]);
        minimum += outer;
        if (!o->elide || !items[i].elidable)
            continue;
        if (o->wrap) {
            if (outer > wide(o->main)) {
                boxes[i].flags = GB_FLOW_HIDDEN;
                --visible;
            }
        } else {
            indices[eligible++] = i;
        }
    }
    if (o->elide && !o->wrap && minimum > wide(o->main)) {
        for (size_t i = eligible / 2; i; --i)
            sift(items, indices, eligible, i - 1);
        while (eligible && minimum > wide(o->main)) {
            size_t id = indices[0];
            indices[0] = indices[--eligible];
            if (eligible)
                sift(items, indices, eligible, 0);
            boxes[id].flags = GB_FLOW_HIDDEN;
            minimum -= (long double)items[id].main.minimum + margins(&items[id]);
            if (visible > 1)
                minimum -= wide(o->gap);
            --visible;
        }
    }
    size_t n = 0;
    for (size_t i = 0; i < count; ++i)
        if (!(boxes[i].flags & GB_FLOW_HIDDEN))
            indices[n++] = i;
    return n;
}
static void packing(enum gb_flow_pack policy, long double free, size_t count, long double *offset,
                    long double *extra)
{
    *offset = *extra = 0;
    switch (policy) {
    case GB_FLOW_PACK_END:
        *offset = free;
        break;
    case GB_FLOW_PACK_CENTER:
        *offset = free / 2;
        break;
    case GB_FLOW_PACK_BETWEEN:
        if (free > 0 && count > 1)
            *extra = free / (long double)(count - 1);
        break;
    case GB_FLOW_PACK_AROUND:
        if (free > 0 && count) {
            *extra = free / (long double)count;
            *offset = *extra / 2;
        }
        break;
    case GB_FLOW_PACK_EVENLY:
        if (free > 0 && count)
            *offset = *extra = free / ((long double)count + 1);
        break;
    default:
        break;
    }
}
int gb_flow_begin(const struct gb_flow_item *items, size_t count, const struct gb_flow_options *o,
                  void *scratch, size_t capacity, struct gb_flow_box *output,
                  struct gb_flow_result *result, struct gb_flow_cursor **cursor)
{
    if (!o || !result || !cursor || !scratch || (count && (!items || !output)) ||
        !extent(o->main) || !extent(o->cross) || !finite_nonnegative(o->gap) ||
        !finite_nonnegative(o->line_gap) || o->justify > GB_FLOW_PACK_EVENLY ||
        o->align_content > GB_FLOW_PACK_STRETCH)
        return -EINVAL;
    size_t bytes, input_bytes, output_bytes;
    int r = gb_flow_scratch_size(count, &bytes);
    if (r || ckd_mul(&input_bytes, count, sizeof(*items)) ||
        ckd_mul(&output_bytes, count, sizeof(*output)))
        return -EOVERFLOW;
    if (capacity < bytes || (uintptr_t)scratch % alignof(max_align_t))
        return -EINVAL;
    const void *regions[] = {items, o, scratch, output, result, cursor};
    const size_t lengths[] = {input_bytes,  sizeof(*o),      bytes,
                              output_bytes, sizeof(*result), sizeof(*cursor)};
    for (size_t i = 0; i < 6; ++i)
        for (size_t j = 0; j < i; ++j)
            if (!disjoint(regions[i], lengths[i], regions[j], lengths[j]))
                return -EINVAL;
    for (size_t i = 0; i < count; ++i) {
        const struct gb_flow_item *p = &items[i];
        if (!finite_nonnegative(p->main.minimum) || !finite_nonnegative(p->main.preferred) ||
            !extent(p->main.maximum) || p->main.maximum < p->main.minimum ||
            !finite_nonnegative(p->main.grow) || !finite_nonnegative(p->main.shrink) ||
            !isfinite(p->main_before) || !isfinite(p->main_after) || !isfinite(p->cross_before) ||
            !isfinite(p->cross_after) || p->align > GB_FLOW_BASELINE)
            return -EINVAL;
    }
    struct gb_flow_cursor *s = scratch;
    *s = (struct gb_flow_cursor){.items = items,
                                 .options = *o,
                                 .output = output,
                                 .result = result,
                                 .bytes = bytes,
                                 .count = count,
                                 .answer = {.main = isfinite(o->main) ? o->main : 0,
                                            .cross = isfinite(o->cross) ? o->cross : 0}};
    s->flex_scratch = (void *)(s + 1);
    s->flex = (void *)(s->flex_scratch + count);
    s->sizes = (void *)(s->flex + count);
    s->boxes = (void *)(s->sizes + count);
    s->indices = (void *)(s->boxes + count);
    s->lines = (void *)(s->indices + count);
    s->visible = select_visible(items, count, o, s->boxes, s->indices);
    *cursor = s;
    return 0;
}

static int failed(struct gb_flow_cursor *s, int error)
{
    s->phase = FLOW_FAILED;
    s->error = error;
    return error;
}
static int request(struct gb_flow_cursor *s, size_t item, double cross, enum phase phase)
{
    if (s->serial == SIZE_MAX)
        return failed(s, -EOVERFLOW);
    s->pending = (struct gb_flow_query){s, item, ++s->serial, s->boxes[item].main_size, cross};
    s->phase = phase;
    return 0;
}
static int start_line(struct gb_flow_cursor *s)
{
    const struct gb_flow_options *o = &s->options;
    s->end = s->start;
    long double preferred = 0, fixed = 0;
    while (s->end < s->visible) {
        const struct gb_flow_item *p = &s->items[s->indices[s->end]];
        long double margin = margins(p), gap = s->end == s->start ? 0 : wide(o->gap);
        long double next = preferred +
                           wide(bounded(p->main.preferred, p->main.minimum, p->main.maximum)) +
                           margin + gap;
        if (o->wrap && s->end > s->start && next > wide(o->main))
            break;
        preferred = next;
        fixed += margin + gap;
        s->flex[s->end] = p->main;
        ++s->end;
    }
    size_t n = s->end - s->start;
    struct gb_flex_result allocated = {};
    if (isfinite(o->main)) {
        double available;
        int r = narrow(fmaxl(0, (long double)o->main - fixed), &available);
        if (!r)
            r = gb_flex_allocate(s->flex + s->start, n, available, s->flex_scratch + s->start,
                                 s->sizes + s->start, &allocated);
        if (r)
            return r;
    } else {
        for (size_t j = 0; j < n; ++j) {
            size_t at = s->start + j;
            s->sizes[at] = bounded(s->flex[at].preferred, s->flex[at].minimum, s->flex[at].maximum);
            allocated.occupied += wide(s->sizes[at]);
        }
    }
    long double occupied = allocated.occupied + fixed;
    s->largest_main = fmaxl(s->largest_main, occupied);
    packing(o->justify, isfinite(o->main) ? (long double)o->main - occupied : 0, n, &s->offset,
            &s->extra);
    s->cross = s->ascent = s->descent = 0;
    s->current = s->start;
    s->phase = FLOW_MEASURE;
    return 0;
}
static int finish_measurement(struct gb_flow_cursor *s)
{
    const struct gb_flow_options *o = &s->options;
    if (s->line_count)
        s->total_cross += (long double)(s->line_count - 1) * wide(o->line_gap);
    int r = 0;
    if (!isfinite(o->main))
        r = narrow(s->largest_main, &s->answer.main);
    if (!r && !isfinite(o->cross))
        r = narrow(s->total_cross, &s->answer.cross);
    if (!r)
        r = narrow(s->total_cross, &s->answer.natural_cross);
    if (r)
        return r;
    long double free = (long double)s->answer.cross - s->total_cross;
    packing(o->align_content, free, s->line_count, &s->offset, &s->extra);
    s->stretch = o->align_content == GB_FLOW_PACK_STRETCH && free > 0 && s->line_count
                     ? free / (long double)s->line_count
                     : 0;
    s->current = s->line_index = 0;
    s->phase = FLOW_PLACE_LINE;
    return 0;
}
static int commit_box(struct gb_flow_cursor *s)
{
    size_t id = s->indices[s->current];
    const struct gb_flow_item *p = &s->items[id];
    struct gb_flow_box *box = &s->boxes[id];
    long double position = s->offset + wide(p->cross_before);
    long double space = s->cross - wide(p->cross_before) - wide(p->cross_after);
    if (p->align == GB_FLOW_END)
        position += space - wide(box->cross_size);
    else if (p->align == GB_FLOW_CENTER)
        position += (space - wide(box->cross_size)) / 2;
    else if (p->align == GB_FLOW_BASELINE)
        position = s->offset + wide(s->lines[s->line_index].baseline) - wide(box->cross);
    int r = narrow(position, &box->cross);
    double end_main, end_cross;
    if (!r)
        r = narrow(wide(box->main) + wide(box->main_size), &end_main);
    if (!r)
        r = narrow(wide(box->cross) + wide(box->cross_size), &end_cross);
    if (r)
        return r;
    if (!s->current) {
        s->answer.min_main = box->main;
        s->answer.min_cross = box->cross;
        s->answer.max_main = end_main;
        s->answer.max_cross = end_cross;
    } else {
        s->answer.min_main = fmin(s->answer.min_main, box->main);
        s->answer.min_cross = fmin(s->answer.min_cross, box->cross);
        s->answer.max_main = fmax(s->answer.max_main, end_main);
        s->answer.max_cross = fmax(s->answer.max_cross, end_cross);
    }
    ++s->current;
    s->phase = FLOW_PLACE;
    return 0;
}
int gb_flow_next(struct gb_flow_cursor *s, struct gb_flow_query *query)
{
    if (!s || !query || !disjoint(s, s->bytes, query, sizeof(*query)) ||
        !disjoint(s->output, s->count * sizeof(*s->output), query, sizeof(*query)) ||
        !disjoint(s->result, sizeof(*s->result), query, sizeof(*query)) ||
        !disjoint(s->items, s->count * sizeof(*s->items), query, sizeof(*query)))
        return -EINVAL;
    for (;;) {
        int r = 0;
        switch (s->phase) {
        case FLOW_LINE:
            r = s->start == s->visible ? finish_measurement(s) : start_line(s);
            break;
        case FLOW_MEASURE:
            if (s->current == s->end) {
                long double cross = fmaxl(s->cross, s->ascent + s->descent);
                struct line *line = &s->lines[s->line_count++];
                line->end = s->end;
                r = narrow(cross, &line->cross);
                if (!r)
                    r = narrow(s->ascent, &line->baseline);
                s->total_cross += cross;
                s->start = s->end;
                s->phase = FLOW_LINE;
            } else {
                size_t id = s->indices[s->current];
                const struct gb_flow_item *p = &s->items[id];
                struct gb_flow_box *box = &s->boxes[id];
                box->main_size = s->sizes[s->current];
                s->offset += wide(p->main_before);
                r = narrow(s->offset, &box->main);
                s->offset +=
                    wide(box->main_size) + wide(p->main_after) + wide(s->options.gap) + s->extra;
                if (!r)
                    r = request(s, id, HUGE_VAL, FLOW_WAIT_NATURAL);
            }
            break;
        case FLOW_WAIT_NATURAL:
        case FLOW_WAIT_STRETCH:
            *query = s->pending;
            return 1;
        case FLOW_PLACE_LINE:
            if (s->line_index == s->line_count) {
                s->answer.visible = s->visible;
                s->answer.lines = s->line_count;
                if (s->count)
                    memcpy(s->output, s->boxes, s->count * sizeof(*s->output));
                *s->result = s->answer;
                s->phase = FLOW_DONE;
                return 2;
            }
            s->cross = !s->options.wrap && isfinite(s->options.cross)
                           ? wide(s->options.cross)
                           : (long double)s->lines[s->line_index].cross + s->stretch;
            if (!s->options.wrap)
                s->offset = 0;
            s->phase = FLOW_PLACE;
            break;
        case FLOW_PLACE:
            if (s->current == s->lines[s->line_index].end) {
                s->offset += s->cross + wide(s->options.line_gap) + s->extra;
                ++s->line_index;
                s->phase = FLOW_PLACE_LINE;
            } else {
                size_t id = s->indices[s->current];
                const struct gb_flow_item *p = &s->items[id];
                s->phase = FLOW_COMMIT;
                if (p->align == GB_FLOW_STRETCH) {
                    double value;
                    r = narrow(fmaxl(0, s->cross - wide(p->cross_before) - wide(p->cross_after)),
                               &value);
                    if (!r) {
                        struct cross_bounds bounds;
                        memcpy(&bounds, &s->flex_scratch[s->current], sizeof(bounds));
                        value = bounded(value, bounds.minimum, bounds.maximum);
                        if (value != s->boxes[id].cross_size)
                            r = request(s, id, value, FLOW_WAIT_STRETCH);
                    }
                }
            }
            break;
        case FLOW_COMMIT:
            r = commit_box(s);
            break;
        case FLOW_DONE:
            return 2;
        case FLOW_FAILED:
            return s->error;
        }
        if (r)
            return failed(s, r);
    }
}
int gb_flow_answer(struct gb_flow_cursor *s, const struct gb_flow_query *query,
                   const struct gb_flow_measurement *measurement)
{
    if (!s || !query || !measurement ||
        (s->phase != FLOW_WAIT_NATURAL && s->phase != FLOW_WAIT_STRETCH) || query->owner != s ||
        query->serial != s->pending.serial || query->item != s->pending.item ||
        query->main != s->pending.main || query->cross != s->pending.cross)
        return -EINVAL;
    struct gb_flow_measurement m = *measurement;
    if (!finite_nonnegative(m.cross) || !isfinite(m.baseline) || !finite_nonnegative(m.minimum) ||
        !extent(m.maximum) || m.maximum < m.minimum)
        return failed(s, -ERANGE);
    size_t id = s->pending.item;
    const struct gb_flow_item *p = &s->items[id];
    struct gb_flow_box *box = &s->boxes[id];
    if (s->phase == FLOW_WAIT_STRETCH) {
        struct cross_bounds bounds;
        memcpy(&bounds, &s->flex_scratch[s->current], sizeof(bounds));
        if (m.minimum != bounds.minimum || m.maximum != bounds.maximum)
            return failed(s, -EPROTO);
        box->cross_size = s->pending.cross;
        s->phase = FLOW_COMMIT;
    } else {
        struct cross_bounds bounds = {m.minimum, m.maximum};
        /* A line's allocator has finished; later lines use disjoint subranges.
         * Reuse its dead scratch records for measurement-dependent bounds. */
        memcpy(&s->flex_scratch[s->current], &bounds, sizeof(bounds));
        box->cross_size = bounded(m.cross, m.minimum, m.maximum);
        box->cross = m.baseline;
        s->cross =
            fmaxl(s->cross, wide(box->cross_size) + wide(p->cross_before) + wide(p->cross_after));
        if (p->align == GB_FLOW_BASELINE) {
            s->ascent = fmaxl(s->ascent, wide(m.baseline) + wide(p->cross_before));
            s->descent =
                fmaxl(s->descent, wide(box->cross_size) - wide(m.baseline) + wide(p->cross_after));
        }
        ++s->current;
        s->phase = FLOW_MEASURE;
    }
    return 0;
}
int gb_flow_allocate(const struct gb_flow_item *items, size_t count,
                     const struct gb_flow_options *options, gb_flow_measure measure, void *user,
                     void *scratch, size_t bytes, struct gb_flow_box *boxes,
                     struct gb_flow_result *result)
{
    if (count && !measure)
        return -EINVAL;
    struct gb_flow_cursor *s;
    int r = gb_flow_begin(items, count, options, scratch, bytes, boxes, result, &s);
    if (r)
        return r;
    struct gb_flow_query query;
    while ((r = gb_flow_next(s, &query)) == 1) {
        struct gb_flow_measurement measured;
        r = measure(user, query.item, query.main, query.cross, &measured);
        if (r)
            return failed(s, r < 0 ? r : -EPROTO);
        r = gb_flow_answer(s, &query, &measured);
        if (r)
            return r;
    }
    return r == 2 ? 0 : r;
}
