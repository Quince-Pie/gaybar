#include "panel.h"
#include "material_math.h"

#include <errno.h>
#include <float.h>
#include <limits.h>
#include <linux/dma-buf.h>
#include <math.h>
#include <poll.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static constexpr float K_CONTINUOUS_EXTENT = 1.528665f;
static constexpr double K_CIRC_1 = -1.4457785175867517;
static constexpr double K_CIRC_2 = 2.8915570351735034;

static float clamp01f(float x)
{
    x = x > 1.f ? 1.f : x;
    return x < 0.f ? 0.f : x;
}

static double clampd(double x, double lo, double hi)
{
    x = x >= lo ? x : lo;
    return x > hi ? hi : x;
}

static float half_code_to_f32(uint16_t code);

static float panel_half(float x)
{
    return half_code_to_f32(wm_half(x));
}

typedef struct {
    float x, y, z;
} float3;
static inline float3 panel_shape(float, float, float, float, float, float, float, float, float);
static inline float3 panel_union(float3, float3, float);
#define near_half wm_panel_rounded
#define sat1 clamp01f
#define abs fabsf
#define min fminf
#define max fmaxf
#define sqrt sqrtf
#define float3(...) ((float3){__VA_ARGS__})
#include "shaders/lg_shape.inc"
#undef float3
#undef sqrt
#undef max
#undef min
#undef abs
#undef sat1
#undef near_half

static float3 eval_single_sdf(const struct wm_panel_resolved_elem *e, float oval, float unit,
                              float px, float py)
{
    return panel_shape(px - e->cx, py - e->cy, e->hw, e->hh, e->corner_radius, e->circular_x,
                       e->circular_y, oval, unit);
}

static struct wm_panel_resolved_elem resolve_elem(double ex0, double ey0, double cw, double ch,
                                                  double corner)
{
    bool cont = corner > 0.0;
    double r_clamped = fmax(corner, 0.01);
    double ext = r_clamped * (double)K_CONTINUOUS_EXTENT;
    return (struct wm_panel_resolved_elem){
        .cx = (float)(ex0 + 0.5 * cw),
        .cy = (float)(ey0 + 0.5 * ch),
        .hw = (float)(0.5 * cw),
        .hh = (float)(0.5 * ch),
        .corner_radius = (float)r_clamped,
        .circular_x = cont ? (float)clampd(cw * K_CIRC_1 / ext + K_CIRC_2, 0.0, 1.0) : 1.f,
        .circular_y = cont ? (float)clampd(ch * K_CIRC_1 / ext + K_CIRC_2, 0.0, 1.0) : 1.f,
    };
}

static bool wm_panel_contains(const struct wm_panel_resolved_elem *e, float x, float y)
{
    if (x < e->cx - e->hw || x >= e->cx + e->hw || y < e->cy - e->hh || y >= e->cy + e->hh)
        return false;
    return eval_single_sdf(e, 0.f, 0.f, x, y).x <= 0.f;
}

bool wm_panel_hit(double x, double y, double width, double height, double radius)
{
    if (!(x >= 0 && x < width && y >= 0 && y < height))
        return false;
    double limit = .5 * fmin(width, height);
    struct wm_panel_resolved_elem e =
        resolve_elem(0., 0., width, height, radius < 0 ? limit : fmin(radius, limit));
    return wm_panel_contains(&e, (float)x, (float)y);
}

struct wm_panel_resolved_elem wm_panel_control(double x, double y, double width, double height,
                                               double radius, double scale, uint32_t ordinal)
{
    double limit = .5 * fmin(width, height);
    double corner = (radius < 0 ? limit : fmin(radius, limit)) * scale;
    struct wm_panel_resolved_elem e =
        resolve_elem(x * scale, y * scale, width * scale, height * scale, corner);
    if (corner == 0.)
        e.corner_radius = (float)(.01 * scale);
    e.ordinal = ordinal;
    return e;
}

void wm_panel_sdf_eval(const struct wm_panel_resolved_elem *elems, uint32_t count, float smoothness,
                       float ovalization, float unit, float px, float py, float out_d_gx_gy[3])
{
    if (!elems || !count) {
        out_d_gx_gy[0] = 10000.f;
        out_d_gx_gy[1] = 0.f;
        out_d_gx_gy[2] = 0.f;
        return;
    }
    float3 acc = eval_single_sdf(elems, ovalization, unit, px, py);
    for (uint32_t i = 1; i < count; ++i)
        acc = panel_union(acc, eval_single_sdf(&elems[i], ovalization, unit, px, py), smoothness);
    out_d_gx_gy[0] = acc.x;
    out_d_gx_gy[1] = acc.y;
    out_d_gx_gy[2] = acc.z;
}

struct elem_box_sort {
    double x0, y0, x1, y1;
    uint32_t orig_idx;
};

static int compare_elem_x0(const void *a, const void *b)
{
    const struct elem_box_sort *ea = a, *eb = b;
    return (ea->x0 > eb->x0) - (ea->x0 < eb->x0);
}

static uint32_t uf_find(uint32_t *parent, uint32_t x)
{
    while (parent[x] != x) {
        parent[x] = parent[parent[x]];
        x = parent[x];
    }
    return x;
}

void wm_panel_plan_free(struct wm_panel_plan *plan)
{
    if (!plan)
        return;
    if (plan->elems)
        free_sized(plan->elems, plan->elem_cap_bytes);
    if (plan->clusters)
        free_sized(plan->clusters, plan->cluster_cap_bytes);
    *plan = (struct wm_panel_plan){};
}

size_t wm_panel_plan_peak_bytes(size_t count)
{
    /* At most one component per input. Sort records and all three
     * union-find arrays are still live when clusters are allocated. */
    size_t bytes;
    constexpr size_t per = sizeof(struct wm_panel_resolved_elem) + sizeof(struct elem_box_sort) +
                           3 * sizeof(uint32_t) + sizeof(struct wm_panel_cluster);
    return ckd_mul(&bytes, count, per) ? SIZE_MAX : bytes;
}

int wm_panel_plan_build(struct wm_panel_plan *out, uint32_t target_w, uint32_t target_h,
                        uint32_t kind, double backing_scale, float tint_amount,
                        const struct wm_panel_elem *elems, size_t count, double default_radius,
                        double spacing, size_t budget)
{
    return wm_panel_plan_build_limited(out, target_w, target_h, kind, backing_scale, tint_amount,
                                       elems, count, default_radius, spacing, budget, UINT64_MAX);
}

