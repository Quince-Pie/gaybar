#ifndef GAYBAR_WALLPAPER_TRANSITION_H
#define GAYBAR_WALLPAPER_TRANSITION_H

#include "material/material_boundary.h"
#include "renderer.h"
#include <stddef.h>
#include <stdint.h>

enum gb_wall_transition_motion : uint8_t {
    GB_WALL_TRANSITION_SWEEP = 0,
    GB_WALL_TRANSITION_LENS = 1,
};

struct gb_wall_transition_options {
    enum wm_style style;
    float tint_amount;   /* System appearance slider, independent of the optional accent below. */
    bool dark;           /* Resolved desktop appearance; no portal query here. */
    bool active;         /* Explicit native active/inactive material input. */
    struct wm_tint tint; /* Straight encoded sRGB bytes, no fitted colors. */
    enum gb_wall_transition_motion motion;
    uint64_t duration_ns; /* Zero uses the shortest unscaled spring timeline. */
    double origin[2];    /* Normalized output location, each in [0,1]. */
    double direction[2]; /* Finite nonzero vector; normalized by this module. */
};

struct gb_wall_transition;

/* draw.shape_mode is contextual:
 * glass: int32 native modes 4/-4/0 represented as uint32 bits, mirrored in
 *        glass.sdf.arg.z(float), which is the actual glass shader consumer;
 * SDF effects: 0=rect, 4=uniform supercircle, 5=per-corner (never image 20/21/22);
 * face: 0=plain, 10=native circle_image, 11=continuous supercircle_image.
 * All draw indices are triangle-expanded, not native quad-index lists.
 */

[[nodiscard]]
bool gb_wall_transition_create(uint32_t width, uint32_t height, double backing_scale,
                               const struct gb_wall_transition_options *options,
                               struct gb_wall_transition **result);

/* A successful update invalidates borrowed frames and regenerates the recipe
 * for the new output/options. Capture geometry is derived for each frame.
 * No GPU work occurs in this controller.
 */
[[nodiscard]]
bool gb_wall_transition_update(struct gb_wall_transition *transition, uint32_t width,
                               uint32_t height, double backing_scale,
                               const struct gb_wall_transition_options *options);

/* All optical groups the selected style can reference as its size changes. */
[[nodiscard]]
unsigned gb_wall_transition_material_groups(const struct gb_wall_transition *);

/* Frame storage remains owned by transition until the next build/update or
 * destroy. The renderer copies spans before returning. No allocation in build.
 * Progress 0 is plain A, progress 1 and first_boot are exact plain B. scene_time
 * is a finite timestamp from the renderer's monotonic scene clock, in seconds.
 * The caller commits only after a successful render. RETRY/failure leaves
 * retained cache history unchanged; another build replaces pending history.
 */
[[nodiscard]]
bool gb_wall_transition_build(struct gb_wall_transition *transition, double progress,
                              double scene_time, bool first_boot,
                              const struct gb_wall_vk_frame **result);

void gb_wall_transition_commit(struct gb_wall_transition *transition);
/* User-selected resource recovery after GB_WALL_VK_FRAME_REPLAN. Rebuilds the
 * most recent optical frame analytically at its original pose and timestamp;
 * valid at most once before commit or a new build. Unavailable retained storage
 * is invalidated immediately; eligibility history still waits for commit.
 * No GPU operation occurs. */
[[nodiscard]]
bool gb_wall_transition_recover_analytic(struct gb_wall_transition *,
                                         const struct gb_wall_vk_frame **);

void gb_wall_transition_destroy(struct gb_wall_transition *transition);

/* Presented geometry and SwiftUI materialization before optical evaluation. */
struct gb_wall_transition_geometry {
    double center[2], radius, presence;
    bool unmasked_ring;
};
[[nodiscard]]
bool gb_wall_transition_geometry_at(const struct gb_wall_transition *transition, double progress,
                                    struct gb_wall_transition_geometry *result);

#endif
