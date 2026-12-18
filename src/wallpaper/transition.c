#include "transition.h"
#include "material/clip.h"
#include "material/geometry.h"
#include "material/scissor.h"
#include "material/sdf_cache.h"

#include <float.h>
#include <math.h>
#include <stdbit.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

/* Application motion constants; these do not alter material coefficients. */
constexpr size_t DRAW_CAPACITY = 32;
/* SwiftUI.Spring.smooth on 27.3, with zero initial velocity. */
constexpr double SMOOTH_RESPONSE = .5;
constexpr double SMOOTH_SETTLE_NS = 800000000.;
constexpr double MOTION_END = 0.92;
constexpr double PI = 0x1.921fb54442d18p+1;
static_assert(__STDC_ENDIAN_NATIVE__ == __STDC_ENDIAN_LITTLE__);
static_assert(sizeof(struct wm_vertex) == sizeof(struct gb_wall_vk_vertex));
static_assert(offsetof(struct wm_vertex, local_uv) == offsetof(struct gb_wall_vk_vertex, local));
static_assert(offsetof(struct wm_vertex, source_uv) ==
              offsetof(struct gb_wall_vk_vertex, source_uv));

struct gb_wall_transition {
    uint32_t width, height;
    double backing_scale, local_radius, path_start, path_end, sweep_radius, lens_radius;
    double material_duration_ns;
    double origin[2], direction[2], root_transform[6];
    bool capture_ready, resolve_capture;
    double frame_time;
    int32_t cache_bounds[4];
    struct wm_sdf_cache_state cache_state, cache_pending;
    bool cache_pending_valid;
    bool suppress_cache;
    struct gb_wall_transition_geometry last_geometry;
    struct wm_sdf_cache_plan cache_plan, cache_pending_plan, cache_requested_plan;
    struct gb_wall_transition_geometry cache_geometry, cache_pending_geometry;
    double cache_transform[6], cache_pending_transform[6];
    bool cache_retained, cache_pending_retained, cached_sdf;
    int32_t sdf_origin[2];
    int32_t glass_scissor[4];
    struct gb_wall_transition_options options;
    struct wm_recipe *recipe;
    struct wm_shader_packet packet;
    struct wm_glass_extent glass_extent;
    struct wm_capture_plan capture;
    struct wm_pyramid_plan pyramid;
    struct gb_wall_vk_surface_plan tint_mask_surface, tint_group_surface;
    struct gb_wall_vk_surface_plan sdf_surface;
    double source_scale, source_origin[2];
    uint32_t source_size[2];
    struct gb_wall_vk_frame frame;
    struct gb_wall_vk_draw draws[DRAW_CAPACITY];
    struct gb_wall_vk_vertex vertices[DRAW_CAPACITY][36];
    uint32_t indices[DRAW_CAPACITY][96];
};

static double clamp01(double x)
{
    return x < 0 ? 0 : x > 1 ? 1 : x;
}

static double ease(double t)
{
    t = clamp01(t);
    return clamp01(t * t * t * (10 + t * (-15 + t * 6)));
}

/* revealCoverage uses a normalized derivative floor of 1e-4. Its
 * half-width in pixels can exceed the circle's unit Lipschitz bound
 * on very large outputs. Solve R - R/20000 >= distance at the endpoint. */
static double covering_radius(double distance, double scale)
{
    double pixels = distance * scale;
    return ceil(pixels + fmax(1., pixels / 19999.)) / scale;
}

static void store_float(uint8_t *bytes, size_t offset, float value)
{
    memcpy(bytes + offset, &value, sizeof value);
}

static void copy_glass_packet(struct gb_wall_vk_draw *draw, const struct wm_glass_packet *glass)
{
    static_assert(sizeof(draw->glass) == 48 + sizeof(glass->optics));
    static_assert(sizeof(draw->effect) >= sizeof(glass->view));
    memcpy(draw->glass + 48, &glass->optics, sizeof(glass->optics));
    struct wm_glass_view view = glass->view;
    view.displacement[3] = -view.displacement[3];
    memcpy(draw->effect, &view, sizeof view);
}

static bool prepare(struct gb_wall_transition *t, uint32_t width, uint32_t height,
                    double backing_scale, const struct gb_wall_transition_options *options)
{
    /* Scissors carry signed32 coordinates; capture/blur constructors check
     * their own source packet fields. Device limits belong to the renderer. */
    if (!t || !options || !width || !height || width > (uint32_t)INT32_MAX ||
        height > (uint32_t)INT32_MAX || !isfinite(backing_scale) || backing_scale <= 0 ||
        (options->style != WM_REGULAR && options->style != WM_CLEAR) ||
        (options->motion != GB_WALL_TRANSITION_SWEEP && options->motion != GB_WALL_TRANSITION_LENS))
        return false;
    for (unsigned i = 0; i < 2; ++i)
        if (!isfinite(options->origin[i]) || options->origin[i] < 0 || options->origin[i] > 1 ||
            !isfinite(options->direction[i]))
            return false;
    double length = hypot(options->direction[0], options->direction[1]);
    if (!isfinite(length) || length == 0)
        return false;
    double w = width / backing_scale, h = height / backing_scale;
    double diagonal = hypot(w, h);
    double radius = covering_radius(diagonal, backing_scale);
    if (!isfinite(radius) || radius <= 0 || radius > FLT_MAX / 4)
        return false;
    t->width = width;
    t->height = height;
    t->backing_scale = backing_scale;
    t->sweep_radius = t->local_radius = radius;
    /* Compress both springs by the same factor for short configurations.
     * Retries and capture playback only need the normalized timeline. */
    t->material_duration_ns = fmax(2. * SMOOTH_SETTLE_NS, (double)options->duration_ns);
    t->options = *options;
    wm_sdf_cache_init(&t->cache_state, false);
    for (unsigned i = 0; i < 2; ++i) {
        t->direction[i] = options->direction[i] / length;
        t->origin[i] = options->origin[i] * (i ? h : w);
    }
    struct wm_material_input input = {
        .style = options->style,
        .tint_amount = options->tint_amount,
        .dark = options->dark,
        .active = options->active,
        .width_points = radius * 2,
        .height_points = radius * 2,
        .backing_scale = backing_scale,
        .tint = options->tint,
    };
    t->recipe = wm_recipe_create(&input);
    if (!t->recipe)
        return false;
    struct wm_render_domain domain = {
        .source_width = width,
        .source_height = height,
        .source_scale = 1,
        .transform = {backing_scale, 0, 0, backing_scale},
        .headroom = 1,
        .gamma = 2.2,
        .global_light = false,
        .light_angle = PI / 2,
        .light_opacity = nan(""),
        .light_spread = nan(""),
        .light_height = nan(""),
    };
    if (!wm_recipe_pack(t->recipe, &domain, &t->packet) || !t->packet.plan.has_backdrop)
        return false;
    t->source_scale = 1;
    t->source_size[0] = width;
    t->source_size[1] = height;
    if (!wm_recipe_glass_extent(t->recipe, &t->glass_extent))
        return false;
    /* Face/group opacity is not encoded in their matrices. Selected source
     * recipes use binary layer visibility; never silently ignore another value. */
    if ((t->packet.plan.face_opacity != 0 && t->packet.plan.face_opacity != 1) ||
        (t->packet.plan.tint_group_opacity != 0 && t->packet.plan.tint_group_opacity != 1))
        return false;
    double minimum = 0, latest_entry = -DBL_MAX, farthest = 0;
    for (unsigned y = 0; y < 2; ++y)
        for (unsigned x = 0; x < 2; ++x) {
            double qx = x * w - t->origin[0], qy = y * h - t->origin[1];
            double projection = qx * t->direction[0] + qy * t->direction[1];
            double perpendicular = -qx * t->direction[1] + qy * t->direction[0];
            double radicand = fmax(0, diagonal * diagonal - perpendicular * perpendicular);
            latest_entry = fmax(latest_entry, projection - sqrt(radicand));
            farthest = fmax(farthest, hypot(qx, qy));
            if (projection < minimum)
                minimum = projection;
        }
    double guard = t->packet.plan.shadow_grow +
                   hypot(t->packet.plan.shadow_offset[0], t->packet.plan.shadow_offset[1]) +
                   fmax(t->packet.plan.highlight_pad, 1) + 2 / backing_scale;
    t->path_start = minimum - radius - guard;
    t->path_end = latest_entry;
    t->lens_radius = covering_radius(farthest, backing_scale);
    return true;
}