int wm_panel_plan_build_limited(struct wm_panel_plan *out, uint32_t target_w, uint32_t target_h,
                                uint32_t kind, double backing_scale, float tint_amount,
                                const struct wm_panel_elem *elems, size_t count,
                                double default_radius, double spacing, size_t budget,
                                uint64_t pair_budget)
{
    if (!out)
        return -EINVAL;
    *out = (struct wm_panel_plan){};
    if (!target_w || !target_h || target_w > (uint32_t)INT32_MAX ||
        target_h > (uint32_t)INT32_MAX || kind < 1u || kind > 8u || !isfinite(backing_scale) ||
        backing_scale <= 0.0 || !isfinite(tint_amount) || tint_amount < 0.f || tint_amount > 1.f ||
        !isfinite(spacing) || spacing < 0.0 || !isfinite(default_radius) ||
        (default_radius < 0.0 && default_radius != -1.0))
        return -EINVAL;

    out->target_w = target_w;
    out->target_h = target_h;
    out->kind = kind;
    out->backing_scale = backing_scale;
    if (!count || !elems)
        return 0;
    if (count > UINT32_MAX)
        return -EOVERFLOW;
    /* Both the pixel size and its reciprocal are shader operands. */
    if (backing_scale > (double)FLT_MAX || backing_scale < 1. / (double)FLT_MAX)
        return -ERANGE;

    bool active = kind <= 4u;
    uint8_t style = ((kind - 1u) % 4u) < 2u ? 0u : 1u;
    bool dark = (kind % 2u) == 0u;

    size_t elem_bytes = 0;
    if (ckd_mul(&elem_bytes, count, sizeof(struct wm_panel_resolved_elem)) || elem_bytes > budget)
        return -ENOSPC;

    struct wm_panel_resolved_elem *raw_elems = calloc(count, sizeof(*raw_elems));
    if (!raw_elems)
        return -ENOMEM;

    double md = INFINITY, mx = -INFINITY, best_area = -INFINITY, mdla = -INFINITY;
    uint32_t valid_n = 0;
    for (size_t i = 0; i < count; ++i) {
        const struct wm_panel_elem *e = &elems[i];
        if (!isfinite(e->x) || !isfinite(e->y) || !isfinite(e->w) || !isfinite(e->h) ||
            !isfinite(e->radius) || (e->radius < 0.0 && e->radius != -1.0)) {
            free_sized(raw_elems, elem_bytes);
            return -EINVAL;
        }
        if (e->w <= 0.0 || e->h <= 0.0)
            continue;
        double lim = 0.5 * fmin(e->w, e->h);
        double pol = e->radius >= 0.0 ? e->radius : default_radius;
        double corner = pol < 0.0 ? lim : fmin(pol, lim);
        double r_clamped = corner >= 0.01 ? corner : 0.01;
        double ext = r_clamped * (double)K_CONTINUOUS_EXTENT;
        double far_pad = fmax(ext * 2.0, 8192.0);
        double ex0 = e->x, ex1 = e->x + e->w;
        double ey0 = e->y, ey1 = e->y + e->h;
        if (ex1 <= -far_pad || ex0 >= (double)target_w + far_pad || ey1 <= -far_pad ||
            ey0 >= (double)target_h + far_pad)
            continue;
        if (ex0 < -far_pad && ex0 + ext * 2.0 < -4096.0)
            ex0 = -far_pad;
        if (ex1 > (double)target_w + far_pad && ex1 - ext * 2.0 > (double)target_w + 4096.0)
            ex1 = (double)target_w + far_pad;
        if (ey0 < -far_pad && ey0 + ext * 2.0 < -4096.0)
            ey0 = -far_pad;
        if (ey1 > (double)target_h + far_pad && ey1 - ext * 2.0 > (double)target_h + 4096.0)
            ey1 = (double)target_h + far_pad;
        double cw = ex1 - ex0, ch = ey1 - ey0;

        /* Clip remote straight edges before narrowing. Extremely large
         * rounded corners can still exceed the device field's range. */
        if (cw > (double)FLT_MAX || ch > (double)FLT_MAX ||
            fabs(ex0 + 0.5 * cw) > (double)FLT_MAX || fabs(ey0 + 0.5 * ch) > (double)FLT_MAX ||
            corner > (double)FLT_MAX) {
            free_sized(raw_elems, elem_bytes);
            return -ERANGE;
        }
        raw_elems[valid_n] = resolve_elem(ex0, ey0, cw, ch, corner);
        raw_elems[valid_n].ordinal = (uint32_t)i;
        if (corner == 0.)
            raw_elems[valid_n].corner_radius = (float)(0.01 * backing_scale);
        valid_n++;

        double mn = fmin(e->w, e->h);
        double mxx = fmax(e->w, e->h);
        double area = mn * mxx;
        if (mn < md)
            md = mn;
        if (mxx > mx)
            mx = mxx;
        if (area > best_area) {
            best_area = area;
            mdla = mn;
        }
    }

    if (!valid_n) {
        free_sized(raw_elems, elem_bytes);
        return 0;
    }
    if (!(md <= mx))
        md = mdla = 1.0;
    if (mdla > (double)FLT_MAX || (valid_n > 1u && spacing > (double)FLT_MAX)) {
        free_sized(raw_elems, elem_bytes);
        return -ERANGE;
    }

    wm_glass_resolve(&out->u, style != 0, dark, active, tint_amount, backing_scale, md, mdla,
                     valid_n > 1u ? spacing : 0.0);
    if (!isfinite(out->u.blur_max) || !isfinite(out->u.margin) ||
        !isfinite(out->u.inner_inv_height) || !isfinite(out->u.shadow_reach)) {
        free_sized(raw_elems, elem_bytes);
        return -ERANGE;
    }

    /* Reserve half the maximum 2.5 pt expansion at the upper wire
     * spring amplitude (1.5). The source and cluster boundaries stay fixed
     * through a press, including on clear glass with no exterior shadow. */
    double motion = 1.875 * backing_scale;
    double pad_l =
        (double)out->u.smoothness * 0.5 + fmax(motion, (double)out->u.shadow_reach) + 2.0;
    double pad_r = pad_l;
    double pad_t = pad_l + fmax(0.0, (double)out->u.shadow_offset_y);
    double pad_b = pad_l + fmax(0.0, -(double)out->u.shadow_offset_y);

    size_t sort_bytes = 0, uf_bytes = 0, scratch_need = 0;
    if (ckd_mul(&sort_bytes, (size_t)valid_n, sizeof(struct elem_box_sort)) ||
        ckd_mul(&uf_bytes, (size_t)valid_n, sizeof(uint32_t) * 3u) ||
        ckd_add(&scratch_need, elem_bytes, sort_bytes) ||
        ckd_add(&scratch_need, scratch_need, uf_bytes) || scratch_need > budget) {
        free_sized(raw_elems, elem_bytes);
        return -ENOSPC;
    }

    struct elem_box_sort *boxes = malloc(sort_bytes);
    uint32_t *uf_buf = malloc(uf_bytes);
    if (!boxes || !uf_buf) {
        if (boxes)
            free_sized(boxes, sort_bytes);
        if (uf_buf)
            free_sized(uf_buf, uf_bytes);
        free_sized(raw_elems, elem_bytes);
        return -ENOMEM;
    }
    uint32_t *parent = uf_buf;
    uint32_t *comp_map = uf_buf + valid_n;
    uint32_t *counts = uf_buf + 2u * (size_t)valid_n;

    for (uint32_t i = 0; i < valid_n; ++i) {
        const struct wm_panel_resolved_elem *re = &raw_elems[i];
        boxes[i] = (struct elem_box_sort){
            .x0 = (double)re->cx - (double)re->hw - pad_l,
            .y0 = (double)re->cy - (double)re->hh - pad_t,
            .x1 = (double)re->cx + (double)re->hw + pad_r,
            .y1 = (double)re->cy + (double)re->hh + pad_b,
            .orig_idx = i,
        };
        parent[i] = i;
        comp_map[i] = UINT32_MAX;
        counts[i] = 0;
    }

    qsort(boxes, valid_n, sizeof(*boxes), compare_elem_x0);
    for (uint32_t i = 0; i < valid_n; ++i) {
        for (uint32_t j = i + 1u; j < valid_n; ++j) {
            if (boxes[j].x0 > boxes[i].x1)
                break;
            if (!pair_budget) {
                free_sized(boxes, sort_bytes);
                free_sized(uf_buf, uf_bytes);
                free_sized(raw_elems, elem_bytes);
                return -E2BIG;
            }
            --pair_budget;
            if (boxes[j].y0 <= boxes[i].y1 && boxes[j].y1 >= boxes[i].y0) {
                uint32_t ri = uf_find(parent, boxes[i].orig_idx);
                uint32_t rj = uf_find(parent, boxes[j].orig_idx);
                if (ri != rj)
                    parent[rj] = ri;
            }
        }
    }

    /* Freeze roots in source order before assigning component ranges.
     * Only the distinct components need an output record. */
    uint32_t comp_n = 0;
    for (uint32_t i = 0; i < valid_n; ++i) {
        uint32_t root = uf_find(parent, i);
        parent[i] = root;
        if (comp_map[root] == UINT32_MAX)
            comp_map[root] = comp_n++;
        ++counts[comp_map[root]];
    }
    size_t cluster_bytes;
    if (ckd_mul(&cluster_bytes, (size_t)comp_n, sizeof(struct wm_panel_cluster)) ||
        cluster_bytes > budget - scratch_need) {
        free_sized(boxes, sort_bytes);
        free_sized(uf_buf, uf_bytes);
        free_sized(raw_elems, elem_bytes);
        return -ENOSPC;
    }
    struct wm_panel_cluster *clusters = calloc(comp_n, sizeof(*clusters));
    if (!clusters) {
        free_sized(boxes, sort_bytes);
        free_sized(uf_buf, uf_bytes);
        free_sized(raw_elems, elem_bytes);
        return -ENOMEM;
    }
    for (uint32_t i = 0; i < comp_n; ++i) {
        clusters[i].x0 = (int32_t)target_w;
        clusters[i].y0 = (int32_t)target_h;
    }

    for (uint32_t i = 0; i < valid_n; ++i) {
        uint32_t orig = boxes[i].orig_idx;
        uint32_t cid = comp_map[parent[orig]];
        int32_t bx0 = boxes[i].x0 <= 0.0                ? 0
                      : boxes[i].x0 >= (double)target_w ? (int32_t)target_w
                                                        : (int32_t)floor(boxes[i].x0);
        int32_t by0 = boxes[i].y0 <= 0.0                ? 0
                      : boxes[i].y0 >= (double)target_h ? (int32_t)target_h
                                                        : (int32_t)floor(boxes[i].y0);
        int32_t bx1 = boxes[i].x1 <= 0.0                ? 0
                      : boxes[i].x1 >= (double)target_w ? (int32_t)target_w
                                                        : (int32_t)ceil(boxes[i].x1);
        int32_t by1 = boxes[i].y1 <= 0.0                ? 0
                      : boxes[i].y1 >= (double)target_h ? (int32_t)target_h
                                                        : (int32_t)ceil(boxes[i].y1);
        if (bx0 < clusters[cid].x0)
            clusters[cid].x0 = bx0;
        if (by0 < clusters[cid].y0)
            clusters[cid].y0 = by0;
        if (bx1 > clusters[cid].x1)
            clusters[cid].x1 = bx1;
        if (by1 > clusters[cid].y1)
            clusters[cid].y1 = by1;
    }

    /* Compact visible clusters and pack their elements in original declaration order. */
    uint32_t vis_clusters = 0;
    uint32_t elem_cursor = 0;
    int32_t ux0 = (int32_t)target_w, uy0 = (int32_t)target_h, ux1 = 0, uy1 = 0;
    for (uint32_t c = 0; c < comp_n; ++c) {
        if (clusters[c].x0 >= clusters[c].x1 || clusters[c].y0 >= clusters[c].y1) {
            counts[c] = UINT32_MAX;
            continue;
        }
        uint32_t dst_c = vis_clusters++;
        clusters[dst_c] = clusters[c];
        clusters[dst_c].first = elem_cursor;
        clusters[dst_c].count = 0;
        if (clusters[dst_c].x0 < ux0)
            ux0 = clusters[dst_c].x0;
        if (clusters[dst_c].y0 < uy0)
            uy0 = clusters[dst_c].y0;
        if (clusters[dst_c].x1 > ux1)
            ux1 = clusters[dst_c].x1;
        if (clusters[dst_c].y1 > uy1)
            uy1 = clusters[dst_c].y1;
        elem_cursor += counts[c];
        counts[c] = dst_c;
    }

    free_sized(boxes, sort_bytes);
    if (!vis_clusters) {
        free_sized(clusters, cluster_bytes);
        free_sized(uf_buf, uf_bytes);
        free_sized(raw_elems, elem_bytes);
        return 0;
    }

    /* Parent links are dead. Reuse them as destinations, including holes
     * for off-screen components. Each swap fixes exactly one destination.
     * Numbering the slots before moving records preserves smooth-union order. */
    for (uint32_t i = 0; i < valid_n; ++i) {
        uint32_t dst = counts[comp_map[parent[i]]];
        parent[i] = dst == UINT32_MAX ? UINT32_MAX : clusters[dst].first + clusters[dst].count++;
    }
    for (uint32_t i = 0; i < valid_n; ++i) {
        while (parent[i] != UINT32_MAX && parent[i] != i) {
            uint32_t dst = parent[i];
            struct wm_panel_resolved_elem tmp = raw_elems[dst];
            raw_elems[dst] = raw_elems[i];
            raw_elems[i] = tmp;
            parent[i] = parent[dst];
            parent[dst] = dst;
        }
    }
    free_sized(uf_buf, uf_bytes);
    out->elems = raw_elems;
    out->elem_cap_bytes = elem_bytes;
    out->elem_count = elem_cursor;
    out->clusters = clusters;
    out->cluster_cap_bytes = cluster_bytes;
    out->cluster_count = vis_clusters;
    out->union_box[0] = ux0;
    out->union_box[1] = uy0;
    out->union_box[2] = ux1;
    out->union_box[3] = uy1;
    return 0;
}

