#ifndef WM_MATERIAL_PANEL_H
#define WM_MATERIAL_PANEL_H

#include "optics.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

// Binary16 round-to-nearest-even in float registers. The slow case
// covers subnormals and overflow without requiring F16C on the host.
static inline float wm_panel_rounded(float x)
{
    uint32_t bits;
    memcpy(&bits, &x, sizeof(bits));
    uint32_t mag = bits & 0x7fffffffu;
    if (mag == 0 || mag >= 0x477fe000u)
        return x;
    if (mag < 0x38800000u)
        return (float)(_Float16)x;
    bits = (bits + 0xfffu + ((bits >> 13) & 1u)) & ~0x1fffu;
    memcpy(&x, &bits, sizeof(x));
    return x;
}

enum : uint32_t {
    WM_PANEL_MAX_INLINE_ELEMS = 8u,
    WM_PANEL_MAX_MIP_LEVELS = 16u,
};

struct wm_panel_elem {
    double x, y, w, h, radius;
};

struct wm_panel_resolved_elem {
    float cx, cy, hw, hh;
    float corner_radius;
    float circular_x, circular_y;
    uint32_t ordinal; /* Source order before off-target culling and clustering. */
};
static_assert(sizeof(struct wm_panel_resolved_elem) == 32);

static inline void wm_panel_zoom(struct wm_panel_resolved_elem *e, float zoom)
{
    e->hw *= zoom;
    e->hh *= zoom;
    e->corner_radius *= zoom;
}

struct wm_panel_cluster {
    uint32_t first, count;
    int32_t x0, y0, x1, y1;
};

struct wm_panel_plan {
    uint32_t target_w, target_h;
    uint32_t kind;
    double backing_scale;
    struct wm_glass_parameters u;
    struct wm_panel_resolved_elem *elems;
    size_t elem_cap_bytes;
    uint32_t elem_count;
    struct wm_panel_cluster *clusters;
    size_t cluster_cap_bytes;
    uint32_t cluster_count;
    int32_t union_box[4]; /* [x0, y0, x1, y1] across all visible clusters */
};

struct wm_panel_pyramid {
    uint8_t *rgba;
    size_t rgba_bytes;
    int32_t original[4]; /* Full-resolution inset after the tiled levels, x, y, w, h. */
    uint32_t atlas_w, atlas_h, levels;
    bool half_float; /* Unblurred active glass reads the RGBA16F capture directly. */
    float source_scale;
    float mip_rects[WM_PANEL_MAX_MIP_LEVELS][4]; /* (w, h, y_offset, x_offset) */
    float uv_scale[2], uv_bias[2];               /* fragCoord * uv_scale + uv_bias -> [0, 1] UV */
    float blur_texel_scale;                      /* source_scale * 1.6f */
};

/* Build a panel plan in target pixel coordinates (or surface logical coordinates
 * with backing_scale = 1.0 when classifying blur regions). Empty or completely
 * off-target geometry succeeds with cluster_count == 0. */
int wm_panel_plan_build(struct wm_panel_plan *out, uint32_t target_w, uint32_t target_h,
                        uint32_t kind, double backing_scale, float tint_amount,
                        const struct wm_panel_elem *elems, size_t count, double default_radius,
                        double spacing, size_t budget);

/* Admission for a compositor handling independent client submissions.
 * pair_budget counts candidate rectangle tests in the sweep. */
size_t wm_panel_plan_peak_bytes(size_t count);
int wm_panel_plan_build_limited(struct wm_panel_plan *out, uint32_t target_w, uint32_t target_h,
                                uint32_t kind, double backing_scale, float tint_amount,
                                const struct wm_panel_elem *elems, size_t count,
                                double default_radius, double spacing, size_t budget,
                                uint64_t pair_budget);

void wm_panel_plan_free(struct wm_panel_plan *plan);

/* Hit testing uses the same continuous corners as the painted surface.
 * Coordinates are relative to the top-left. A negative radius selects
 * half the shorter side. */
bool wm_panel_hit(double x, double y, double width, double height, double radius);
/* A single clipped control in point space, independent of the optical
 * panel. Resolve only the currently hovered and pressed elements. */
