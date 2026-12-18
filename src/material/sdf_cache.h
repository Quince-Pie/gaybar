#ifndef WM_SDF_CACHE_H
#define WM_SDF_CACHE_H
#include "geometry.h"
#include <math.h>
#include <stdint.h>

/* QuartzCore tests whether all four recent ages exceeded 334 ms.
 * A saturating streak gives the same answer as retaining the four ages.
 * Size in points and the raster extent are independent change detectors.
 * A translation alone never resets eligibility. */
struct wm_sdf_stability {
    double width, height, last_change;
    uint8_t steady;
};

static inline bool wm_sdf_stable(struct wm_sdf_stability *s, double time, double width,
                                 double height, bool *changed)
{
    if (fabs(width - s->width) > 1. || fabs(height - s->height) > 1.) {
        s->width = width;
        s->height = height;
        *changed = true;
    }
    if (time - s->last_change <= 0.334)
        s->steady = 0;
    else if (s->steady < 4)
        ++s->steady;
    if (*changed)
        s->last_change = time;
    return s->steady == 4;
}

/* One source SDFState owner, shared by its copied effects. The renderer
 * serializes updates. Times use the same monotonic scene clock as rendering;
 * bounds and the full root transform are the original updater's inputs. */
struct wm_sdf_cache_state {
    int32_t bounds[4];
    struct wm_sdf_stability stability;
    double offset[2], transform[16];
    bool eligible, changed, nested_disabled;
};

void wm_sdf_cache_init(struct wm_sdf_cache_state *state, bool nested_disabled);
bool wm_sdf_cache_advance(struct wm_sdf_cache_state *state, double time, const double transform[16],
                          const int32_t bounds[4], double width, double height, uint16_t elements,
                          uint64_t copies, bool disable_cache);

struct wm_sdf_cache_plan {
    int32_t child_dod[4], requested[4], surface[4];
    uint32_t texture[2];
    int32_t anchor[2], relative_origin[2], cache_bounds[4];
    float padding;
    bool retainable;
};
bool wm_sdf_cache_plan_build(const double local_bounds[4], const double affine[6], float cache_pad,
                             const double node_offset[2], struct wm_sdf_cache_plan *out);
bool wm_sdf_cache_reuse_origin(const double local_bounds[4], const double affine[6],
                               const int32_t relative_origin[2], int32_t out_origin[2]);
bool wm_sdf_cache_copy_dod(const int32_t child_dod[4], double scale, float cache_pad, float own_pad,
                           int32_t out[4]);
bool wm_sdf_cache_plan_contains(const struct wm_sdf_cache_plan *stored,
                                const struct wm_sdf_cache_plan *requested);
bool wm_sdf_cache_contains(const int32_t cached_bounds[4], const int32_t requested_bounds[4]);

struct wm_recipe;
struct wm_glass_packet;
struct wm_render_domain;
/* Cached texture-SDF glass packet. Like wm_recipe_pack_glass, this zeros
 * every nonnull output on failure. */
bool wm_recipe_pack_glass_texture(const struct wm_recipe *recipe,
                                  const struct wm_render_domain *domain, float sdf_scale,
                                  const uint32_t sdf_texture_size[2], struct wm_glass_packet *glass,
                                  uint32_t *texture_function);
bool wm_sdf_cache_glass_quad(const struct wm_recipe *recipe, const struct wm_render_domain *domain,
                             const double backdrop_bounds[4], const int32_t sdf_origin[2],
                             const uint32_t sdf_texture_size[2], float sdf_scale,
                             float render_scale, struct wm_vertex out[4]);

#endif