/* One texel field serves both optical and highlight samples. Reserve
 * derivative partners at both ends and an additional strip above the
 * cluster for the offset shadow sample. */
size_t wm_panel_field_bytes(const struct wm_panel_plan *plan, uint32_t index)
{
    if (!plan || index >= plan->cluster_count)
        return SIZE_MAX;
    const struct wm_panel_cluster *c = &plan->clusters[index];
    double pad = ceil(fabs((double)plan->u.shadow_offset_y));
    if (!(pad <= INT32_MAX - 4) || c->x1 > INT32_MAX - 4 || c->y1 > INT32_MAX - 4 - (int32_t)pad)
        return SIZE_MAX;
    size_t w = (size_t)(c->x1 - c->x0) + 4u;
    size_t h = (size_t)(c->y1 - c->y0) + 4u + (size_t)pad;
    size_t bytes;
    return ckd_mul(&bytes, w, h) || ckd_mul(&bytes, bytes, 8u) ? SIZE_MAX : bytes;
}

struct field_job {
    const struct wm_panel_resolved_elem *elems;
    uint32_t count;
    float oval, sm, unit;
    int32_t ox, oy;
    uint32_t w, h;
    uint16_t *buf;
};

/* Bound every distance in a tile before evaluating any pixels. With
 * k=1.528665*r the continuous corner subtracts k/(1-t²*P(t)*sat(len)).
 * The degree-six Bernstein coefficients of t²*P(t) are between 0 and
 * 0.126, so that subtraction lies in [k,1.145*k]. Circular corners
 * subtract r. Bound the positive-part norm below by its longest axis
 * and above by the norm at the farthest corner. The guards include
 * float error and the circular approximation constants. */
static void tile_bounds(const struct wm_panel_resolved_elem *e, float x, float y, float dx,
                        float dy, float *lo, float *hi)
{
    float ax = fabsf(x - e->cx), ay = fabsf(y - e->cy);
    float near = fmaxf(fmaxf(0, ax - dx) - e->hw, fmaxf(0, ay - dy) - e->hh);
    float r = e->corner_radius, k = r * K_CONTINUOUS_EXTENT;
    float fx = fmaxf(0, ax + dx - e->hw + k), fy = fmaxf(0, ay + dy - e->hh + k);
    float guard = 0.01f + 0.0001f * (fabsf(x) + fabsf(y)) + 0.004f * (ax + ay + e->hw + e->hh);
    *lo = fminf(0, near + r) + fmaxf(0, near + k) - 1.15f * k - guard;
    *hi = sqrtf(fx * fx + fy * fy) - r + guard;
}

/* Smooth union is ordered. Given a blend width of at most s, the
 * accumulated distance lies between min(d_i)-s and min(d_i). A distant
 * suffix item cannot change the result. Drop an entire prefix only
 * when the next item provably replaces it throughout the tile. */
static uint32_t tile_candidates(const struct field_job *job, float x, float y, float dx, float dy,
                                struct wm_panel_resolved_elem scratch[WM_PANEL_MAX_INLINE_ELEMS],
                                const struct wm_panel_resolved_elem **out)
{
    float lower = INFINITY, upper = INFINITY;
    float s = fmaxf(job->sm, 0.0001f);
    uint32_t first = 0, n = 0, last = 0;
    for (uint32_t i = 0; i < job->count; ++i) {
        float lo, hi;
        tile_bounds(&job->elems[i], x, y, dx, dy, &lo, &hi);
        if (lo > upper + s)
            continue;
        if (hi + s < lower) {
            first = i;
            n = 0;
        }
        if (n < WM_PANEL_MAX_INLINE_ELEMS)
            scratch[n] = job->elems[i];
        ++n;
        last = i;
        lower = fminf(lower, lo - s);
        upper = fminf(upper, hi);
    }
    if (n > WM_PANEL_MAX_INLINE_ELEMS) {
        *out = job->elems + first;
        return last - first + 1u;
    }
    *out = scratch;
    return n;
}

enum { FIELD_TILE_WIDTH = 32, FIELD_TILE_HEIGHT = 8 };

static void field_tiles(void *data, size_t first, size_t end)
{
    const struct field_job *job = data;
    uint32_t columns = (job->w + FIELD_TILE_WIDTH - 1u) / FIELD_TILE_WIDTH;
    for (size_t index = first; index < end; ++index) {
        uint32_t x0 = (uint32_t)(index % columns) * FIELD_TILE_WIDTH,
                 y0 = (uint32_t)(index / columns) * FIELD_TILE_HEIGHT;
        uint32_t x1 = x0 + FIELD_TILE_WIDTH < job->w ? x0 + FIELD_TILE_WIDTH : job->w;
        uint32_t y1 = y0 + FIELD_TILE_HEIGHT < job->h ? y0 + FIELD_TILE_HEIGHT : job->h;
        struct wm_panel_resolved_elem scratch[WM_PANEL_MAX_INLINE_ELEMS];
        const struct wm_panel_resolved_elem *elems;
        float dx = (float)(x1 - x0) * 0.5f, dy = (float)(y1 - y0) * 0.5f;
        uint32_t count =
            tile_candidates(job, (float)(job->ox + (int32_t)x0) + dx,
                            (float)(job->oy + (int32_t)y0) + dy, dx, dy, scratch, &elems);
        for (uint32_t y = y0; y < y1; ++y) {
            float py = (float)(job->oy + (int32_t)y) + 0.5f;
            uint16_t *row = job->buf + ((size_t)y * job->w + x0) * 4u;
            for (uint32_t x = x0; x < x1; ++x) {
                float px = (float)(job->ox + (int32_t)x) + 0.5f;
                float sdf[3];
                wm_panel_sdf_eval(elems, count, job->sm, job->oval, job->unit, px, py, sdf);
                row[0] = wm_half(sdf[0] / job->unit);
                row[1] = wm_half(sdf[1]);
                row[2] = wm_half(sdf[2]);
                row[3] = 0x3c00u;
                row += 4;
            }
        }
    }
}