struct wm_panel_resolved_elem wm_panel_control(double x, double y, double width, double height,
                                               double radius, double scale, uint32_t ordinal);

/* Evaluate the merged SDF (distance, grad_x, grad_y) of elems[0..count-1] at (px, py).
 * unit is the number of device pixels per point, zero for geometric queries. */
void wm_panel_sdf_eval(const struct wm_panel_resolved_elem *elems, uint32_t count, float smoothness,
                       float ovalization, float unit, float px, float py, float out_d_gx_gy[3]);

/* Exact allocation for one valid cluster, SIZE_MAX on overflow. */
size_t wm_panel_field_bytes(const struct wm_panel_plan *plan, uint32_t index);

/* Optional synchronous parallel-for. Partition [0, count) into disjoint
 * ranges, run each once and join all work before returning. The pixel
 * estimate lets the renderer avoid dispatch for small fields. */
typedef void wm_panel_job(void *ctx, size_t first, size_t end);
typedef void wm_panel_dispatch(wm_panel_job *run, void *ctx, size_t count, size_t pixels);

/* Rasterize a dense cluster (count > WM_PANEL_MAX_INLINE_ELEMS) into tight RGBA16F
 * texture with point distances and unitless gradients shared by all three passes. Caller frees
 * out_rgba16f with free_sized(ptr, out_bytes). */
int wm_panel_cluster_raster_sdf(const struct wm_panel_plan *plan, uint32_t cluster_index,
                                size_t budget, wm_panel_dispatch *dispatch, int32_t origin_out[2],
                                uint32_t size_out[2], uint16_t **out_rgba16f, size_t *out_bytes);

/* The reduced capture follows the transformed elements. The original
 * crop serves the rim and the interactive layers at full resolution.
 * Together with the immutable wallpaper revision, these are all the
 * inputs to the pyramid. Every byte is initialized and participates in
 * the worker's cache key. Both boxes use [x0, y0, x1, y1]. */
struct wm_panel_capture {
    double wall_origin_x, wall_origin_y, wall_scale_x, wall_scale_y;
    int32_t reduced[4], original[4];
    uint32_t wall_w, wall_h;
    float scale, blur_min, blur_max;
    uint32_t active;
};
static_assert(sizeof(struct wm_panel_capture) == 88);

/* Bar pixel (bx, by) maps to output wallpaper texel
 * (wall_origin_x + bx * wall_scale_x, wall_origin_y + by * wall_scale_y).
 * Empty intersections produce a zero capture. */
int wm_panel_capture_prepare(struct wm_panel_capture *out, const struct wm_panel_plan *plan,
                             bool interactive, uint32_t wall_w, uint32_t wall_h,
                             double wall_origin_x, double wall_origin_y, double wall_scale_x,
                             double wall_scale_y);

/* Shared by the software builder and the compositor GPU passes. The
 * source crop uses lower-left output coordinates. Mip offsets are relative
 * to the atlas, and base_off maps the padded base back into the crop. */
struct wm_panel_grid {
    uint32_t w[WM_PANEL_MAX_MIP_LEVELS], h[WM_PANEL_MAX_MIP_LEVELS];
    uint32_t x[WM_PANEL_MAX_MIP_LEVELS], y[WM_PANEL_MAX_MIP_LEVELS];
    uint32_t levels, atlas_w, atlas_h;
    int32_t base_off[2];
    float source_scale, uv_scale[2], uv_bias[2];
    bool no_base, clamp_edges, half_float;
};

int wm_panel_grid_prepare(struct wm_panel_grid *out, const struct wm_panel_capture *capture);

/* Map the reduced taps and the full-resolution rim back to source texels. */
struct wm_backdrop_rect wm_panel_capture_region(const struct wm_panel_capture *capture);

/* Construct the AGX2 diamond-13 mip atlas from a prepared capture. A null
 * region denotes the complete image. A crop must contain every source tap. */
int wm_panel_pyramid_build(struct wm_panel_pyramid *out, const struct wm_panel_capture *capture,
                           int wall_fd, const struct wm_backdrop_crop *crop, size_t budget,
                           wm_panel_dispatch *dispatch);

void wm_panel_pyramid_free(struct wm_panel_pyramid *pyr);

#ifdef __cplusplus
}
#endif

#endif