bool gb_wall_transition_create(uint32_t width, uint32_t height, double backing_scale,
                               const struct gb_wall_transition_options *options,
                               struct gb_wall_transition **result)
{
    if (!result)
        return false;
    *result = nullptr;
    struct gb_wall_transition *t = calloc(1, sizeof *t);
    if (!t)
        return false;
    if (!prepare(t, width, height, backing_scale, options)) {
        gb_wall_transition_destroy(t);
        return false;
    }
    *result = t;
    return true;
}

bool gb_wall_transition_update(struct gb_wall_transition *t, uint32_t width, uint32_t height,
                               double backing_scale,
                               const struct gb_wall_transition_options *options)
{
    if (!t)
        return false;
    struct gb_wall_transition *next;
    if (!gb_wall_transition_create(width, height, backing_scale, options, &next))
        return false;
    wm_recipe_destroy(t->recipe);
    *t = *next;
    free(next);
    t->frame = (struct gb_wall_vk_frame){};
    return true;
}

void gb_wall_transition_destroy(struct gb_wall_transition *t)
{
    if (t) {
        wm_recipe_destroy(t->recipe);
        free(t);
    }
}

static double material_presence(double p, double duration_ns, bool *unmasked_ring)
{
    *unmasked_ring = false;
    if (p <= 0. || p >= 1.)
        return 0.;
    bool inserting = p < .5;
    /* Keep the configured time base through the subtraction. Converting
     * duration before evaluating progress can change the mask by one ulp. */
    double elapsed_ns = p * duration_ns - (inserting ? 0. : duration_ns - SMOOTH_SETTLE_NS);
    if (elapsed_ns <= 0. || (inserting && elapsed_ns >= SMOOTH_SETTLE_NS))
        return 1.;
    double elapsed = elapsed_ns / 1e9;
    double x = elapsed * (2. * PI / SMOOTH_RESPONSE);
    double remaining = (1. + x) * exp(-x);
    /* Avoid cancellation at the beginning of a slow or subpixel lens. */
    double fraction = x < .0001 ? x * x * (.5 - x * (1. / 3. - x * .125)) : 1. - remaining;
    /* SwiftUI interpolates the mask's unit endpoints in binary64. A
     * result just below one includes the ring in the filter bounds.
     * The intermediate rounding is observable in the Metal viewport. */
    double mask = (1. + fraction) - fraction;
    *unmasked_ring = mask < 1.;
    return inserting ? fraction : remaining;
}

bool gb_wall_transition_geometry_at(const struct gb_wall_transition *t, double progress,
                                    struct gb_wall_transition_geometry *g)
{
    if (!t || !g || !isfinite(progress))
        return false;
    double p = clamp01(progress), motion = ease(p / MOTION_END);
    double distance = t->options.motion == GB_WALL_TRANSITION_SWEEP
                          ? t->path_start + (t->path_end - t->path_start) * motion
                          : 0;
    g->presence = material_presence(p, t->material_duration_ns, &g->unmasked_ring);
    g->unmasked_ring &= t->options.style == WM_REGULAR && t->options.active;
    double nominal =
        t->options.motion == GB_WALL_TRANSITION_LENS ? motion * t->lens_radius : t->sweep_radius;
    /* SwiftUI aligns the centered bounds to the backing grid before
     * applying the material's fractional expansion. */
    nominal = round(nominal * t->backing_scale) / t->backing_scale;
    /* .materialize expands a circular element by 10% of its diameter
     * on each side, capped at eight points, as it loses presence. */
    g->radius = nominal + fmin(8., nominal * .2) * (1. - g->presence);
    g->center[0] = t->origin[0] + t->direction[0] * distance;
    g->center[1] = t->origin[1] + t->direction[1] * distance;
    return true;
}

static struct gb_wall_vk_draw *append(struct gb_wall_transition *t, enum gb_wall_vk_pass pass,
                                      const struct wm_vertex *vertices, uint32_t vertex_count,
                                      const uint32_t *indices, uint32_t index_count, uint32_t mode)
{
    if (t->frame.draw_count == DRAW_CAPACITY || !vertex_count || vertex_count > 36 ||
        !index_count || index_count > 96 || index_count % 3)
        return nullptr;
    double lo[2] = {t->width, t->height}, hi[2] = {0, 0};
    for (uint32_t i = 0; i < vertex_count; ++i)
        for (unsigned a = 0; a < 2; ++a) {
            double value = vertices[i].position[a];
            if (!isfinite(value))
                return nullptr;
            lo[a] = fmin(lo[a], value);
            hi[a] = fmax(hi[a], value);
        }
    for (uint32_t i = 0; i < index_count; ++i)
        if (indices[i] >= vertex_count)
            return nullptr;
    size_t slot = t->frame.draw_count++;
    struct gb_wall_vk_draw *d = &t->draws[slot];
    *d = (struct gb_wall_vk_draw){.pass = pass,
                                  .vertex_count = vertex_count,
                                  .index_count = index_count,
                                  .shape_mode = mode,
                                  .edr_scale = 1};
    memcpy(t->vertices[slot], vertices, vertex_count * sizeof *vertices);
    memcpy(t->indices[slot], indices, index_count * sizeof *indices);
    d->vertices = t->vertices[slot];
    d->indices = t->indices[slot];
    for (unsigned a = 0; a < 2; ++a) {
        double limit = a ? t->height : t->width;
        int32_t start = (int32_t)fmax(0, fmin(limit, floor(lo[a])));
        int32_t end = (int32_t)fmax(0, fmin(limit, ceil(hi[a])));
        d->scissor[a] = start;
        d->scissor[a + 2] = end > start ? end - start : 0;
    }
    return d;
}