int wm_panel_cluster_raster_sdf(const struct wm_panel_plan *plan, uint32_t cluster_index,
                                size_t budget, wm_panel_dispatch *dispatch, int32_t origin_out[2],
                                uint32_t size_out[2], uint16_t **out_rgba16f, size_t *out_bytes)
{
    if (!plan || cluster_index >= plan->cluster_count || !origin_out || !size_out || !out_rgba16f ||
        !out_bytes)
        return -EINVAL;
    size_t bytes = wm_panel_field_bytes(plan, cluster_index);
    if (bytes == SIZE_MAX)
        return -EOVERFLOW;
    if (bytes > budget)
        return -ENOSPC;
    const struct wm_panel_cluster *c = &plan->clusters[cluster_index];
    int32_t ox = c->x0 - 2;
    int32_t oy = c->y0 - 2 - (int32_t)ceilf(fabsf(plan->u.shadow_offset_y));
    uint32_t w = (uint32_t)(c->x1 - ox + 2);
    uint32_t h = (uint32_t)(c->y1 - oy + 2);
    uint16_t *buf = malloc(bytes);
    if (!buf)
        return -ENOMEM;

    struct field_job job = {plan->elems + c->first,
                            c->count,
                            plan->u.ovalization,
                            plan->u.smoothness,
                            (float)plan->backing_scale,
                            ox,
                            oy,
                            w,
                            h,
                            buf};
    size_t tiles = (size_t)((w + FIELD_TILE_WIDTH - 1u) / FIELD_TILE_WIDTH) *
                   ((h + FIELD_TILE_HEIGHT - 1u) / FIELD_TILE_HEIGHT);
    if (dispatch)
        dispatch(field_tiles, &job, tiles, (size_t)w * h);
    else
        field_tiles(&job, 0, tiles);
    origin_out[0] = ox;
    origin_out[1] = oy;
    size_out[0] = w;
    size_out[1] = h;
    *out_rgba16f = buf;
    *out_bytes = bytes;
    return 0;
}

/* ---- Exact QuartzCore Capture + AGX2 Diamond-13 Mip-Pyramid Atlas -------- */

static float half_code_to_f32(uint16_t code)
{
    uint32_t exp = (code >> 10) & 0x1fu;
    uint32_t mant = code & 0x3ffu;
    uint32_t sign = (uint32_t)(code & 0x8000u) << 16;
    uint32_t bits;
    if (exp == 0u) {
        if (mant == 0u) {
            bits = sign;
        } else {
            exp = 1u;
            while ((mant & 0x400u) == 0u) {
                mant <<= 1;
                exp--;
            }
            mant &= 0x3ffu;
            bits = sign | ((exp + 112u) << 23) | (mant << 13);
        }
    } else if (exp == 31u) {
        bits = sign | 0x7f800000u | (mant << 13);
    } else {
        bits = sign | ((exp + 112u) << 23) | (mant << 13);
    }
    float out;
    memcpy(&out, &bits, 4);
    return out;
}

/* Process RGBA together on the supported Clang and GCC targets. Box
 * samples have half precision but stay expanded in the five live rows.
 * This keeps every specified rounding point without packing/unpacking
 * the same samples for each of the thirteen consumers. */
typedef float rgba_f __attribute__((vector_size(16)));
typedef uint32_t rgba_u __attribute__((vector_size(16)));
typedef uint8_t rgba_b __attribute__((vector_size(4)));

static rgba_u float_bits4(rgba_f v)
{
    rgba_u u;
    memcpy(&u, &v, sizeof(u));
    return u;
}

static rgba_f bits_float4(rgba_u v)
{
    rgba_f f;
    memcpy(&f, &v, sizeof(f));
    return f;
}

static rgba_f load_bytes4(const uint8_t *src)
{
    rgba_b bytes;
    memcpy(&bytes, src, sizeof(bytes));
    return __builtin_convertvector(bytes, rgba_f);
}

/* Here each input is zero or a normal positive binary16 value before
 * rounding. A nonzero RGBA8 bilinear box is at least 1/4080. */
static rgba_f round_box(rgba_f v)
{
    rgba_u b = float_bits4(v);
    return bits_float4((b + 0xfffu + ((b >> 13) & 1u)) & ~0x1fffu);
}

/* A quarter box from an eighth-resolution capture, and the center
 * product in any level, can be smaller than the first normal half. */
static rgba_f round_small(rgba_f v)
{
    rgba_f lift = bits_float4((rgba_u)(v < 0x1p-14f) & 0x38800000u);
    return round_box(v + lift) - lift;
}

static rgba_f sum_box(rgba_f a, rgba_f b, rgba_f c, rgba_f d)
{
    return round_box(round_box(round_box(a + b) + c) + d);
}

/* Single-round binary16 FMA. The product of two half operands is exact
 * in binary32. Compare it directly to the next half midpoint minus the
 * accumulator, avoiding double rounding on a tie. This subtraction is
 * exact in this nonnegative, bounded kernel. Below 1 both operands lie
 * on a 2^-24 grid (2^-25 for tiny midpoints), and above 1 the accumulator
 * and midpoint are within a factor of two. Lifting subnormals to the
 * first normal bin gives them the required fixed spacing. */
static rgba_f diamond_add(rgba_f tap, float weight, rgba_f acc)
{
    rgba_f product = tap * weight;
    rgba_f sum = product + acc;
    rgba_f lift = bits_float4((rgba_u)(sum < 0x1p-14f) & 0x38800000u);
    rgba_u lower = float_bits4(sum + lift) & ~0x1fffu;
    rgba_f threshold = (bits_float4(lower | 0x1000u) - lift) - acc;
    rgba_u up = (rgba_u)(product > threshold) | ((rgba_u)(product == threshold) & (lower >> 13));
    return bits_float4(lower + ((up & 1u) << 13)) - lift;
}

static void diamond_row(uint8_t *dst, const rgba_f *u2, const rgba_f *u, const rgba_f *c,
                        const rgba_f *d, const rgba_f *d2, uint32_t width)
{
    for (uint32_t x = 2; x < width + 2; ++x) {
        rgba_f diagonal = sum_box(u[x + 1], u[x - 1], d[x - 1], d[x + 1]);
        rgba_f axial = sum_box(c[x - 1], u[x], c[x + 1], d[x]);
        rgba_f far = sum_box(c[x - 2], u2[x], c[x + 2], d2[x]);
        rgba_f acc = round_small(c[x] * 0x1.bp-4f);
        acc = diamond_add(diagonal, 0x1.3bcp-4f, acc);
        acc = diamond_add(axial, 0x1.718p-4f, acc);
        acc = diamond_add(far, 0x1.cd8p-5f, acc);
        /* The small-value flush occurs below half an 8-bit step. */
        rgba_b pixels = __builtin_convertvector(acc * 255.f + 0.5f, rgba_b);
        memcpy(dst, &pixels, sizeof(pixels));
        dst += 4;
    }
}

/* Exact 8-bit phase + 4-bit rounded byte downsample box from lg_metal_blur.slang. */
static rgba_f downsample_box_sample(const uint8_t *src, uint32_t stride, uint32_t src_w,
                                    uint32_t src_h, uint32_t dst_w, uint32_t dst_h, int32_t ix,
                                    int32_t iy)
{
    bool odd_x = ((src_w & 1u) != 0u) && (src_w > 1u);
    bool odd_y = ((src_h & 1u) != 0u) && (src_h > 1u);
    uint32_t phase_x = 128u, phase_y = 128u;
    if (odd_x) {
        uint32_t cx = ix < 0 ? 0u : ((uint32_t)ix >= dst_w ? dst_w - 1u : (uint32_t)ix);
        uint32_t num = cx * 256u + 128u;
        uint32_t base = num / dst_w;
        uint32_t rem2 = 2u * (num - base * dst_w);
        uint32_t up = (rem2 > dst_w ? 1u : 0u) | ((rem2 == dst_w ? 1u : 0u) & base & 1u);
        phase_x += base + up;
    }
    if (odd_y) {
        uint32_t cy = iy < 0 ? 0u : ((uint32_t)iy >= dst_h ? dst_h - 1u : (uint32_t)iy);
        uint32_t num = cy * 256u + 128u;
        uint32_t base = num / dst_h;
        uint32_t rem2 = 2u * (num - base * dst_h);
        uint32_t up = (rem2 > dst_h ? 1u : 0u) | ((rem2 == dst_h ? 1u : 0u) & base & 1u);
        phase_y += base + up;
    }
    int32_t ox = ix * 2 + (int32_t)(phase_x >> 8);
    int32_t oy = iy * 2 + (int32_t)(phase_y >> 8);
    int32_t lx = ox < 0 ? 0 : (ox >= (int32_t)src_w ? (int32_t)src_w - 1 : ox);
    int32_t ly = oy < 0 ? 0 : (oy >= (int32_t)src_h ? (int32_t)src_h - 1 : oy);
    int32_t hx = ox + 1 < 0 ? 0 : (ox + 1 >= (int32_t)src_w ? (int32_t)src_w - 1 : ox + 1);
    int32_t hy = oy + 1 < 0 ? 0 : (oy + 1 >= (int32_t)src_h ? (int32_t)src_h - 1 : oy + 1);

    const uint8_t *pa = src + ((size_t)ly * stride + (size_t)lx) * 4u;
    const uint8_t *pb = src + ((size_t)ly * stride + (size_t)hx) * 4u;
    const uint8_t *pc = src + ((size_t)hy * stride + (size_t)lx) * 4u;
    const uint8_t *pd = src + ((size_t)hy * stride + (size_t)hx) * 4u;

    if (!odd_x && !odd_y) {
        rgba_f sum = load_bytes4(pa) + load_bytes4(pb) + load_bytes4(pc) + load_bytes4(pd);
        return round_box(sum * (0.25f / 255.f));
    }
    uint32_t wx = phase_x & 255u;
    uint32_t wy = phase_y & 255u;
    rgba_f samples;
    for (unsigned ch = 0; ch < 4; ++ch) {
        uint32_t top = (uint32_t)pa[ch] * (256u - wx) + (uint32_t)pb[ch] * wx;
        uint32_t bot = (uint32_t)pc[ch] * (256u - wx) + (uint32_t)pd[ch] * wx;
        uint32_t code = (top * (256u - wy) + bot * wy + 2048u) >> 12;
        samples[ch] = (float)code / 4080.f;
    }
    return round_box(samples);
}