static void white_fill(uint8_t bytes[16])
{
    memset(bytes, 0, 16);
    constexpr uint16_t white[4] = {0x3c00, 0x3c00, 0x3c00, 0x3c00};
    memcpy(bytes + 8, white, sizeof white);
}

static bool element_scissor(struct gb_wall_transition *, double, int32_t[4]);

static bool sdf_draws(struct gb_wall_transition *t, const struct gb_wall_transition_geometry *g,
                      enum gb_wall_vk_pass pass, double pad, double maximum, bool glass_surface)
{
    /* Changing the layer bounds keeps the optical distances in points. */
    const double *element_matrix = nullptr;
    float element_scale = 1;
    float arguments[12];
    double outset = fmin(pad, 4096), radius = t->local_radius;
    if (!(element_scale > 0) ||
        !wm_sdf_arguments(radius * 2, radius * 2, element_matrix, radius, false,
                          t->packet.plan.ovalization, outset, arguments) ||
        arguments[0] <= 0 || arguments[1] <= 0)
        return false;
    double offset[2] = {0, 0};
    double shadow = 0;
    if (glass_surface) {
        shadow = t->packet.plan.shadow_grow;
        /* Recipe offsets are root points; geometry expects local element units. */
        offset[0] = t->packet.plan.shadow_offset[0];
        offset[1] = t->packet.plan.shadow_offset[1];
    }
    struct wm_sdf_grid grid;
    if (!wm_sdf_grid_build(radius * 2, radius * 2, radius, false, outset, fmin(maximum, 4096),
                           shadow, offset, glass_surface, element_scale, &grid))
        return false;
    double scale = t->backing_scale;
    double affine[6] = {scale,
                        0,
                        0,
                        scale,
                        t->backing_scale * g->center[0] - scale * radius,
                        t->backing_scale * g->center[1] - scale * radius};
    struct wm_vertex vertices[36];
    bool one_part = !glass_surface && grid.nx == 2 && grid.ny == 2;
    bool empty_clip = false;
    uint32_t count;
    constexpr uint32_t quad_indices[6] = {0, 1, 2, 2, 3, 0};
    if (one_part) {
        if (grid.group_count != 1)
            return false;
        double endpoints[4] = {grid.x[0], grid.y[0], grid.x[1], grid.y[1]};
        float uv[4] = {grid.sx[0], grid.sy[0], grid.sx[1], grid.sy[1]};
        int32_t clip[4];
        if (pass == GB_WALL_VK_SDF_CACHE)
            memcpy(clip, t->cache_pending_plan.child_dod, sizeof clip);
        else if (!element_scissor(t, pad, clip))
            return false;
        enum wm_quad_clip_status status = wm_clip_rect_quad(endpoints, uv, affine, clip, vertices);
        if (status == WM_QUAD_CLIP_INVALID)
            return false;
        empty_clip = status == WM_QUAD_CLIP_EMPTY;
        /* Direct present-surface draws with empty clip have no attachment clear. */
        if (empty_clip && (pass == GB_WALL_VK_HIGHLIGHT || pass == GB_WALL_VK_TINT_COMPOSITE))
            return true;
        count = 4;
        /* Keep an empty target pass so masks/cache/gradient surfaces still
         * receive their native clear even when CPU clipping removes the quad. */
    } else
        count = wm_sdf_vertices(&grid, affine, t->source_scale, t->source_origin, t->source_size,
                                vertices);
    if (glass_surface)
        for (uint32_t j = 0; j < count; ++j)
            vertices[j].source_uv[1] = -vertices[j].source_uv[1];
    for (uint32_t i = 0; i < grid.group_count; ++i) {
        const struct wm_mesh_group *group = &grid.groups[i];
        uint32_t mode = (uint32_t)(int32_t)group->mode;
        struct gb_wall_vk_draw *d =
            append(t, pass, vertices, count, one_part ? quad_indices : group->indices,
                   one_part ? 6 : group->index_count, mode);
        if (!d)
            return false;
        if (pass == GB_WALL_VK_SDF_CACHE)
            memcpy(d->scissor, t->sdf_surface.rect, sizeof d->scissor);
        if (empty_clip)
            d->scissor[2] = d->scissor[3] = 0;
        if (glass_surface) {
            memcpy(d->glass, arguments, sizeof arguments);
            store_float(d->glass, 8, group->mode);
            copy_glass_packet(d, &t->packet.glass);
            const int32_t *scissor = t->glass_scissor;
            for (unsigned axis = 0; axis < 2; ++axis) {
                int32_t start = d->scissor[axis] > scissor[axis] ? d->scissor[axis] : scissor[axis];
                int32_t end0 = d->scissor[axis] + d->scissor[axis + 2];
                int32_t end1 = scissor[axis] + scissor[axis + 2];
                int32_t end = end0 < end1 ? end0 : end1;
                d->scissor[axis] = start;
                d->scissor[axis + 2] = end > start ? end - start : 0;
            }
        } else {
            memcpy(d->effect, arguments, sizeof arguments);
            if (pass == GB_WALL_VK_HIGHLIGHT) {
                memcpy(d->effect + 48, t->packet.highlight_vcm, 48);
                memcpy(d->effect + 96, t->packet.key_fill, 40);
            } else if (pass == GB_WALL_VK_TINT_GRADIENT) {
                memcpy(d->effect + 48, t->packet.tint_vcm, 48);
                memcpy(d->effect + 136, t->packet.tint_gradient, 24);
            } else if (pass == GB_WALL_VK_TINT_MASK) {
                memcpy(d->effect + 160, t->packet.tint_mask_fill, 16);
            } else {
                white_fill(d->effect + 160);
            }
        }
    }
    return true;
}

static bool offscreen_surface(const int32_t rect[4], const int32_t parent[4],
                              struct gb_wall_vk_surface_plan *surface)
{
    *surface = (struct gb_wall_vk_surface_plan){};
    if (rect[2] <= 0 || rect[3] <= 0)
        return true;
    memcpy(surface->rect, rect, sizeof surface->rect);
    for (unsigned a = 0; a < 2; ++a) {
        uint64_t rounded = ((uint64_t)(uint32_t)rect[a + 2] + 63) & ~UINT64_C(63);
        if (rounded > UINT32_MAX)
            return false;
        surface->texture[a] = (uint32_t)rounded;
        int64_t extra = ((int64_t)parent[a] + parent[a + 2]) - ((int64_t)rect[a] + rect[a + 2]);
        if (extra < 0)
            extra = 0;
        uint64_t extent = (uint64_t)(uint32_t)rect[a + 2] + (uint64_t)extra + 1;
        surface->extent[a] = extent < rounded ? (uint32_t)extent : (uint32_t)rounded;
    }
    return true;
}

static bool element_bounds(struct gb_wall_transition *t, double pad, double world[4])
{
    double base[4] = {0, 0, 2 * t->local_radius, 2 * t->local_radius};
    if (!wm_uniform_rect_transform(base, t->root_transform, world))
        return false;
    /* LayerNode::compute_dod @18a68f54c..64c transforms the base first.
     * Target-space Float padding follows, preserving each Double rounding. */
    double delta = -fabs(t->root_transform[0]) * (double)(float)pad;
    world[0] += delta;
    world[1] += delta;
    world[2] = delta * -2. + world[2];
    world[3] = delta * -2. + world[3];
    return true;
}
static bool element_scissor(struct gb_wall_transition *t, double pad, int32_t rect[4])
{
    double world[4];
    constexpr double identity[6] = {1, 0, 0, 1, 0, 0};
    return element_bounds(t, pad, world) &&
           wm_scissor_transform(world, identity, t->width, t->height, false, rect);
}
static void clip_scissor(const struct gb_wall_transition *t, int32_t rect[4])
{
    for (unsigned a = 0; a < 2; ++a) {
        int64_t lo = rect[a], hi = lo + rect[a + 2], limit = a ? t->height : t->width;
        if (lo < 0)
            lo = 0;
        if (lo > limit)
            lo = limit;
        if (hi > limit)
            hi = limit;
        rect[a] = (int32_t)lo;
        rect[a + 2] = hi > lo ? (int32_t)(hi - lo) : 0;
    }
}
static bool cached_effect_scissor(struct gb_wall_transition *t, double own_pad, int32_t rect[4])
{
    if (!wm_sdf_cache_copy_dod(t->cache_requested_plan.child_dod, fabs(t->root_transform[0]),
                               t->cache_requested_plan.padding, (float)own_pad, rect))
        return false;
    clip_scissor(t, rect);
    return true;
}
static bool prepare_tint_surfaces(struct gb_wall_transition *t)
{
    const struct wm_plan_parameters *p = &t->packet.plan;
    int32_t mask[4], gradient[4], group[4];
    const double pads[2] = {p->tint_mask_pad, p->tint_gradient_pad};
    int32_t *rects[2] = {mask, gradient};
    for (unsigned i = 0; i < 2; ++i) {
        if (!(i == 0 && t->cached_sdf ? cached_effect_scissor(t, pads[i], rects[i])
                                      : element_scissor(t, pads[i], rects[i])))
            return false;
    }
    bool m = mask[2] > 0 && mask[3] > 0, g = gradient[2] > 0 && gradient[3] > 0;
    if (!m)
        memcpy(group, gradient, sizeof group);
    else if (!g)
        memcpy(group, mask, sizeof group);
    else
        for (unsigned a = 0; a < 2; ++a) {
            group[a] = mask[a] < gradient[a] ? mask[a] : gradient[a];
            int64_t end = (int64_t)mask[a] + mask[a + 2];
            int64_t other = (int64_t)gradient[a] + gradient[a + 2];
            if (other > end)
                end = other;
            group[a + 2] = (int32_t)(end - group[a]);
        }
    int32_t canvas[4] = {0, 0, (int32_t)t->width, (int32_t)t->height};
    return offscreen_surface(mask, group, &t->tint_mask_surface) &&
           offscreen_surface(group, canvas, &t->tint_group_surface);
}

static bool surface_quad(struct gb_wall_transition *t, enum gb_wall_vk_pass pass,
                         const int32_t rect[4], const struct gb_wall_vk_surface_plan *source,
                         uint32_t mode)
{
    if (rect[2] <= 0 || rect[3] <= 0)
        return true;
    float x0 = (float)rect[0], y0 = (float)rect[1];
    float x1 = (float)((double)rect[0] + rect[2]), y1 = (float)((double)rect[1] + rect[3]);
    float u0 = 0, v0 = 0, u1 = 0, v1 = 0;
    if (source) {
        float sx = 1.f / (float)source->texture[0], sy = 1.f / (float)source->texture[1];
        u0 = (float)((double)rect[0] - source->rect[0]) * sx;
        v0 = (float)((double)rect[1] - source->rect[1]) * sy;
        u1 = (float)((double)rect[0] + rect[2] - source->rect[0]) * sx;
        v1 = (float)((double)rect[1] + rect[3] - source->rect[1]) * sy;
    }
    struct wm_vertex v[4] = {{{x0, y0}, {0, 0}, {u0, v0}},
                             {{x1, y0}, {0, 0}, {u1, v0}},
                             {{x1, y1}, {0, 0}, {u1, v1}},
                             {{x0, y1}, {0, 0}, {u0, v1}}};
    constexpr uint32_t indices[6] = {0, 1, 2, 0, 2, 3};
    return append(t, pass, v, 4, indices, 6, mode) != nullptr;
}