static void bilinear_rgba8(const uint8_t *strip, uint32_t stride, uint32_t col_x0, int32_t row_y0,
                           int32_t row_count, double wx, double wy, float out[4])
{
    double sx = clampd(wx - 0.5, (double)col_x0, (double)col_x0 + stride - 1.0);
    double sy = clampd(wy - 0.5, (double)row_y0, (double)row_y0 + row_count - 1.0);
    int32_t x0 = (int32_t)floor(sx);
    int32_t y0 = (int32_t)floor(sy);
    float fx = (float)(sx - (double)x0);
    float fy = (float)(sy - (double)y0);

    uint32_t cx0 = (uint32_t)x0 - col_x0;
    uint32_t cx1 = cx0 + 1 < stride ? cx0 + 1 : cx0;
    int32_t ry0 = y0 - row_y0;
    int32_t ry1 = ry0 + 1;
    ry0 = ry0 < 0 ? 0 : (ry0 >= row_count ? row_count - 1 : ry0);
    ry1 = ry1 < 0 ? 0 : (ry1 >= row_count ? row_count - 1 : ry1);

    const uint8_t *p00 = strip + ((size_t)ry0 * stride + (size_t)cx0) * 4u;
    const uint8_t *p10 = strip + ((size_t)ry0 * stride + (size_t)cx1) * 4u;
    const uint8_t *p01 = strip + ((size_t)ry1 * stride + (size_t)cx0) * 4u;
    const uint8_t *p11 = strip + ((size_t)ry1 * stride + (size_t)cx1) * 4u;

    float w00 = (1.f - fx) * (1.f - fy) * (1.f / 255.f);
    float w10 = fx * (1.f - fy) * (1.f / 255.f);
    float w01 = (1.f - fx) * fy * (1.f / 255.f);
    float w11 = fx * fy * (1.f / 255.f);
    for (unsigned ch = 0; ch < 4; ++ch)
        out[ch] = (float)p00[ch] * w00 + (float)p10[ch] * w10 + (float)p01[ch] * w01 +
                  (float)p11[ch] * w11;
}

void wm_panel_pyramid_free(struct wm_panel_pyramid *pyr)
{
    if (!pyr)
        return;
    if (pyr->rgba)
        free_sized(pyr->rgba, pyr->rgba_bytes);
    *pyr = (struct wm_panel_pyramid){};
}

/* variable_blur_copy_base_mip_compute, edge mode 2. A single
 * reflection at each end followed by a clamp also handles a one-texel axis. */
static int32_t mirrored_texel(int32_t x, int32_t n)
{
    int64_t p = x < 0 ? -(int64_t)x : x;
    if (p >= n)
        p = 2 * (int64_t)(n - 1) - p;
    return p > 0 ? (int32_t)p : 0;
}

/* Golden Gate keeps the active capture in RGBA16F until the first
 * reduction. Inactive views write BGRA8 before the filter reads them.
 * The aligned path can load each full 2x2 cell from the mapped band.
 * For scaled wallpapers use the original fractional sample coordinates. */
struct capture_source {
    const uint8_t *strip;
    uint32_t stride, wall_h, col_x0;
    int32_t row_y0, row_count, x0, y0;
    double scale_x, scale_y;
    unsigned taps;
    bool unorm;
};

static rgba_f capture_sample(const struct capture_source *src, int32_t x, int32_t y)
{
    /* Match downsample4 and downsample8's quadrant and tap order.
     * Each partial sum is rounded, so row-major accumulation differs. */
    static const uint8_t four[] = {2, 3, 0, 1};
    static const uint8_t sixteen[] = {10, 14, 11, 15, 6, 2, 7, 3, 9, 13, 8, 12, 5, 1, 4, 0};
    unsigned side = src->taps, n = side * side;
    const uint8_t *order = side == 2 ? four : sixteen;
    float weight = 1.f / (float)n;
    size_t sx = (size_t)(src->x0 + x) * 2u * side;
    size_t sy = (size_t)(src->y0 + y) * 2u * side;
    rgba_f sum = {};
    if (src->scale_x == 1. && src->scale_y == 1.) {
        size_t stride = (size_t)src->stride * 4u;
        size_t bottom = src->wall_h - sy - 1u - (uint32_t)src->row_y0;
        const uint8_t *origin = src->strip + bottom * stride + (sx - src->col_x0) * 4u;
        for (unsigned k = 0; k < n; ++k) {
            unsigned slot = n == 1 ? 0 : order[k];
            const uint8_t *a = origin - (size_t)(2u * (slot / side)) * stride + (slot % side) * 8u;
            const uint8_t *b = a - stride;
            rgba_f sample =
                load_bytes4(a) + load_bytes4(a + 4) + load_bytes4(b) + load_bytes4(b + 4);
            rgba_f value = round_box(sample * (0.25f / 255.f));
            sum = round_box(sum + value * weight);
        }
    } else {
        for (unsigned k = 0; k < n; ++k) {
            unsigned slot = n == 1 ? 0 : order[k];
            double wy = (double)src->wall_h - ((double)sy + 2. * (slot / side) + 1.) * src->scale_y;
            double wx = ((double)sx + 2. * (slot % side) + 1.) * src->scale_x;
            float sample[4];
            bilinear_rgba8(src->strip, src->stride, src->col_x0, src->row_y0, src->row_count, wx,
                           wy, sample);
            for (unsigned ch = 0; ch < 4; ++ch)
                sum[ch] = panel_half(sum[ch] + panel_half(sample[ch]) * weight);
        }
    }
    if (src->unorm) {
        rgba_b bytes = __builtin_convertvector(sum * 255.f + 0.5f, rgba_b);
        return round_box(__builtin_convertvector(bytes, rgba_f) / 255.f);
    }
    return sum;
}

static void store_bytes4(uint8_t *dst, rgba_f v)
{
    rgba_b b = __builtin_convertvector(v * 255.f + 0.5f, rgba_b);
    memcpy(dst, &b, sizeof(b));
}

/* Each vertical strip owns its columns of both destination levels. Read
 * two extra box columns on each side, including over strip boundaries.
 * As soon as the fifth row arrives the oldest can be retired. */
enum { BLUR_STRIP = 64, BLUR_ROWS = 5 };
struct blur_level {
    const struct capture_source *capture;
    const uint8_t *source;
    uint8_t *copy, *output;
    rgba_f *ring;
    int32_t dx, dy;
    uint32_t sw, sh, dw, dh, stride;
    bool base, clamp;
};

static int32_t mapped_texel(int32_t p, int32_t length, bool clamp)
{
    return clamp ? (p < 0 ? 0 : (p < length ? p : length - 1)) : mirrored_texel(p, length);
}

static void base_box_row(const struct blur_level *j, uint32_t x0, uint32_t width, int32_t y,
                         rgba_f *row)
{
    int32_t y0 = mapped_texel(2 * y + j->dy, (int32_t)j->sh, j->clamp);
    int32_t y1 = mapped_texel(2 * y + j->dy + 1, (int32_t)j->sh, j->clamp);
    uint8_t *dst = j->copy && y >= 0 && (uint32_t)y < j->dh
                       ? j->copy + ((size_t)y * j->stride + x0) * 8u
                       : nullptr;
    for (uint32_t x = 0; x < width + 4u; ++x) {
        int32_t px = 2 * ((int32_t)(x + x0) - 2) + j->dx;
        int32_t a = mapped_texel(px, (int32_t)j->sw, j->clamp);
        int32_t b = mapped_texel(px + 1, (int32_t)j->sw, j->clamp);
        rgba_f ua = capture_sample(j->capture, a, y0);
        rgba_f ub = capture_sample(j->capture, b, y0);
        rgba_f va = capture_sample(j->capture, a, y1);
        rgba_f vb = capture_sample(j->capture, b, y1);
        if (dst && x >= 2u && x < width + 2u) {
            store_bytes4(dst, ua);
            store_bytes4(dst + 4, ub);
            store_bytes4(dst + (size_t)j->stride * 4u, va);
            store_bytes4(dst + (size_t)j->stride * 4u + 4, vb);
            dst += 8;
        }
        /* The first pair in 1223 is the lower row of the source tile,
         * followed by the upper-right and upper-left texels. */
        if (j->clamp) {
            /* With an odd extent Core Animation first copies into an
             * 8-bit raster target and then samples a bilinear box. */
            rgba_u a0 = __builtin_convertvector(ua * 255.f + 0.5f, rgba_u);
            rgba_u a1 = __builtin_convertvector(ub * 255.f + 0.5f, rgba_u);
            rgba_u b0 = __builtin_convertvector(va * 255.f + 0.5f, rgba_u);
            rgba_u b1 = __builtin_convertvector(vb * 255.f + 0.5f, rgba_u);
            row[x] =
                round_box(__builtin_convertvector(a0 + a1 + b0 + b1, rgba_f) * (0.25f / 255.f));
        } else {
            row[x] = round_small(sum_box(va, vb, ub, ua) * 0.25f);
        }
    }
}