static bool prepare_capture(struct gb_wall_transition *t,
                            const struct gb_wall_transition_geometry *g)
{
    double scale = t->backing_scale;
    double radius = t->local_radius;
    if (!isfinite(scale) || scale <= 0)
        return false;
    double affine[6] = {scale,
                        0,
                        0,
                        scale,
                        t->backing_scale * g->center[0] - scale * radius,
                        t->backing_scale * g->center[1] - scale * radius};
    memcpy(t->root_transform, affine, sizeof affine);
    const struct wm_plan_parameters *plan = &t->packet.plan;
    double base_bounds[4] = {0, 0, 2 * radius, 2 * radius};
    double backdrop[4], world_backdrop[4];
    if (!wm_backdrop_bounds(base_bounds, plan->margin, affine, backdrop, world_backdrop))
        return false;
    double outer = (double)((float)plan->smoothness + (float)plan->output_maximum);
    double content[2][4] = {{0, 0, 2 * radius, 2 * radius},
                            {-outer, -outer, 2 * (radius + outer), 2 * (radius + outer)}};
    /* Updater::FilterOp applies the first glass DOD to get_backdrop_bounds
     * (already expanded by margin), not the unexpanded element bounds. */
    memcpy(content[0], backdrop, sizeof backdrop);
    int32_t regions[2][4];
    for (unsigned i = 0; i < 2; ++i) {
        double dod[4];
        if (!wm_glass_dod(&t->glass_extent, content[i], backdrop, dod) ||
            !wm_scissor_transform(dod, affine, t->width, t->height, true, regions[i]))
            return false;
    }
    /* Shared SDFState receives the element contribution, not the broader
     * first backdrop contribution. Original moving-scene traces distinguish
     * them once screen clipping and the giant-circle margin are involved. */
    memcpy(t->cache_bounds, regions[1], sizeof t->cache_bounds);
    double region[4] = {0};
    for (unsigned i = 0; i < 2; ++i) {
        const int32_t *r = regions[i];
        if (r[2] <= 0 || r[3] <= 0)
            continue;
        if (region[2] <= 0 || region[3] <= 0) {
            for (unsigned j = 0; j < 4; ++j)
                region[j] = r[j];
        } else {
            double x = fmin(region[0], r[0]), y = fmin(region[1], r[1]);
            region[2] = fmax(region[0] + region[2], (double)r[0] + r[2]) - x;
            region[3] = fmax(region[1] + region[3], (double)r[1] + r[3]) - y;
            region[0] = x;
            region[1] = y;
        }
    }
    /* Core Animation reduces in bottom-up output space. Flipping only
     * the final UVs changes the mip phase on odd or clipped captures.
     * Reflect the capture domain before inward rounding and alignment. */
    world_backdrop[1] = t->height - (world_backdrop[1] + world_backdrop[3]);
    region[1] = t->height - (region[1] + region[3]);
    struct wm_capture_request request = {
        .source_size = {t->width, t->height},
        .frame = {world_backdrop[0], world_backdrop[1], world_backdrop[2], world_backdrop[3]},
        .margin = 0,
        .scale = plan->backdrop_scale,
        .renderer_scale = 1,
        .replicate_edges = plan->maximum_refraction > 0,
        .raster_flipped = false,
        .region = region,
    };
    if (!wm_glass_filter_dod(t->recipe, affine, t->glass_scissor))
        return false;
    for (unsigned i = 0; i < 2; ++i) {
        int64_t lo = t->glass_scissor[i], hi = lo + t->glass_scissor[i + 2];
        int64_t limit = i ? t->height : t->width;
        if (lo < 0)
            lo = 0;
        if (hi > limit)
            hi = limit;
        if (lo > limit)
            lo = limit;
        t->glass_scissor[i] = (int32_t)lo;
        t->glass_scissor[i + 2] = hi > lo ? (int32_t)(hi - lo) : 0;
    }
    enum wm_capture_status status = WM_CAPTURE_EMPTY;
    if (t->glass_scissor[2] > 0 && t->glass_scissor[3] > 0) {
        status = wm_capture_clipped(&request, &t->capture);
        if (status == WM_CAPTURE_EMPTY) {
            double flipped[6] = {scale, 0, 0, -scale, affine[4], t->height - affine[5]};
            int32_t roi[4];
            memcpy(roi, t->glass_scissor, sizeof roi);
            roi[1] = (int32_t)t->height - roi[1] - roi[3];
            status = wm_capture_filter_fallback(t->recipe, flipped, roi, &t->capture);
        }
        if (status == WM_CAPTURE_INVALID)
            return false;
    } else
        t->capture = (struct wm_capture_plan){};
    t->capture_ready = status == WM_CAPTURE_READY || status == WM_CAPTURE_FILTER_FALLBACK;
    /* An integral zero-blur backdrop can be sampled directly. A
     * fractional layer clip makes Core Animation rasterize the capture
     * through ImageOffscreen. Test the expanded bounds in output pixels. */
    t->resolve_capture = false;
    if (status == WM_CAPTURE_READY && plan->blur_max == 0. && t->capture.scale == .5)
        for (unsigned i = 0; i < 4; ++i) {
            double edge = world_backdrop[i % 2] + (i < 2 ? 0. : world_backdrop[i]);
            if (fabs(edge - round(edge)) >= 1. / 1024.)
                t->resolve_capture = true;
        }
    t->pyramid = (struct wm_pyramid_plan){};
    t->source_origin[0] = t->source_origin[1] = 0;
    t->source_size[0] = t->width;
    t->source_size[1] = t->height;
    t->source_scale = 1;
    if (t->capture_ready) {
        for (uint32_t i = 0; i < t->capture.quad_count; ++i) {
            float *uv = t->capture.quads[i].texcoord;
            uv[1] = (float)t->height - uv[1];
            uv[3] = (float)t->height - uv[3];
        }
        for (uint32_t i = 0; i < t->capture.tap_count; ++i)
            t->capture.taps[2 * i + 1] = -t->capture.taps[2 * i + 1];
        if (status == WM_CAPTURE_READY &&
            !wm_pyramid_build(&t->capture, (float)plan->blur_min, (float)plan->blur_max, scale,
                              &t->pyramid))
            return false;
        bool pyramid = t->pyramid.mip_count != 0;
        t->pyramid.unorm_capture = !t->options.active;
        t->source_scale = pyramid ? t->pyramid.sample_scale : t->capture.scale;
        for (unsigned i = 0; i < 2; ++i) {
            t->source_size[i] = pyramid ? t->pyramid.texture[i] : t->capture.texture[i];
            t->source_origin[i] = pyramid ? t->pyramid.bounds[i] : t->capture.surface[i];
        }
        t->source_origin[1] = t->height * t->source_scale - t->source_origin[1];
    }
    return true;
}

static struct wm_render_domain glass_domain(const struct gb_wall_transition *t)
{
    return (struct wm_render_domain){
        .source_width = t->source_size[0],
        .source_height = t->source_size[1],
        .source_scale = t->source_scale,
        .transform = {t->root_transform[0], 0, 0, t->root_transform[3]},
        .headroom = 1,
        .gamma = 2.2,
        .light_angle = PI / 2,
        .light_opacity = NAN,
        .light_spread = NAN,
        .light_height = NAN,
    };
}
static bool prepare_sdf_cache(struct gb_wall_transition *t,
                              const struct gb_wall_transition_geometry *g)
{
    /* The field covers the entire unclipped element. A sweep's radius
     * alone exceeds the output diagonal, so it can never fit. */
    t->cached_sdf = false;
    if (t->options.motion == GB_WALL_TRANSITION_SWEEP)
        return true;
    const struct wm_plan_parameters *p = &t->packet.plan;
    t->cache_pending = t->cache_state;
    t->cache_pending_plan = t->cache_plan;
    t->cache_pending_geometry = t->cache_geometry;
    memcpy(t->cache_pending_transform, t->cache_transform, sizeof t->cache_transform);
    t->cache_pending_retained = t->cache_retained;
    t->cache_pending_valid = true;
    if (t->cache_bounds[2] <= 0 || t->cache_bounds[3] <= 0)
        return true;
    const double *m = t->root_transform;
    double matrix[16] = {m[0], m[1], 0, 0, m[2], m[3], 0, 0, 0, 0, 1, 0, m[4], m[5], 0, 1};
    /* One owner plus the highlight copy and optional tint-fill copy.
     * The gradient owns a separate SDF. The reveal is a circular clip. */
    uint64_t copies = 1u + (uint64_t)p->has_highlight + (uint64_t)p->has_tint;
    double diameter = 2 * t->local_radius;
    if (!wm_sdf_cache_advance(&t->cache_pending, t->frame_time, matrix, t->cache_bounds, diameter,
                              diameter, 1, copies, false))
        return true;
    if (t->suppress_cache) {
        t->cache_pending_retained = false;
        return true;
    }
    float pad = (float)p->smoothness + (float)p->output_maximum;
    if (p->has_highlight)
        pad = fmaxf(pad, (float)p->highlight_pad);
    if (p->has_tint)
        pad = fmaxf(pad, (float)p->tint_mask_pad);
    double local[4] = {0, 0, 2 * t->local_radius, 2 * t->local_radius};
    if (!wm_sdf_cache_plan_build(local, m, pad, p->shadow_offset, &t->cache_requested_plan))
        return false;
    /* Skip a predictable renderer rejection before building cached draws.
     * Keep the previous successful allocation available for a later pose. */
    const uint32_t *texture = t->cache_requested_plan.texture;
    if (!t->cache_requested_plan.retainable || !gb_wall_vk_sdf_fits(t->width, t->height, texture))
        return true;
    bool same_linear = true;
    for (unsigned i = 0; i < 4; ++i)
        same_linear = same_linear && m[i] == t->cache_transform[i];
    /* retain_surface18a85bcfc..d00 skips cache lookup when this frame's
     * SDFState changed flag is set, even when the old surface contains it. */
    bool hit = t->cache_retained && !t->cache_pending.changed && same_linear &&
               t->cache_geometry.radius == g->radius &&
               wm_sdf_cache_plan_contains(&t->cache_plan, &t->cache_requested_plan);
    if (!hit) {
        t->cache_pending_plan = t->cache_requested_plan;
        t->cache_pending_geometry = *g;
        memcpy(t->cache_pending_transform, m, sizeof t->cache_pending_transform);
        t->cache_pending_retained = true;
    }
    if (!wm_sdf_cache_reuse_origin(local, m, t->cache_pending_plan.relative_origin, t->sdf_origin))
        return false;
    t->sdf_surface = (struct gb_wall_vk_surface_plan){};
    memcpy(t->sdf_surface.rect, t->cache_pending_plan.surface, sizeof t->sdf_surface.rect);
    memcpy(t->sdf_surface.texture, t->cache_pending_plan.texture, sizeof t->sdf_surface.texture);
    memcpy(t->sdf_surface.extent, t->cache_pending_plan.texture, sizeof t->sdf_surface.extent);
    t->frame.sdf_surface = &t->sdf_surface;
    t->frame.sdf_redraw = !hit;
    t->frame.sdf_retain = t->cache_pending_retained;
    t->cached_sdf = true;
    struct wm_render_domain domain = glass_domain(t);
    return wm_recipe_pack_glass_texture(t->recipe, &domain, 1, t->sdf_surface.texture,
                                        &t->packet.glass, &t->packet.glass_texture_function);
}
static bool cached_glass_draw(struct gb_wall_transition *t, enum gb_wall_vk_pass pass)
{
    struct wm_render_domain domain = glass_domain(t);
    const int32_t *src = t->pyramid.mip_count ? t->pyramid.bounds : t->capture.surface;
    double bounds[4] = {src[0], t->source_origin[1] - src[3], src[2], src[3]};
    struct wm_vertex v[4];
    if (!wm_sdf_cache_glass_quad(t->recipe, &domain, bounds, t->sdf_origin, t->sdf_surface.texture,
                                 1, 1, v))
        return false;
    for (unsigned i = 0; i < 4; ++i)
        v[i].source_uv[1] = (float)src[3] / (float)t->source_size[1] - v[i].source_uv[1];
    constexpr uint32_t indices[6] = {0, 1, 2, 2, 3, 0};
    struct gb_wall_vk_draw *d = append(t, pass, v, 4, indices, 6, 0);
    if (!d)
        return false;
    d->cached_sdf = true;
    copy_glass_packet(d, &t->packet.glass);
    memcpy(d->scissor, t->glass_scissor, sizeof d->scissor);
    return true;
}
static bool cached_effect_draw(struct gb_wall_transition *t, enum gb_wall_vk_pass pass, double pad)
{
    float x = (float)t->sdf_origin[0], y = (float)t->sdf_origin[1];
    float right = (float)((double)t->sdf_origin[0] + t->sdf_surface.texture[0]);
    float bottom = (float)((double)t->sdf_origin[1] + t->sdf_surface.texture[1]);
    float u = (float)t->sdf_surface.texture[0] * (1.f / (float)t->sdf_surface.texture[0]);
    float v = (float)t->sdf_surface.texture[1] * (1.f / (float)t->sdf_surface.texture[1]);
    struct wm_vertex vertices[4] = {{{x, y}, {0, 0}, {0, 0}},
                                    {{right, y}, {u, 0}, {0, 0}},
                                    {{right, bottom}, {u, v}, {0, 0}},
                                    {{x, bottom}, {0, v}, {0, 0}}};
    constexpr uint32_t indices[6] = {0, 1, 2, 2, 3, 0};
    struct gb_wall_vk_draw *d = append(t, pass, vertices, 4, indices, 6, 0);
    if (!d || !cached_effect_scissor(t, pad, d->scissor))
        return false;
    d->cached_sdf = true;
    if (pass == GB_WALL_VK_HIGHLIGHT) {
        memcpy(d->effect + 48, t->packet.highlight_vcm, 48);
        memcpy(d->effect + 96, t->packet.key_fill, 40);
    } else
        memcpy(d->effect + 160, t->packet.tint_mask_fill, 16);
    return true;
}

/* The source is clipped by a circular layer, independent of the SDF
 * mesh used for glass. A circle's image coordinates are affine across all
 * four quadrants. Emit one clipped quad with those normalized coordinates,
 * even when float rounding splits the lens into several mesh groups. */
static bool reveal_image(struct gb_wall_transition *t, const struct gb_wall_transition_geometry *g)
{
    /* Include the whole antialiasing footprint before rasterization. */
    double pixels = g->radius * t->backing_scale;
    double footprint = fmax(1., pixels / 20000.);
    double margin = footprint / t->backing_scale;
    double end = 2. * g->radius + margin;
    const double box[4] = {-margin, -margin, end, end};
    float uv_edge = (float)(1. + margin / g->radius);
    const float uv[4] = {-uv_edge, -uv_edge, uv_edge, uv_edge};
    const int32_t clip[4] = {0, 0, (int32_t)t->width, (int32_t)t->height};
    struct wm_vertex vertices[4];
    enum wm_quad_clip_status status = wm_clip_rect_quad(box, uv, t->root_transform, clip, vertices);
    if (status == WM_QUAD_CLIP_INVALID)
        return false;
    if (status == WM_QUAD_CLIP_EMPTY)
        return true;
    constexpr uint32_t indices[6] = {0, 1, 2, 2, 3, 0};
    if (!append(t, GB_WALL_VK_REVEAL, vertices, 4, indices, 6, 10))
        return false;

    /* Keep another 15 pixels beyond full coverage for interpolation
     * and raster precision before retiring source blocks. */
    double safe = pixels - footprint - 15.;
    if (safe > 0.) {
        t->frame.outgoing_retired[0] = t->backing_scale * g->center[0];
        t->frame.outgoing_retired[1] = t->backing_scale * g->center[1];
        t->frame.outgoing_retired[2] = safe;
    }
    return true;
}

static enum gb_wall_vk_pass glass_pass(const struct gb_wall_transition *t)
{
    /* The shader selects bleed from the current packet. Pin its pipeline
     * family to the prewarmed style across all size thresholds. */
    return t->options.style == WM_CLEAR ? GB_WALL_VK_GLASS_CLEAR : GB_WALL_VK_GLASS_REGULAR;
}

/* Metal computes the backdrop's derivatives in the temporary layer
 * used for partial opacity. Keep the low bits of that layer's origin
 * when folding its final source-over into the destination draw. */