static void blur_strips(void *ctx, size_t first, size_t end)
{
    const struct blur_level *j = ctx;
    for (size_t strip = first; strip < end; ++strip) {
        uint32_t x0 = (uint32_t)strip * BLUR_STRIP;
        uint32_t w = j->dw - x0 < BLUR_STRIP ? j->dw - x0 : BLUR_STRIP;
        rgba_f *ring = j->ring + strip * (BLUR_STRIP + 4u) * BLUR_ROWS;
        rgba_f *rows[BLUR_ROWS];
        for (unsigned k = 0; k < BLUR_ROWS; ++k)
            rows[k] = ring + (size_t)k * (w + 4u);
        for (uint32_t y = 0; y < j->dh + 4u; ++y) {
            rgba_f *row = rows[0];
            int32_t py = (int32_t)y - 2;
            if (j->base) {
                base_box_row(j, x0, w, py, row);
            } else {
                for (uint32_t x = 0; x < w + 4u; ++x)
                    row[x] = downsample_box_sample(j->source, j->stride, j->sw, j->sh, j->dw, j->dh,
                                                   (int32_t)(x + x0) - 2, py);
            }
            for (unsigned k = 1; k < BLUR_ROWS; ++k)
                rows[k - 1] = rows[k];
            rows[BLUR_ROWS - 1] = row;
            if (y >= 4u) {
                uint8_t *dst = j->output + ((size_t)(y - 4u) * j->stride + x0) * 4u;
                diamond_row(dst, rows[0], rows[1], rows[2], rows[3], rows[4], w);
            }
        }
    }
}

int wm_panel_capture_prepare(struct wm_panel_capture *out, const struct wm_panel_plan *plan,
                             bool interactive, uint32_t wall_w, uint32_t wall_h,
                             double wall_origin_x, double wall_origin_y, double wall_scale_x,
                             double wall_scale_y)
{
    if (!out)
        return -EINVAL;
    *out = (struct wm_panel_capture){};
    if (!plan || !wall_w || !wall_h || wall_w > (uint32_t)INT32_MAX ||
        wall_h > (uint32_t)INT32_MAX || !isfinite(wall_origin_x) || !isfinite(wall_origin_y) ||
        !isfinite(wall_scale_x) || !isfinite(wall_scale_y) || wall_scale_x <= 0.0 ||
        wall_scale_y <= 0.0)
        return -EINVAL;
    if (!plan->cluster_count)
        return 0;

    /* The backdrop belongs to the SDF group. Preserve its sample phase even
     * when the view is a crop of a larger output, and clamp to the output
     * (not the bar) so the lens can look across a surface edge. */
    double bounds[4] = {INFINITY, INFINITY, -INFINITY, -INFINITY};
    for (uint32_t i = 0; i < plan->elem_count; ++i) {
        const struct wm_panel_resolved_elem *e = &plan->elems[i];
        bounds[0] = fmin(bounds[0], (double)e->cx - (double)e->hw);
        bounds[1] = fmin(bounds[1], (double)e->cy - (double)e->hh);
        bounds[2] = fmax(bounds[2], (double)e->cx + (double)e->hw);
        bounds[3] = fmax(bounds[3], (double)e->cy + (double)e->hh);
    }
    double margin = (double)plan->u.margin + 2.0 * plan->backing_scale;
    /* Core Animation rounds the capture in lower-left output space.
     * Reversing just the scanlines after reduction shifts fractional scales
     * and the 1/8-resolution bucket by up to seven output pixels. */
    double origin_x = wall_origin_x / wall_scale_x;
    double origin_y = ((double)wall_h - wall_origin_y) / wall_scale_y;
    if (!isfinite(origin_x) || !isfinite(origin_y))
        return -ERANGE;
    double g_x0 = fmax(0., origin_x + bounds[0] - margin);
    double g_y0 = fmax(0., origin_y - bounds[3] - margin);
    double g_x1 = fmin((double)wall_w / wall_scale_x, origin_x + bounds[2] + margin);
    double g_y1 = fmin((double)wall_h / wall_scale_y, origin_y - bounds[1] + margin);
    if (g_x1 - g_x0 < 1.0 || g_y1 - g_y0 < 1.0)
        return 0;

    double s = clampd((double)plan->u.backdrop_scale, 0.01, 1.0);
    double left = ceil(g_x0 * s), top = ceil(g_y0 * s);
    double right = floor(g_x1 * s), bottom = floor(g_y1 * s);
    if (!(left < right && top < bottom))
        return 0;
    if (left < INT32_MIN || top < INT32_MIN || right > INT32_MAX || bottom > INT32_MAX ||
        right - left > INT32_MAX || bottom - top > INT32_MAX)
        return -EOVERFLOW;
    *out = (struct wm_panel_capture){
        .wall_origin_x = wall_origin_x,
        .wall_origin_y = wall_origin_y,
        .wall_scale_x = wall_scale_x,
        .wall_scale_y = wall_scale_y,
        .reduced = {(int32_t)left, (int32_t)top, (int32_t)right, (int32_t)bottom},
        .wall_w = wall_w,
        .wall_h = wall_h,
        .scale = (float)s,
        .blur_min = plan->u.blur_min,
        .blur_max = plan->u.blur_max,
        .active = plan->u.highlight_enabled,
    };
    if (interactive || plan->u.highlight_enabled)
        memcpy(out->original, plan->union_box, sizeof(out->original));
    return 0;
}

struct wm_backdrop_rect wm_panel_capture_region(const struct wm_panel_capture *c)
{
    if (!c->wall_w)
        return (struct wm_backdrop_rect){};
    /* A reduced texel spans 2, 4 or 8 source pixels. Include a pixel for
     * fractional bilinear neighbors. Reduction only reads inside the capture
     * (mirroring and clamping are applied in reduced space). */
    double s = c->scale;
    double left = (c->reduced[0] / s) * c->wall_scale_x;
    double right = (c->reduced[2] / s) * c->wall_scale_x;
    double top = c->wall_h - (c->reduced[3] / s) * c->wall_scale_y;
    double bottom = c->wall_h - (c->reduced[1] / s) * c->wall_scale_y;
    if (c->original[2]) {
        left = fmin(left, c->wall_origin_x + c->original[0] * c->wall_scale_x);
        right = fmax(right, c->wall_origin_x + c->original[2] * c->wall_scale_x);
        top = fmin(top, c->wall_origin_y + c->original[1] * c->wall_scale_y);
        bottom = fmax(bottom, c->wall_origin_y + c->original[3] * c->wall_scale_y);
    }
    return (struct wm_backdrop_rect){
        (uint32_t)fmax(0., floor(left - 1.)), (uint32_t)fmax(0., floor(top - 1.)),
        (uint32_t)fmin(c->wall_w, ceil(right + 1.)), (uint32_t)fmin(c->wall_h, ceil(bottom + 1.))};
}

/* A write fence orders the producing dispatch. DMA_BUF_IOCTL_SYNC only
 * manages CPU cache visibility. Finish the read before acknowledging the
 * draw so that the parent can recycle this slot even on a failed frame. */
static int crop_sync(int fd, bool begin)
{
    int rc;
    if (begin) {
        struct pollfd p = {.fd = fd, .events = POLLIN};
        do {
            rc = poll(&p, 1, -1);
        } while (rc < 0 && errno == EINTR);
        if (rc < 0 || !(p.revents & POLLIN) || (p.revents & (POLLERR | POLLNVAL)))
            return rc < 0 ? -errno : -EIO;
    }
    struct dma_buf_sync sync = {.flags = DMA_BUF_SYNC_READ |
                                         (begin ? DMA_BUF_SYNC_START : DMA_BUF_SYNC_END)};
    do {
        rc = ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync);
    } while (rc < 0 && (errno == EINTR || errno == EAGAIN));
    return rc < 0 ? -errno : 0;
}