static unsigned backdrop_phase(const struct gb_wall_transition *t,
                               const struct gb_wall_transition_geometry *g)
{
    if ((float)g->presence * 255.f >= 254.5f)
        return (t->height & 1u) << 1;
    const struct wm_plan_parameters *p = &t->packet.plan;
    double scale = t->backing_scale;
    double extent = (g->radius + p->margin) * scale;
    double shadow = t->glass_extent.shadow_radius *
                    wm_gaussian_expansion(t->glass_extent.shadow_opacity, false);
    double left = floor(g->center[0] * scale - extent);
    double bottom = floor(t->height - g->center[1] * scale - extent);
    /* Both active styles carry an eight-point offset, including clear
     * glass whose drop shadow has zero strength. */
    double dx = shadow, dy = shadow + 8.;
    if (g->unmasked_ring) {
        double q = g->presence;
        double ring = sqrt(2.) * (1. + 4. * q) * wm_gaussian_expansion(.06f * (float)q, false);
        dx = fmax(dx, ring);
        dy = fmax(dy, ring + 8. * q);
    }
    left = floorf((float)(left - dx * scale) + 255.f / 512.f);
    bottom = floorf((float)(bottom - dy * scale) + 255.f / 512.f);
    uint32_t x = (uint32_t)fmax(0., fmin(t->width, left));
    uint32_t y = (uint32_t)fmax(0., fmin(t->height, bottom));
    return (x & 1u) | (((t->height - y) & 1u) << 1);
}

static bool build_geometry(struct gb_wall_transition *t,
                           const struct gb_wall_transition_geometry *g,
                           const struct gb_wall_vk_frame **result)
{
    t->last_geometry = *g;
    if (g->radius == 0 || (float)g->presence == 0.f) {
        *result = &t->frame;
        return true;
    }
    t->local_radius = g->radius;
    if (!wm_recipe_motion(t->recipe, 2. * g->radius, (float)g->presence, &t->packet) ||
        !wm_recipe_glass_extent(t->recipe, &t->glass_extent) || !prepare_capture(t, g))
        return false;
    t->frame.draws = t->draws;
    t->frame.capture = t->capture_ready ? &t->capture : nullptr;
    t->frame.pyramid = t->capture_ready ? &t->pyramid : nullptr;
    t->frame.material_opacity = (float)g->presence;
    const struct wm_plan_parameters *p = &t->packet.plan;
    if (!prepare_sdf_cache(t, g))
        return false;
    if (t->capture_ready) {
        if (!t->cached_sdf) {
            struct wm_render_domain domain = glass_domain(t);
            if (!wm_recipe_pack_glass(t->recipe, &domain, &t->packet.glass,
                                      &t->packet.glass_texture_function))
                return false;
        }
        t->packet.glass.view.resolve_capture = t->resolve_capture;
        t->packet.glass.view.edge[3] = (float)backdrop_phase(t, g);
    }
    if (t->frame.sdf_redraw && !sdf_draws(t, &t->cache_pending_geometry, GB_WALL_VK_SDF_CACHE,
                                          t->cache_pending_plan.padding, 4096, false))
        return false;
    if (!reveal_image(t, g))
        return false;
    enum gb_wall_vk_pass glass = glass_pass(t);
    double inner = p->smoothness - p->output_minimum;
    if (t->capture_ready && !(t->cached_sdf ? cached_glass_draw(t, glass)
                                            : sdf_draws(t, g, glass, g->presence, inner, true)))
        return false;
    if (p->has_tint && p->tint_group_opacity != 0) {
        if (!prepare_tint_surfaces(t))
            return false;
    }
    if (p->has_tint && p->tint_group_opacity != 0 && t->tint_mask_surface.rect[2] > 0 &&
        t->tint_mask_surface.rect[3] > 0) {
        t->frame.tint_ramp_rgba16f = t->packet.tint_ramp_rgba16f;
        size_t base_draw = t->frame.draw_count;
        if (!sdf_draws(t, g, GB_WALL_VK_TINT_GRADIENT, p->tint_gradient_pad,
                       p->tint_gradient_maximum, false))
            return false;
        size_t n_grad = t->frame.draw_count - base_draw;
        bool fused_ok = false;
        if (n_grad == 0) {
            fused_ok = true;
        } else if (n_grad == 1 && t->draws[base_draw].vertex_count == 4 &&
                   t->draws[base_draw].index_count == 6) {
            struct gb_wall_vk_draw gd = t->draws[base_draw];
            struct wm_vertex gv[4];
            uint32_t gi[6];
            memcpy(gv, t->vertices[base_draw], sizeof gv);
            memcpy(gi, t->indices[base_draw], sizeof gi);
            t->frame.draw_count = base_draw;
            if (gd.scissor[2] <= 0 || gd.scissor[3] <= 0) {
                fused_ok = true;
            } else {
                if (!(t->cached_sdf ? cached_effect_draw(t, GB_WALL_VK_TINT_MASK, p->tint_mask_pad)
                                    : sdf_draws(t, g, GB_WALL_VK_TINT_MASK, p->tint_mask_pad,
                                                p->tint_mask_maximum, false)))
                    return false;
                size_t n_mask = t->frame.draw_count - base_draw;
                if (n_mask == 0) {
                    fused_ok = true;
                } else if (n_mask == 1 && t->draws[base_draw].vertex_count == 4 &&
                           t->draws[base_draw].index_count == 6) {
                    struct gb_wall_vk_draw md = t->draws[base_draw];
                    struct wm_vertex mv[4];
                    memcpy(mv, t->vertices[base_draw], sizeof mv);
                    t->frame.draw_count = base_draw;
                    int32_t sc[4];
                    for (unsigned a = 0; a < 2; ++a) {
                        int32_t lo = gd.scissor[a];
                        if (md.scissor[a] > lo)
                            lo = md.scissor[a];
                        if (t->tint_mask_surface.rect[a] > lo)
                            lo = t->tint_mask_surface.rect[a];
                        int32_t hi = gd.scissor[a] + gd.scissor[a + 2];
                        int32_t hi1 = md.scissor[a] + md.scissor[a + 2];
                        int32_t hi2 =
                            t->tint_mask_surface.rect[a] + t->tint_mask_surface.rect[a + 2];
                        if (hi1 < hi)
                            hi = hi1;
                        if (hi2 < hi)
                            hi = hi2;
                        sc[a] = lo;
                        sc[a + 2] = hi > lo ? hi - lo : 0;
                    }
                    double gx0 = gv[0].position[0], gx1 = gv[1].position[0];
                    double gy0 = gv[0].position[1], gy1 = gv[3].position[1];
                    bool gv_covers_mv =
                        gx0 <= (double)mv[0].position[0] && gy0 <= (double)mv[0].position[1] &&
                        gx1 >= (double)mv[1].position[0] && gy1 >= (double)mv[3].position[1];
                    if (sc[2] <= 0 || sc[3] <= 0 || !(gx1 > gx0) || !(gy1 > gy0)) {
                        fused_ok = true;
                    } else if (gv_covers_mv) {
                        double gu0 = gv[0].local_uv[0], gu1 = gv[1].local_uv[0];
                        double gv0 = gv[0].local_uv[1], gv1 = gv[3].local_uv[1];
                        double sx = (gu1 - gu0) / (gx1 - gx0);
                        double sy = (gv1 - gv0) / (gy1 - gy0);
                        for (unsigned v = 0; v < 4; ++v) {
                            mv[v].source_uv[0] = mv[v].local_uv[0];
                            mv[v].source_uv[1] = mv[v].local_uv[1];
                            mv[v].local_uv[0] =
                                (float)(gu0 + ((double)mv[v].position[0] - gx0) * sx);
                            mv[v].local_uv[1] =
                                (float)(gv0 + ((double)mv[v].position[1] - gy0) * sy);
                        }
                        struct gb_wall_vk_draw *tc =
                            append(t, GB_WALL_VK_TINT_COMPOSITE, mv, 4, gi, 6, gd.shape_mode);
                        if (!tc)
                            return false;
                        tc->cached_sdf = md.cached_sdf;
                        memcpy(tc->scissor, sc, sizeof sc);
                        memcpy(tc->effect, gd.effect, 48);
                        memcpy(tc->effect + 48, t->packet.tint_vcm, 48);
                        memcpy(tc->effect + 136, t->packet.tint_gradient, 24);
                        memcpy(tc->effect + 160, t->packet.tint_mask_fill, 16);
                        /* Pack ExtraUniforms into tc->glass (256 bytes):
                         * u0 = {maskOrigin.xy, grpOrigin.xy},
                         * u1 = {isCached, maskMode, fused=1, sameSdf},
                         * u2.xy = tint_mask_surface.texture,
                         * f0..f2 (offset 64..111) = mask SdfFragmentUniforms. */
                        memset(tc->glass, 0, sizeof tc->glass);
                        int32_t u0[4] = {t->tint_mask_surface.rect[0], t->tint_mask_surface.rect[1],
                                         t->tint_group_surface.rect[0],
                                         t->tint_group_surface.rect[1]};
                        bool same_sdf = !md.cached_sdf && md.shape_mode == gd.shape_mode &&
                                        memcmp(md.effect, gd.effect, 48) == 0 &&
                                        memcmp(&mv[0].source_uv, &mv[0].local_uv, 8) == 0 &&
                                        memcmp(&mv[1].source_uv, &mv[1].local_uv, 8) == 0 &&
                                        memcmp(&mv[2].source_uv, &mv[2].local_uv, 8) == 0 &&
                                        memcmp(&mv[3].source_uv, &mv[3].local_uv, 8) == 0;
                        uint32_t u1[4] = {md.cached_sdf ? 1u : 0u, md.shape_mode, 1u,
                                          same_sdf ? 1u : 0u};
                        memcpy(tc->glass + 0, u0, 16);
                        memcpy(tc->glass + 16, u1, 16);
                        memcpy(tc->glass + 32, t->tint_mask_surface.texture, 8);
                        memcpy(tc->glass + 64, md.effect, 48);
                        fused_ok = true;
                    }
                }
            }
        }
        if (!fused_ok) {
            t->frame.draw_count = base_draw;
            t->frame.tint_mask_surface = &t->tint_mask_surface;
            t->frame.tint_group_surface = &t->tint_group_surface;
            if (!(t->cached_sdf ? cached_effect_draw(t, GB_WALL_VK_TINT_MASK, p->tint_mask_pad)
                                : sdf_draws(t, g, GB_WALL_VK_TINT_MASK, p->tint_mask_pad,
                                            p->tint_mask_maximum, false)))
                return false;
            if (!sdf_draws(t, g, GB_WALL_VK_TINT_GRADIENT, p->tint_gradient_pad,
                           p->tint_gradient_maximum, false))
                return false;
            if (!surface_quad(t, GB_WALL_VK_TINT_COMPOSITE, t->tint_mask_surface.rect, nullptr, 1))
                return false;
            struct gb_wall_vk_draw *tc = &t->draws[t->frame.draw_count - 1];
            memset(tc->glass, 0, sizeof tc->glass);
            memcpy(tc->effect, t->tint_mask_surface.rect, 8);
            memcpy(tc->effect + 48, t->packet.tint_vcm, 48);
        }
    }
    /* The extracted idle foreground has an identically zero VCM alpha row,
     * independent of style, appearance, activity and byte tint. Its native
     * finite-coverage face is a pure identity on this opaque SDR destination.
     * Omit that pass; do not substitute a different face tessellation.
     * Source/domain argument: material/IDLE_FACE.md. The native packet is kept. */
    if (p->has_highlight && p->highlight_opacity != 0 &&
        !(t->cached_sdf ? cached_effect_draw(t, GB_WALL_VK_HIGHLIGHT, p->highlight_pad)
                        : sdf_draws(t, g, GB_WALL_VK_HIGHLIGHT, p->highlight_pad,
                                    p->highlight_maximum, false)))
        return false;
    *result = &t->frame;
    return true;
}