int wm_panel_grid_prepare(struct wm_panel_grid *grid, const struct wm_panel_capture *capture)
{
    if (!grid || !capture)
        return -EINVAL;
    *grid = (struct wm_panel_grid){};
    if (!capture->wall_w)
        return 0;
    int32_t sb_x = capture->reduced[0], sb_y = capture->reduced[1];
    if (sb_x < 0 || sb_y < 0 || sb_x >= capture->reduced[2] || sb_y >= capture->reduced[3] ||
        !isfinite(capture->scale) || capture->scale <= 0.f || capture->scale > 1.f ||
        !isfinite(capture->blur_min) || !isfinite(capture->blur_max) ||
        capture->wall_scale_x <= 0. || capture->wall_scale_y <= 0.)
        return -EINVAL;
    int32_t sb_w = capture->reduced[2] - sb_x, sb_h = capture->reduced[3] - sb_y;
    double s = (double)capture->scale;
    double origin_x = capture->wall_origin_x / capture->wall_scale_x;
    double origin_y = ((double)capture->wall_h - capture->wall_origin_y) / capture->wall_scale_y;
    if (!isfinite(origin_x) || !isfinite(origin_y))
        return -ERANGE;
    /* Blur pyramid layout matching prepare_blur_mipmap @0x18a9029d4. */
    double source_scale = s;
    int32_t source_origin[2] = {sb_x, sb_y};
    uint32_t *mip_w = grid->w;
    uint32_t *mip_h = grid->h;
    uint32_t n_mips = 1u;
    int32_t *base_off = grid->base_off;
    bool no_base = false, clamp_edges = false;

    if (capture->blur_max > 0.f) {
        float r0 = capture->blur_min * (float)s;
        float r1 = capture->blur_max * (float)s;
        float R0 = r0 * 1.6f;
        float R1 = r1 * 1.6f;
        if (!isfinite(R0) || !isfinite(R1))
            return -ERANGE;
        uint32_t max_wh = sb_w > sb_h ? (uint32_t)sb_w : (uint32_t)sb_h;
        uint32_t L_size = (uint32_t)(floor(log2((double)max_wh)) + 1.0);
        uint32_t L_blur = R1 > 0.f ? (uint32_t)(fmax(ceil(log2((double)R1)), 0.0) + 1.0) : 1u;
        if (L_blur == 1u && R1 != 0.f)
            L_blur = 2u;
        uint32_t levels = L_blur < L_size ? L_blur : L_size;
        if (levels > WM_PANEL_MAX_MIP_LEVELS)
            levels = WM_PANEL_MAX_MIP_LEVELS;
        /* Golden Gate aligns in output pixels. The exponent includes
         * ceil(log2(backdropScale)) on this power-of-two capture path. */
        double align = wm_glass_alignment(levels, (float)s);
        double vx = (double)sb_x - 2.8 * (double)r1;
        double vy = (double)sb_y - 2.8 * (double)r1;
        double vw = (double)sb_w + 5.6 * (double)r1;
        double vh = (double)sb_h + 5.6 * (double)r1;
        if (levels) {
            double X0p = floor(vx / align), Y0p = floor(vy / align);
            double X1p = ceil((vx + vw) / align), Y1p = ceil((vy + vh) / align);
            vx = X0p * align;
            vy = Y0p * align;
            vw = (X1p - X0p) * align;
            vh = (Y1p - Y0p) * align;
        }
        if (vx < INT32_MIN || vy < INT32_MIN || vx + vw > INT32_MAX || vy + vh > INT32_MAX ||
            vw > INT32_MAX - 128 || vh > INT32_MAX - 128) {
            return -EOVERFLOW;
        }
        int32_t bx = (int32_t)trunc(vx + copysign(0.5, vx));
        int32_t by = (int32_t)trunc(vy + copysign(0.5, vy));
        int32_t bw = (int32_t)trunc((vx + vw) + copysign(0.5, vx + vw)) - bx;
        int32_t bh = (int32_t)trunc((vy + vh) + copysign(0.5, vy + vh)) - by;
        if (bw < 2)
            bw = 2;
        if (bh < 2)
            bh = 2;

        /* Odd extents use the clamped raster copy in MetalContext.
         * The tiled copy on even extents uses the mirror edge mode. */
        clamp_edges = ((bw | bh) & 1) != 0;
        uint32_t lm = R0 > 0.f ? (uint32_t)fmax(floor(log2((double)R0)), 0.0) : 0u;
        uint32_t max_l = levels ? levels - 1u : 0u;
        no_base = (max_l < lm ? max_l : lm) != 0u && levels >= 2u;
        n_mips = no_base ? levels - 1u : levels;
        if (!n_mips)
            n_mips = 1u;

        base_off[0] = bx - sb_x;
        base_off[1] = by - sb_y;
        uint32_t w0 = no_base ? (uint32_t)(bw / 2) : (uint32_t)bw;
        uint32_t h0 = no_base ? (uint32_t)(bh / 2) : (uint32_t)bh;
        if (!w0)
            w0 = 1u;
        if (!h0)
            h0 = 1u;
        mip_w[0] = (w0 + 63u) & ~63u;
        mip_h[0] = (h0 + 63u) & ~63u;
        for (uint32_t lv = 1u; lv < n_mips; ++lv) {
            mip_w[lv] = mip_w[lv - 1u] > 3u ? mip_w[lv - 1u] / 2u : 1u;
            mip_h[lv] = mip_h[lv - 1u] > 3u ? mip_h[lv - 1u] / 2u : 1u;
        }
        source_scale = s * (no_base ? 0.5 : 1.0);
        source_origin[0] = no_base ? bx / 2 : bx;
        source_origin[1] = no_base ? by / 2 : by;
    } else {
        mip_w[0] = (uint32_t)sb_w;
        mip_h[0] = (uint32_t)sb_h;
    }

    // Level one sits below level zero. Stack the remaining levels
    // beside it. Clamping each sample to texel centers within its own
    // rectangle avoids guard rows and keeps the footprint near 1.5 WH.
    uint32_t atlas_w = mip_w[0], atlas_h = mip_h[0];
    uint32_t *mip_y = grid->y, *mip_x = grid->x;
    uint32_t side = mip_h[0];
    if (n_mips > 1u) {
        mip_y[1] = side;
        if (ckd_add(&atlas_h, atlas_h, mip_h[1]))
            return -EOVERFLOW;
    }
    for (uint32_t lv = 2u; lv < n_mips; ++lv) {
        mip_x[lv] = mip_w[1];
        mip_y[lv] = side;
        if (ckd_add(&side, side, mip_h[lv]) || mip_w[lv] > atlas_w - mip_x[lv])
            return -EOVERFLOW;
    }
    if (side > atlas_h)
        atlas_h = side;
    if (atlas_w > INT32_MAX || atlas_h > INT32_MAX)
        return -EOVERFLOW;
    bool half_float = capture->active && capture->blur_max == 0.f;
    grid->levels = n_mips;
    grid->atlas_w = atlas_w;
    grid->atlas_h = atlas_h;
    grid->source_scale = (float)source_scale;
    grid->half_float = half_float;
    grid->no_base = no_base;
    grid->clamp_edges = clamp_edges;
    /* Bar pixel (px, py) -> pyramid level-0 normalized UV [0, 1]:
     * level0_texel = px * source_scale - source_origin; uv = level0_texel / mip_0_wh. */
    grid->uv_scale[0] = (float)(source_scale / (double)mip_w[0]);
    grid->uv_scale[1] = (float)(-source_scale / (double)mip_h[0]);
    grid->uv_bias[0] = (float)((origin_x * source_scale - source_origin[0]) / mip_w[0]);
    grid->uv_bias[1] = (float)((origin_y * source_scale - source_origin[1]) / mip_h[0]);
    return 0;
}