unsigned gb_wall_transition_material_groups(const struct gb_wall_transition *t)
{
    if (!t)
        return 0;
    bool clear = glass_pass(t) == GB_WALL_VK_GLASS_CLEAR;
    return GB_WALL_VK_COMMON_MATERIAL |
           (clear ? GB_WALL_VK_CLEAR_MATERIAL : GB_WALL_VK_REGULAR_MATERIAL) |
           (t->packet.plan.has_tint && t->packet.plan.tint_group_opacity
                ? GB_WALL_VK_TINTED_MATERIAL
                : 0);
}

bool gb_wall_transition_build(struct gb_wall_transition *t, double progress, double scene_time,
                              bool first_boot, const struct gb_wall_vk_frame **result)
{
    if (!t || !result || !isfinite(progress) || !isfinite(scene_time))
        return false;
    *result = nullptr;
    t->cache_pending_valid = false;
    t->suppress_cache = false;
    t->frame_time = scene_time;
    t->frame = (struct gb_wall_vk_frame){};
    if (first_boot || progress >= 1) {
        t->frame.plain_incoming = true;
        *result = &t->frame;
        return true;
    }
    if (progress <= 0) {
        *result = &t->frame;
        return true;
    }
    struct gb_wall_transition_geometry g;
    if (!gb_wall_transition_geometry_at(t, progress, &g))
        return false;
    return build_geometry(t, &g, result);
}

bool gb_wall_transition_recover_analytic(struct gb_wall_transition *t,
                                         const struct gb_wall_vk_frame **result)
{
    if (!t || !result || !t->cache_pending_valid || !t->frame.sdf_surface || t->suppress_cache)
        return false;
    *result = nullptr;
    /* REPLAN means the renderer no longer has usable retained SDF storage.
     * Invalidate that ownership fact even if the analytic submission retries;
     * the eligibility clock itself still commits only on successful rendering. */
    t->cache_retained = false;
    t->suppress_cache = true;
    t->frame = (struct gb_wall_vk_frame){};
    return build_geometry(t, &t->last_geometry, result);
}

void gb_wall_transition_commit(struct gb_wall_transition *t)
{
    if (t && t->cache_pending_valid) {
        t->cache_state = t->cache_pending;
        t->cache_plan = t->cache_pending_plan;
        t->cache_geometry = t->cache_pending_geometry;
        memcpy(t->cache_transform, t->cache_pending_transform, sizeof t->cache_transform);
        t->cache_retained = t->cache_pending_retained;
        t->cache_pending_valid = false;
    }
}