int wm_panel_pyramid_build(struct wm_panel_pyramid *out, const struct wm_panel_capture *capture,
                           int wall_fd, const struct wm_backdrop_crop *crop, size_t budget,
                           wm_panel_dispatch *dispatch)
{
    if (!out)
        return -EINVAL;
    *out = (struct wm_panel_pyramid){};
    if (!capture || wall_fd < 0)
        return -EINVAL;
    if (!capture->wall_w)
        return 0;
    uint32_t wall_w = capture->wall_w, wall_h = capture->wall_h;
    double wall_scale_x = capture->wall_scale_x, wall_scale_y = capture->wall_scale_y;
    double wall_origin_x = capture->wall_origin_x, wall_origin_y = capture->wall_origin_y;
    struct wm_panel_grid grid;
    int status = wm_panel_grid_prepare(&grid, capture);
    if (status)
        return status;
    double s = (double)capture->scale;
    int32_t sb_x = capture->reduced[0], sb_y = capture->reduced[1];
    int32_t sb_w = capture->reduced[2] - sb_x, sb_h = capture->reduced[3] - sb_y;

    struct wm_backdrop_rect full = {0, 0, wall_w, wall_h};
    struct wm_backdrop_rect src = crop ? crop->rect : full;
    bool dma = crop && crop->dmabuf;
    struct wm_backdrop_rect need = wm_panel_capture_region(capture);
    if (!wm_backdrop_contains(full, src) || !wm_backdrop_contains(src, need))
        return -ESTALE;
    int32_t row_y0 = (int32_t)need.y0, row_y1 = (int32_t)need.y1;
    int32_t row_count = row_y1 - row_y0;
    uint32_t stride = src.x1 - src.x0;
    size_t row_stride, total_wall_bytes, strip_bytes;
    if (ckd_mul(&row_stride, (size_t)stride, 4u) ||
        ckd_mul(&total_wall_bytes, row_stride, src.y1 - src.y0) ||
        ckd_mul(&strip_bytes, row_stride, (size_t)row_count))
        return -EOVERFLOW;

    struct stat st;
    if (fstat(wall_fd, &st) < 0)
        return -errno;
    if ((!dma && !S_ISREG(st.st_mode)) || st.st_size < 0 || (uint64_t)st.st_size < total_wall_bytes)
        return -EINVAL;

    long page_sz = sysconf(_SC_PAGESIZE);
    if (page_sz <= 0)
        return -EINVAL;
    size_t raw_off = (size_t)(need.y0 - src.y0) * row_stride;
    size_t map_off = dma ? 0 : (raw_off / (size_t)page_sz) * (size_t)page_sz;
    size_t lead = raw_off - map_off;
    size_t map_len = 0;
    if (ckd_add(&map_len, lead, strip_bytes))
        return -EOVERFLOW;

    uint32_t atlas_w = grid.atlas_w, atlas_h = grid.atlas_h, n_mips = grid.levels;
    const uint32_t *mip_w = grid.w, *mip_h = grid.h, *mip_y = grid.y, *mip_x = grid.x;
    const int32_t *base_off = grid.base_off;
    bool no_base = grid.no_base, clamp_edges = grid.clamp_edges, half_float = grid.half_float;
    size_t texel = half_float ? 8u : 4u;
    size_t atlas_pixels = 0, atlas_bytes = 0;
    if (ckd_mul(&atlas_pixels, (size_t)atlas_w, (size_t)atlas_h) ||
        ckd_mul(&atlas_bytes, atlas_pixels, texel) || atlas_bytes > budget) {
        return -ENOSPC;
    }

    /* Framebuffer fetch reads the original output on antialiased edges.
     * Retain the exact visible crop, tightly packed after the mip atlas.
     * Its owning SkData is shared by the crop and the pyramid. */
    int32_t ox = capture->original[0], oy = capture->original[1];
    int32_t ow = capture->original[2] - ox, oh = capture->original[3] - oy;
    size_t original_bytes = 0, total_bytes = atlas_bytes;
    if (capture->original[2] &&
        (ckd_mul(&original_bytes, (size_t)ow, (size_t)oh) ||
         ckd_mul(&original_bytes, original_bytes, 4u) ||
         ckd_add(&total_bytes, atlas_bytes, original_bytes) || total_bytes > budget))
        return -ENOSPC;

    const uint8_t *map_base =
        mmap(nullptr, map_len, PROT_READ, dma ? MAP_SHARED : MAP_PRIVATE, wall_fd, (off_t)map_off);
    if (map_base == MAP_FAILED)
        return -errno;
    if (dma) {
        int err = crop_sync(wall_fd, true);
        if (err) {
            (void)munmap((void *)map_base, map_len);
            return err;
        }
    }
    const uint8_t *strip = map_base + lead;

    const struct capture_source source = {strip,
                                          stride,
                                          wall_h,
                                          src.x0,
                                          row_y0,
                                          row_count,
                                          sb_x,
                                          sb_y,
                                          wall_scale_x,
                                          wall_scale_y,
                                          s >= .5    ? 1u
                                          : s >= .25 ? 2u
                                                     : 4u,
                                          !capture->active};
    uint8_t *atlas = calloc(1, total_bytes);
    int error = 0;
    if (!atlas) {
        error = -ENOMEM;
        goto release;
    }
    if (original_bytes) {
        uint8_t *original = atlas + atlas_bytes;
        bool direct = wall_scale_x == 1.0 && wall_scale_y == 1.0 &&
                      wall_origin_x == floor(wall_origin_x) &&
                      wall_origin_y == floor(wall_origin_y) && wall_origin_x + ox >= 0 &&
                      wall_origin_x + ox + ow <= wall_w && wall_origin_y + oy >= row_y0 &&
                      wall_origin_y + oy + oh <= row_y1;
        for (int32_t y = 0; y < oh; ++y) {
            uint8_t *row = original + (size_t)y * (size_t)ow * 4u;
            if (direct) {
                size_t sy = (size_t)(wall_origin_y + oy + y - row_y0);
                size_t sx = (size_t)(wall_origin_x + ox);
                memcpy(row, strip + (sy * stride + (sx - src.x0)) * 4u, (size_t)ow * 4u);
                continue;
            }
            double wy = wall_origin_y + ((double)(oy + y) + 0.5) * wall_scale_y;
            for (int32_t x = 0; x < ow; ++x) {
                double wx = wall_origin_x + ((double)(ox + x) + 0.5) * wall_scale_x;
                float sample[4];
                bilinear_rgba8(strip, stride, src.x0, row_y0, row_count, wx, wy, sample);
                for (unsigned ch = 0; ch < 4; ++ch)
                    row[(size_t)x * 4u + ch] = (uint8_t)lrintf(clamp01f(sample[ch]) * 255.f);
            }
        }
    }
    uint32_t first_blur_lv = no_base ? 0u : 1u;
    if (first_blur_lv == n_mips) {
        /* With zero blur the capture itself is level zero. A single
         * texel with nonzero blur still fills a padded tile. */
        uint8_t *level = atlas + (size_t)mip_y[0] * atlas_w * texel;
        for (uint32_t y = 0; y < mip_h[0]; ++y) {
            for (uint32_t x = 0; x < mip_w[0]; ++x) {
                int32_t i = sb_w == 1 ? 0 : (int32_t)x;
                int32_t j = sb_h == 1 ? 0 : (int32_t)y;
                rgba_f val = capture_sample(&source, i, j);
                if (half_float) {
                    uint16_t half[4];
                    for (unsigned ch = 0; ch < 4; ++ch)
                        half[ch] = wm_half(val[ch]);
                    memcpy(level, half, sizeof(half));
                } else {
                    store_bytes4(level, val);
                }
                level += texel;
            }
        }
    } else {
        size_t first_width = mip_w[first_blur_lv];
        size_t strips = (first_width + BLUR_STRIP - 1u) / BLUR_STRIP;
        size_t bytes;
        if (ckd_mul(&bytes, first_width + 4u * strips, BLUR_ROWS * sizeof(rgba_f)) ||
            bytes > budget - total_bytes) {
            error = -ENOSPC;
            goto release;
        }
        rgba_f *ring = malloc(bytes);
        if (!ring) {
            error = -ENOMEM;
            goto release;
        }
        struct blur_level job = {.capture = &source,
                                 .copy =
                                     no_base ? nullptr : atlas + (size_t)mip_y[0] * atlas_w * 4u,
                                 .ring = ring,
                                 .sw = (uint32_t)sb_w,
                                 .sh = (uint32_t)sb_h,
                                 .dx = base_off[0],
                                 .dy = base_off[1],
                                 .base = true,
                                 .clamp = clamp_edges,
                                 .stride = atlas_w};
        for (uint32_t lv = first_blur_lv; lv < n_mips; ++lv) {
            job.dw = mip_w[lv];
            job.dh = mip_h[lv];
            job.output = atlas + ((size_t)mip_y[lv] * atlas_w + mip_x[lv]) * 4u;
            size_t count = (job.dw + BLUR_STRIP - 1u) / BLUR_STRIP;
            if (dispatch)
                dispatch(blur_strips, &job, count, (size_t)job.dw * job.dh);
            else
                blur_strips(&job, 0, count);
            job.base = false;
            job.source = job.output;
            job.sw = job.dw;
            job.sh = job.dh;
        }
        free_sized(ring, bytes);
    }

release:
    if (dma) {
        int end = crop_sync(wall_fd, false);
        if (!error)
            error = end;
    }
    (void)munmap((void *)map_base, map_len);
    if (error) {
        if (atlas)
            free_sized(atlas, total_bytes);
        return error;
    }

    for (uint32_t lv = 0; lv < n_mips; ++lv) {
        out->mip_rects[lv][0] = (float)mip_w[lv];
        out->mip_rects[lv][1] = (float)mip_h[lv];
        out->mip_rects[lv][2] = (float)mip_y[lv];
        out->mip_rects[lv][3] = (float)mip_x[lv];
    }

    out->half_float = half_float;
    out->rgba = atlas;
    out->rgba_bytes = total_bytes;
    if (original_bytes) {
        out->original[0] = ox;
        out->original[1] = oy;
        out->original[2] = ow;
        out->original[3] = oh;
    }
    out->atlas_w = atlas_w;
    out->atlas_h = atlas_h;
    out->levels = n_mips;
    out->source_scale = grid.source_scale;
    out->blur_texel_scale = grid.source_scale * 1.6f;

    memcpy(out->uv_scale, grid.uv_scale, sizeof(out->uv_scale));
    memcpy(out->uv_bias, grid.uv_bias, sizeof(out->uv_bias));
    return 0;
}
