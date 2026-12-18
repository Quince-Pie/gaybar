/* Public regular/clear fixed-appearance specialization of the extracted source.
 * Unevaluated SpecV1 definitions remain maps; dimensions are evaluated at runtime.
 */
#include "material_internal.h"
#include "material_math.h"
#include "material_specs.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
double apple_log(double);
static double clampd(double x, double a, double b)
{
    x = x >= a ? x : a;
    return x > b ? b : x;
}
static double map_position(double x, double lo, double hi)
{
    double w = sqrt((hi - lo) * (hi - lo));
    if (!(w > 0x1p-26))
        return 0;
    double a = sqrt((x - lo) * (x - lo));
    return (x < lo ? -a : a) / w;
}
static double smooth(double x)
{
    return (x * x) * (3. - (x + x));
}
static double mapd(const struct wm_map *m, double x)
{
    double t = map_position(x, m->in[0], m->in[1]);
    if (!m->has_upper || t <= 1) {
        double s = clampd(m->reverse ? 1 - t : t, 0, 1);
        return m->out[0] + (m->out[1] - m->out[0]) * s;
    }
    double t2 = map_position(x, m->in[1], m->in[1] + m->transition);
    if (!m->reverse)
        return m->out[1] + (m->upper - m->out[1]) * smooth(clampd(t2, 0, 1));
    return m->upper + (m->out[0] - m->upper) * smooth(clampd(1 - t2, 0, 1));
}
static float mapf(const struct wm_map *m, double x)
{
    double t = map_position(x, m->in[0], m->in[1]);
    float lo = (float)m->out[0], hi = (float)m->out[1];
    if (!m->has_upper || t <= 1) {
        float s = (float)clampd(m->reverse ? 1 - t : t, 0, 1);
        return lo + (hi - lo) * s;
    }
    double t2 = map_position(x, m->in[1], m->in[1] + m->transition);
    float up = (float)m->upper;
    if (!m->reverse)
        return hi + (up - hi) * (float)smooth(clampd(t2, 0, 1));
    return up + (lo - up) * (float)smooth(clampd(1 - t2, 0, 1));
}
static double iom(const struct wm_iom *v, double D)
{
    return v->mapped ? mapd(&v->map, D) : v->value;
}
static double shadow_extent(float opacity)
{
    double d = opacity;
    if (d >= .505)
        return ((fmin(d, 1.) + -.505) / .495) * .05 + 1.65;
    if (d <= .005)
        return 0;
    d = fmax(d + -.005, 0);
    d += d;
    d = apple_log(d) * .3 + 1.65;
    return d < 0 ? 0 : d;
}
static void identity(float m[20])
{
    memset(m, 0, 80);
    m[0] = m[6] = m[12] = m[18] = 1;
}
static void ycc_matrix(const struct wm_ycc *y, float m[20])
{
    wm_ycc_adjust(1, y->black, y->white, y->saturation, m);
    if (y->mask & 1) {
        float a = y->fill[0][3], na = 1.f - a, enc[3];
        for (unsigned i = 0; i < 3; i++)
            enc[i] = wm_srgb_encode(y->fill[0][i]);
        for (unsigned k = 0; k < 20; k++) {
            if (k == 18)
                m[k] = a + m[k] * na;
            else {
                float v = k % 5 == 4 && k < 15 ? enc[k / 5] : 0;
                m[k] = a * v + na * m[k];
            }
        }
    }
    if (y->mask & 2) {
        float a[20];
        identity(a);
        for (unsigned i = 0; i < 3; i++) {
            float x = y->fill[1][3] * wm_srgb_encode(y->fill[1][i]);
            x = x > .99609375f ? .99609375f : x;
            a[6 * i] = x / (1.f - x) + 1.f;
        }
        wm_matrix_multiply(a, m, m);
    }
    if (y->mask & 4) {
        float a[20];
        identity(a);
        float alpha = y->fill[2][3], na = 1 - alpha;
        for (unsigned i = 0; i < 3; i++) {
            float v = alpha + na * wm_srgb_encode(y->fill[2][i]),
                  k = v < .00390625f ? 9999.f : 1.f / v;
            a[6 * i] = k;
            a[5 * i + 4] = 1 - k;
        }
        wm_matrix_multiply(a, m, m);
    }
    for (unsigned i = 0; i < 20; i++) {
        float v = m[i], eps = wm_float(0x2b8cbccc), q = wm_float(0x38d1b717);
        if (-eps < v && v < eps)
            v = 0;
        float r = v / q;
        m[i] = roundf(r) * q;
    }
}
static void adjust_blur(struct wm_recipe *r)
{
    double v = r->outer_amount;
    if (v == 0 || r->outer_height == 0 || r->refraction_opacity == 0)
        v = 0;
    double *d = r->blur_distances;
    float *o = r->blur_opacities;
    if (!(v < d[4]))
        return;
    unsigned i = v < d[3] ? 2 : 3;
    double lo = d[i], hi = d[i + 1], dv;
    float olo = o[i], ohi = o[i + 1], s;
    if (fabs(hi - lo) > 0x1p-26) {
        double t = (double)(ohi - olo) / (hi - lo);
        s = (float)((double)olo + (double)(float)((v - lo) * t));
        dv = v;
    } else if (hi < v) {
        dv = hi;
        s = ohi;
    } else {
        dv = lo;
        s = olo;
    }
    if (i == 2) {
        o[3] = s;
        d[3] = dv;
        d[4] = dv;
    } else {
        d[4] = dv;
        o[4] = s;
    }
}
static void ranges(struct wm_recipe *r)
{
    double hi = 1.;
    if (r->shadow_opacity != 0 && r->shadow_radius > 0)
        hi = fmax(hi, r->shadow_radius * shadow_extent(r->shadow_opacity));
    if (r->blur_radius != 0) {
        double *d = r->blur_distances;
        float *o = r->blur_opacities;
        double lo = d[0] < d[1] && o[0] == o[1] ? d[1] : d[0],
               last = d[3] < d[4] && o[3] == o[4] ? d[3] : d[4];
        bool le = last <= lo;
        if (le) {
            last = d[4];
            lo = d[0];
        }
        if (lo < last)
            hi = fmax(hi, last + 1.);
    }
    bool outer_on = r->outer_amount != 0 && r->outer_height != 0 && r->refraction_opacity != 0;
    bool inner_on = r->inner_amount != 0 && r->inner_height != 0;
    if ((outer_on || inner_on) && r->refraction_opacity != 0 &&
        r->refraction_distances[0] <= r->refraction_distances[1])
        hi = fmax(hi, r->refraction_distances[1] + 1.);
    r->plan.output_minimum = -10000;
    r->plan.output_maximum = hi;
    double sh = 0;
    if (r->shadow_opacity > 0 && r->shadow_vibrancy > 0) {
        sh = fmax(fabs(r->shadow_amount), r->shadow_radius * shadow_extent(r->shadow_opacity));
        sh += fmax(fabs(r->shadow_offset[0]), fabs(r->shadow_offset[1]));
    }
    double blur = 0;
    for (unsigned i = 0; i < 5; i++)
        if (r->blur_distances[i] >= 0)
            blur = fmax(blur, r->blur_distances[i]);
    if (r->blur_radius <= 0)
        blur *= 0;
    double refr =
        fmax(r->inner_amount, r->refraction_opacity > 0 ? r->outer_amount : r->outer_amount * 0.);
    double bleed = r->bleed_opacity > 0 ? fabs(r->bleed_amount) : 0;
    r->plan.margin = fmax(fmax(sh, blur), fmax(refr, bleed));
}
/* Golden Gate regular and clear. The appearance slider is independent
 * of the optional accent color applied by the wallpaper tint pass. */
static float panel_half(float x)
{
    uint16_t code = wm_half(x);
    _Float16 h;
    memcpy(&h, &code, sizeof(h));
    return (float)h;
}

static float clamp01f(float value)
{
    return fminf(1.f, fmaxf(0.f, value));
}

static void panel_matrix(float black, float white, float saturation, float gray, float opacity,
                         float out[3][4])
{
    float v = gray * opacity;
    float fill[4] = {v, v, v, opacity};
    float c[20];
    wm_ca_ycc_composite(white, black, saturation, fill, c);
    for (unsigned i = 0; i < 3; ++i)
        for (unsigned j = 0; j < 4; ++j)
            out[i][j] = panel_half(c[i * 5 + (j == 3 ? 4 : j)]);
}

/* DesignLibrary BackdropScalePerceptualEstimator. Estimate the visible
 * high-frequency energy left by each Gaussian at the capture Nyquist limit.
 * Clear glass always uses the half-resolution bucket. */
static float panel_capture_scale(float main_radius, float fill_radius, float face, float fill)
{
    for (float s = 0.125f; s < 0.5f; s *= 2.f) {
        constexpr float k = -0x1.3bd3cap+3f; /* -pi^2 */
        float a = expf(k * main_radius * main_radius * s * s * 0.25f);
        float b = expf(k * fill_radius * fill_radius * s * s * 0.25f);
        if ((1.f - face) * ((1.f - fill) * a + fill * b) <= 0.05f)
            return s;
    }
    return 0.5f;
}

static void resolve_glass(struct wm_glass_parameters *u, bool clear, bool dark, bool active,
                          float tint, double scale, double smallest, double largest, double spacing,
                          float q)
{
    *u = (struct wm_glass_parameters){};
    double d = largest / scale;
    double m = smallest / scale;
    float px = (float)scale;
    float size = (float)clampd((d - 64.) / 96., 0., 1.);
    float high = fmaxf(tint - 0.5f, 0.f);
    float a = 0.f, b = 0.f, c = 0.f, radius = 0.f;
    float black, white, saturation, face, gray;

    u->inner_amount = (float)(-fmin(60., (clear ? 0.65 : 0.5) * m) * scale);
    u->inner_inv_height = (float)(1. / (fmin(20., (clear ? 0.36 : 0.25) * m) * scale));
    u->smoothness = (float)spacing;
    u->highlight_enabled = active;
    float spread = (float)(80. + 10. * clampd((d - 96.) / 96., 0., 1.)) * 0x1.1df46ap-6f;
    u->highlight_spread = panel_half(wm_cosf(spread));
    u->diffuse_spread = panel_half(wm_cosf(spread * 0.65f));
    u->edge_spread = clear || (active && dark) ? panel_half(0.25881905f)
                     : active                  ? panel_half(-0.27563736f)
                                               : -0.5f;
    u->edge_amount = !active && !clear ? 0.f : 0.5f;
    u->edge_bias = !active && !clear ? -0.1875f : -0.25f;
    u->dark = dark;

    if (clear) {
        black = active ? 0.125f : (dark ? 0.05f : 0.2f);
        white = active ? 1.08f : (dark ? 0.8f : 0.95f);
        saturation = active ? 1.06f : 1.f;
        gray = 1.f;
        face = active ? 0.f : (dark ? 0.05f : 0.1f);
        radius =
            active ? fminf(1.5f * tint, 0.75f) : 5.f + 5.f * (float)clampd((d - 48.) / 72., 0., 1.);
        /* At the clear endpoint AppKit zeros the blur stops as well
         * as the radius. Inactive clear retains its own blur. */
        if (radius > 0.f) {
            a = 1.f;
            b = c = active ? 0.5f : 1.f;
        }
        u->fill_normal = 2.f * high;
        u->fill_blur_base = high > 0.f ? 8.f * px : 0.f;
        u->backdrop_scale = 0.5f;
        u->margin = active && high > 0.f ? 16.f * px : 1.f;
        u->clamp_limit = active ? 1.083f : 1.f;
    } else {
        black = dark ? (active ? 0.125f : 0.08f) : 0.4f;
        white = dark ? 1.125f : (active ? 1.03f : 0.96f);
        saturation = dark ? 1.3f : 1.2f;
        gray = dark ? 0.25f * fabsf(tint - 0.5f) : 1.f;
        face = dark ? high : (0.4f * tint + 0.2f * high);
        radius = 5.f;
        a = active ? 0.8f * size : 0.4f + 0.4f * size;
        b = active ? 0.4f * size : a;
        c = active ? 0.5f : 1.f;
        u->fill_normal = tint;
        float fill = panel_half(0.9f * (0.75f + 0.5f * fminf(tint, 0.5f)) * q);
        u->fill_lighten = dark ? 0.f : fill;
        u->fill_darken = dark ? fill : 0.f;
        u->fill_blur_base = 8.f * px;
        u->backdrop_scale = panel_capture_scale(a * radius, 8.f, face, tint);
        /* Once the shorter dimension exceeds 64 pt, the lower half of
         * the slider also changes dark glass's luma limit. */
        float reduction = 0.15f + 0.2f * fminf(tint, 0.5f);
        u->max_luma_complement =
            dark ? 0.4f + reduction * (float)clampd((d - 64.) / 40., 0., 1.) : 0.06f;
        u->clamp_limit = dark ? 1.1299f : (active ? 1.031061f : 1.f);
        u->margin = 1.f;
        if (active) {
            u->outer_amount = (float)(fmax(16., 0.25 * d) * scale);
            u->outer_inv_height = (float)(1. / (fmax(16., 0.2 * d) * scale));
            u->refraction_opacity = panel_half(0.6f * q);
            u->shadow_offset_y = -8.f * px;
            float shadow_radius = (4.f + 20.f * size) * px * q;
            u->shadow_inv_radius = 1.f / shadow_radius;
            u->shadow_opacity = 0.3f * q * panel_half((0.04f + (dark ? 0.56f : 0.36f) * size) * q);
            u->shadow_reach = 2.f * shadow_radius;
            u->ring_opacity = panel_half(0.06f * q);
            u->bleed_amount = (float)(0.35 * d * scale);
            u->bleed_opacity = panel_half((dark ? 0.8f : 0.5f) * size * q);
            u->margin = u->outer_amount;
            if (size > 0.f) {
                u->ovalization = 0.5f;
                u->bleed_blur_base = fminf(0.5f * u->bleed_amount, 80.f * px);
                u->margin = fmaxf(u->margin, u->bleed_amount);
                panel_matrix((dark ? .125f : .9f) * q, dark ? 1.f - .5f * q : 1.f,
                             dark ? 1.f : 1.f + .2f * q, 0.f, 0.f, u->bleed_cm);
            }
        }
    }
    /* macOS 27.3 materialize, sampled on CABackdropLayer. The scale
     * bucket above belongs to the current size's fully formed material.
     * Interpolate filter inputs from their individual neutral values,
     * before matrix composition, blur planning or half quantization. */
    if (q < 1.f) {
        u->inner_amount *= q;
        u->inner_inv_height /= q;
        u->outer_amount *= q;
        u->outer_inv_height /= q;
        u->bleed_amount *= q;
        u->bleed_blur_base *= q;
        u->fill_blur_base *= q;
        u->fill_normal *= q;
        u->max_luma_complement *= q;
        u->clamp_limit = 1.f + (u->clamp_limit - 1.f) * q;
        black *= q;
        white = 1.f + (white - 1.f) * q;
        saturation = 1.f + (saturation - 1.f) * q;
        face *= q;
        radius *= q;
        if (radius > 0.f) {
            a = (1.f + (a - 1.f) * q) * q;
            b = (.2f + (b - .2f) * q) * q;
            c = (.2f + (c - .2f) * q) * q;
        }
        if (!clear && active && !dark)
            u->edge_spread = panel_half(wm_cosf((75.f + 31.f * q) * 0x1.1df46ap-6f));
        else if (!clear && !active) {
            u->edge_spread = panel_half(wm_cosf((75.f + 45.f * q) * 0x1.1df46ap-6f));
            u->edge_amount = 0.5f * (1.f - q);
            u->edge_bias = -.25f + .0625f * q;
        }
    }
    panel_matrix(black, white, saturation, gray, face, u->face_cm);
    u->fill_normal = panel_half(u->fill_normal);
    u->blur_radius_base = radius * px;
    u->blur_alpha[0] = panel_half(a);
    u->blur_alpha[1] = panel_half(a - b);
    u->blur_alpha[2] = panel_half(b - c);

    u->blur_dist0 = active ? -0.5f * (float)smallest * q : 0.f;
    u->blur_dist1 = active ? -px * q : 0.f;
    /* BackdropGroup takes the minimum over the four blur opacity stops
     * and the active fill and bleed radii. When even the sharpest sample
     * is already blurred, Metal omits the full-resolution base level. */
    u->blur_min = u->blur_radius_base * fminf(a, fminf(b, c));
    if (u->fill_blur_base > 0.f)
        u->blur_min = fminf(u->blur_min, u->fill_blur_base);
    if (u->bleed_blur_base > 0.f)
        u->blur_min = fminf(u->blur_min, u->bleed_blur_base);
    u->blur_max = fmaxf(u->blur_radius_base, fmaxf(u->fill_blur_base, u->bleed_blur_base));
    /* A live Wayland backdrop can only be blended with a premultiplied
     * surface. Match the face response on the neutral axis at mid-gray. */
    float gain = (1.f - face) * (white - black);
    float lift = (1.f - face) * black + face * gray;
    float mid = lift + 0.5f * gain * (1.f - 0.5f * u->max_luma_complement);
    float opacity = fmaxf(1.f - gain * (1.f - u->max_luma_complement), fabsf(2.f * mid - 1.f));
    u->live_alpha = clamp01f(opacity);
    u->live_gray = clamp01f(mid - 0.5f * (1.f - u->live_alpha));
}

void wm_glass_resolve(struct wm_glass_parameters *u, bool clear, bool dark, bool active, float tint,
                      double scale, double smallest, double largest, double spacing)
{
    resolve_glass(u, clear, dark, active, tint, scale, smallest, largest, spacing, 1.f);
}

// SDR vibrantColorMatrix rows after the 1.2 headroom gain,
// converted to the binary16 values used in the highlight pass.
const float wm_glass_highlight_rows[2][3][4] = {
    {{1.216796875f, -0.205810546875f, -0.0206451416015625f, 0.1597900390625f},
     {-0.0611572265625f, 1.072265625f, -0.020751953125f, 0.1597900390625f},
     {-0.0611572265625f, -0.2056884765625f, 1.2578125f, 0.1597900390625f}},
    {{1.43359375f, -0.05194091796875f, -0.005107879638671875f, 0.21728515625f},
     {-0.0154266357421875f, 1.396484375f, -0.005214691162109375f, 0.21728515625f},
     {-0.0154266357421875f, -0.051727294921875f, 1.443359375f, 0.21728515625f}}};

float wm_glass_alignment(uint32_t levels, float capture_scale)
{
    float power = (float)(levels < 6u ? levels : 6u) + ceilf(wm_log2f(capture_scale));
    return power > 0.f ? (float)(1u << (unsigned)fminf(6.f, power)) : 1.f;
}

/* The last two blur distances coincide. The final ramp is identically
 * zero on Metal, leaving a lane for the bleed profile's reciprocal. */
static float optical_lod(float radius)
{
    return panel_half(log2f(radius < 2.f ? 1.f + radius * 0.5f : radius));
}

static float mip_phase(float lod)
{
    return floorf(lod * 64.f) * (1.f / 64.f);
}

/* Match a normal half operand. Keep finite extremes that do not fit
 * binary16 in float to avoid infinity times zero in the edge profile. */
static float profile_value(float x)
{
    return fabsf(x) <= 65504.f ? panel_half(x) : x;
}

void wm_glass_pack(struct wm_optical_packet *out, const struct wm_glass_parameters *u, float unit,
                   float k_tex, uint32_t width, uint32_t height)
{
    *out = (struct wm_optical_packet){};
    float (*p)[4] = out->rows;
    // Refraction profiles use rounded point operands. Other distances
    // remain in the consuming field's units (points or device pixels).
    p[0][0] = profile_value(u->inner_amount / unit);
    p[0][1] = profile_value(u->inner_inv_height * unit);
    p[0][2] = profile_value(u->outer_amount / unit);
    p[0][3] = profile_value(u->outer_inv_height * unit);
    p[1][0] = u->refraction_opacity;
    p[1][1] = u->blur_radius_base * k_tex;
    float fill_lod = optical_lod(u->fill_blur_base * k_tex);
    p[1][2] = mip_phase(optical_lod(u->bleed_blur_base * k_tex));
    p[1][3] = mip_phase(fill_lod);
    p[2][0] = profile_value(u->bleed_amount / unit);
    p[2][1] = u->bleed_opacity;
    p[2][2] = u->shadow_offset_y;
    p[2][3] = u->shadow_inv_radius;
    p[3][0] = u->shadow_opacity;
    p[3][1] = u->ring_opacity;
    p[3][2] = u->clamp_limit;
    p[3][3] = u->max_luma_complement;
    memcpy(p[4], u->face_cm, 3 * 16);
    memcpy(p[7], u->bleed_cm, 3 * 16);
    memcpy(p[10], u->blur_alpha, sizeof(u->blur_alpha));
    p[10][3] = u->bleed_amount > 0 ? profile_value(unit / u->bleed_amount) : 0.f;
    p[11][0] = u->blur_dist0;
    p[11][1] = u->blur_dist1;
    p[11][2] = u->fill_lighten;
    p[11][3] = u->fill_darken;
    p[12][0] = u->fill_normal;
    p[12][1] = u->highlight_spread;
    p[12][2] = u->diffuse_spread;
    p[12][3] = u->dark ? 1.f : 0.f;
    p[13][0] = u->live_gray;
    p[13][1] = u->live_alpha;
    if (width && height) {
        p[13][2] = 0.25f * fill_lod / (float)width;
        p[13][3] = 0.25f * fill_lod / (float)height;
    }
}

static void resolve_motion(struct wm_recipe *r, float q)
{
    const struct wm_material_input *in = &r->input;
    r->presence = q;
    r->D = fmin(in->width_points, in->height_points);
    r->pixel_length = 1. / in->backing_scale;
    struct wm_glass_parameters *u = &r->glass;
    bool clear = in->style == WM_CLEAR;
    resolve_glass(u, clear, in->dark, in->active, in->tint_amount, 1., r->D, r->D, 0., q);
    r->inner_amount = u->inner_amount;
    r->outer_amount = u->outer_amount;
    r->shadow_offset[1] = -(double)u->shadow_offset_y;
    r->shadow_radius = 0.5 * (double)u->shadow_reach;
    r->shadow_opacity = u->shadow_opacity / (0.3f * q);
    r->bleed_opacity = u->bleed_opacity;
    r->bleed_blur = 2. * (double)u->bleed_blur_base;
    r->blur_radius = 2. * (double)fmaxf(u->blur_radius_base, u->fill_blur_base);
    r->key_height = r->fill_height = 1.;
    r->spread = (80. + 10. * clampd((r->D - 96.) / 96., 0., 1.)) * (0x1.921fb54442d18p+1 / 180.);
    double shadow = r->shadow_radius * shadow_extent(r->shadow_opacity);
    /* CASDFOutputEffect.maximum includes both the ordinary shadow and
     * the animated ring's stroke plus blur radius. */
    double ring = clear || !in->active ? 0. : (1. + 8. * q) * shadow_extent(.06f * q);
    double margin = u->margin == 1.f ? r->pixel_length : (double)u->margin;
    r->plan = (struct wm_plan_parameters){
        .backdrop_scale = u->backdrop_scale,
        .margin = margin * q + 2.,
        .blur_min = u->blur_min,
        .blur_max = u->blur_max,
        .output_minimum = -10000.,
        .output_maximum = fmax(1. + r->pixel_length * q, fmax(shadow, ring)),
        .ovalization = u->ovalization,
        .smoothness = 8.,
        .highlight_pad = 9.,
        .highlight_maximum = 8.,
        .shadow_grow = u->shadow_reach,
        .shadow_offset = {0, r->shadow_offset[1]},
        .maximum_refraction = fmax(fabs(r->inner_amount), margin),
        .face_opacity = 1.,
        .highlight_opacity = in->active ? q : 0.,
        .tint_group_opacity = 1.,
        .has_backdrop = true,
        .has_highlight = in->active,
        .has_tint = in->tint.present,
        .tint_effect_offset = !in->dark ? -r->pixel_length * q : 0.,
        .tint_mask_pad = 9. + (!in->dark ? r->pixel_length * q : 0.),
        .tint_mask_maximum = INFINITY,
        .tint_gradient_pad = 18.,
        .tint_gradient_maximum = INFINITY,
        .tint_distances = {-1, 0, 10},
    };
}

bool wm_recipe_update(struct wm_recipe *r, const struct wm_material_input *in)
{
    if (!r || !in || in->style > WM_CLEAR || !isfinite(in->width_points) ||
        !isfinite(in->height_points) || in->width_points <= 0 || in->height_points <= 0 ||
        !isfinite(in->backing_scale) || in->backing_scale <= 0 || !isfinite(in->tint_amount) ||
        in->tint_amount < 0.f || in->tint_amount > 1.f)
        return false;
    *r = (struct wm_recipe){};
    r->input = *in;
    resolve_motion(r, 1.f);
    /* The resting AppKit control's foreground VCM has zero alpha. */
    identity(r->face_matrix);
    r->face_matrix[18] = 0.f;
    if (in->tint.present)
        wm_tint_matrix(in->tint.srgb, in->dark && in->style == WM_REGULAR, in->active, 1,
                       r->tint_matrix);
    return true;
}

struct wm_recipe *wm_recipe_create(const struct wm_material_input *in)
{
    struct wm_recipe *r = malloc(sizeof *r);
    if (r && !wm_recipe_update(r, in)) {
        free(r);
        r = nullptr;
    }
    return r;
}
void wm_recipe_destroy(struct wm_recipe *r)
{
    free(r);
}

/* Retained for the 26.6.1 archived plan verifier. Production panels and
 * wallpaper transitions both use wm_glass_resolve above. */
void wm_recipe_eval_panel(struct wm_recipe *r, uint8_t style, bool dark, bool active,
                          double backing_scale, double md, double mdla, double smoothness)
{
    *r = (struct wm_recipe){.presence = 1.f};
    r->input = (struct wm_material_input){
        .style = style ? WM_CLEAR : WM_REGULAR,
        .dark = dark,
        .active = active,
        .width_points = mdla,
        .height_points = mdla,
        .backing_scale = backing_scale,
    };
    r->spec = wm_specs[style * 2u + (dark ? 1u : 0u)];
    r->D = mdla;
    r->pixel_length = 1.0 / backing_scale;

    if (!active && style == WM_REGULAR) {
        r->spec.shadow.opacity.out[0] = r->spec.shadow.opacity.out[1] = 0.0;
        r->spec.refraction.outer_height = r->spec.refraction.outer_amount = 0.0;
        r->spec.refraction.outer_opacity = 0.f;
        r->spec.bleed.opacity.out[0] = r->spec.bleed.opacity.out[1] = 0.0;
        for (unsigned i = 0; i < 5; ++i) {
            r->spec.blur.distances[i] = 0.0;
            r->spec.blur.distance_kinds[i] = 0;
            r->spec.blur.opacities[i] = 1.f;
        }
        r->spec.blur.radius.out[0] = 2.0;
        r->spec.blur.radius.out[1] = 4.0;
        if (!dark)
            r->spec.face.ycc.white = 0.95f;
        r->spec.face.ycc.fill[0][3] = 0.35f;
    }

    const struct wm_spec *s = &r->spec;
    double D = mdla;
    memcpy(r->shadow_offset, s->shadow.offset, 16);
    double sa = s->shadow.amount * D;
    r->shadow_amount = isnan(sa) ? 75.0 : fmin(sa, 75.0);
    r->shadow_height = s->shadow.height * D;
    r->shadow_blur = s->shadow.blur_radius;
    r->shadow_radius = s->shadow.radius;
    r->shadow_opacity = mapf(&s->shadow.opacity, D);
    r->shadow_vibrancy = mapd(&s->shadow.vibrancy, D);
    double b = mapd(&s->blur.radius, D);
    r->blur_radius = b + b;
    for (unsigned i = 0; i < 5; ++i) {
        uint32_t kind = s->blur.distance_kinds[i];
        r->blur_distances[i] = kind == 0   ? s->blur.distances[i]
                               : kind == 1 ? md * s->blur.distances[i]
                                           : D * s->blur.distances[i];
        r->blur_opacities[i] = s->blur.opacities[i];
    }
    r->inner_height = clampd(s->refraction.inner_height * md, s->refraction.inner_height_range[0],
                             s->refraction.inner_height_range[1]);
    r->inner_amount = clampd(s->refraction.inner_amount * md, s->refraction.inner_amount_range[0],
                             s->refraction.inner_amount_range[1]);
    r->outer_height = s->refraction.outer_height * D;
    r->outer_amount = D * s->refraction.outer_amount;
    r->refraction_distances[0] = -1.0;
    r->refraction_distances[1] = r->pixel_length + -1.0;
    r->refraction_opacity = s->refraction.outer_opacity;
    r->bleed_amount = s->bleed.amount * D;
    r->bleed_height = s->bleed.height * D;
    r->bleed_blur = fmin(s->bleed.blur_radius * D, s->bleed.maximum_blur);
    r->bleed_opacity = mapf(&s->bleed.opacity, D);

    const struct wm_map sdr = {.in = {48.0, 160.0}, .out = {0x1.47ae14p-4, 0x1.eb851ep-3}};
    r->sdr_shadow = mapf(&sdr, D);

    if (D <= 64.0) {
        float lum = dark ? 0.f : 1.f;
        float bo = -0.15f;
        float wo = 0.45f;
        float mw = dark ? 0.9f : 1.03f;
        if (!active) {
            float d = dark ? 0.05f : -0.05f;
            bo += d;
            wo += d;
            mw = dark ? 0.9f : 0.97f;
        }
        float b1 = lum + bo;
        float w1 = lum + wo;
        r->spec.face.ycc.black = b1 <= 0.1f ? 0.1f : b1;
        r->spec.face.ycc.white = mw < w1 ? mw : w1;
        if (r->spec.face.ycc.mask & 1u)
            r->spec.face.ycc.fill[0][3] = 0.25f;
        if (r->spec.shadow.ycc.mask & 1u)
            r->spec.shadow.ycc.fill[0][3] = dark ? 0.3f : 0.05f;
    }

    if (!active && style == WM_CLEAR) {
        r->shadow_opacity = 0.f;
        r->outer_height = r->outer_amount = 0.0;
        r->refraction_opacity = 0.f;
        r->bleed_opacity = 0.f;
        for (unsigned i = 0; i < 5; ++i) {
            r->blur_distances[i] = 0.0;
            r->blur_opacities[i] = 1.f;
        }
        const struct wm_map clear_inact = {.in = {48.0, 120.0}, .out = {5.0, 10.0}};
        double cb = mapd(&clear_inact, D);
        r->blur_radius = cb + cb;
        r->spec.face.ycc = (struct wm_ycc){
            .black = dark ? 0.05f : 0.2f,
            .white = dark ? 0.8f : 0.95f,
            .saturation = 1.f,
            .fill = {{1.f, 1.f, 1.f, dark ? 0.05f : 0.1f}},
            .mask = 1u,
        };
        r->spec.highlight.key_opacity = r->spec.highlight.fill_opacity = 0.f;
        r->sdr_shadow = 0.f;
    }

    if (style == WM_CLEAR) {
        r->shadow_opacity = 0.f;
        r->bleed_amount = 0.0;
        r->bleed_height = 0.0;
        r->shadow_vibrancy = 0.0;
    }
    if (r->shadow_opacity == 0.f) {
        r->shadow_blur *= 0.0;
        r->shadow_radius *= 0.0;
    }
    if (r->bleed_height == 0.0 || r->bleed_amount == 0.0 || r->bleed_opacity == 0.f) {
        r->shadow_vibrancy *= 0.0;
        r->bleed_blur *= 0.0;
        r->bleed_opacity *= 0.f;
    }
    if (r->shadow_vibrancy == 0.0)
        r->shadow_blur = 0.0;
    if (r->blur_radius == 0.0 || r->spec.blur.opacity == 0.f) {
        r->blur_radius *= 0.0;
        r->spec.blur.opacity *= 0.f;
    }
    adjust_blur(r);

    if (!active && style == WM_REGULAR) {
        r->spec.highlight.key_opacity = 0.f;
        r->spec.highlight.fill_opacity = 0.f;
        r->sdr_shadow = 0.f;
    }

    r->inner_amount = isnan(r->inner_amount) ? 0.0 : fmin(r->inner_amount, 0.0);

    r->key_height = iom(&r->spec.highlight.key_height, D);
    r->fill_height = iom(&r->spec.highlight.fill_height, D);
    r->spread = iom(&r->spec.highlight.spread, D);
    ycc_matrix(&r->spec.highlight.key_ycc, r->highlight_matrix);
    float light = dark ? wm_srgb_encode(wm_float(0x3f800002)) : 0.f, inv = 1.f - light;
    wm_ycc_adjust(1, light * 0.95f + inv * 0.f, light + inv * 0.1f, 1.f, r->face_matrix);
    r->face_matrix[18] = 0.f;

    r->plan.backdrop_scale = r->spec.backdrop_scale;
    r->plan.smoothness = smoothness;
    r->plan.ovalization = r->bleed_opacity > 0.f ? 0.5 : 0.0;
    r->plan.has_backdrop = true;
    r->plan.has_highlight = true;
    r->plan.face_opacity = 1.0;
    r->plan.highlight_opacity = fabsf(r->spec.highlight.key_opacity) < 0.00034526698f ? 0.0 : 1.0;
    r->plan.shadow_grow = (double)(float)(2.0 * r->shadow_radius);
    memcpy(r->plan.shadow_offset, r->shadow_offset, 16);
    r->plan.maximum_refraction = fmax(fmax(fabs(r->bleed_amount), fabs(r->inner_amount)),
                                      fmax(fabs(r->outer_amount), fabs(r->shadow_amount)));

    float sh = r->shadow_opacity > 0.f ? (float)(r->shadow_blur * 0.5) : 0.f;
    float bl = r->bleed_opacity > 0.f ? (float)(r->bleed_blur * 0.5) : 0.f;
    float br = (float)(r->blur_radius * 0.5);
    float blur_op = r->spec.blur.opacity;
    float bo0 = r->blur_opacities[0] * blur_op;
    float bo2 = r->blur_opacities[2] * blur_op;
    float bo3 = r->blur_opacities[3] * blur_op;
    float bo4 = r->blur_opacities[4] * blur_op;
    r->plan.blur_max = fmaxf(fmaxf(sh, bl), br);
    bool uniform = !(r->shadow_opacity > 0.f || r->bleed_opacity > 0.f || bo0 != 1.f ||
                     bo2 != 1.f || bo3 != 1.f || bo4 != 1.f);
    r->plan.blur_min = uniform ? br : fminf(fminf(sh, bl), bo3);
    ranges(r);
}

static void pack_matrix(const float m[20], float clamp, float gamma, uint8_t out[48])
{
    uint16_t words[24] = {0};
    for (unsigned j = 0; j < 5; j++)
        for (unsigned i = 0; i < 4; i++)
            words[4 * j + i] = wm_half(m[5 * i + j]);
    words[20] = wm_half(clamp != 0 ? wm_powf(clamp, 1.f / gamma) : 0);
    memcpy(out, words, 48);
}
static double timing(const double cp[4], double x, double eps)
{
    double d4 = cp[0] * 3, dx = cp[2] - cp[0], d5 = fma(dx, 3, -d4), d6 = fma(-dx, 3, 1),
           d16 = d6 * 3, d17 = d5 + d5, t = x;
    bool done = false;
    for (unsigned i = 0; i < 8; i++) {
        double v = fma(fma(fma(t, d6, d5), t, d4), t, -x);
        if (fabs(v) < eps) {
            done = true;
            break;
        }
        double d = fma(fma(d16, t, d17), t, d4);
        if (fabs(d) < 1e-6)
            break;
        t -= v / d;
    }
    if (!done) {
        if (x < 0)
            t = 0;
        else if (x > 1)
            t = 1;
        else {
            double lo = 0, hi = 1;
            t = x;
            for (unsigned i = 0; i < 1024; i++) {
                double v = fma(fma(fma(t, d6, d5), t, d4), t, -x);
                if (fabs(v) < eps)
                    break;
                if (v < 0)
                    lo = t;
                else
                    hi = t;
                t = fma(hi - lo, .5, lo);
                if (!(lo < hi))
                    break;
            }
        }
    }
    double dy = cp[3] - cp[1], e1 = fma(dy, 3, -1), e2 = cp[1] * 3, e0 = fma(dy, 3, -e2);
    e0 = fma(-t, e1, e0);
    e0 = fma(e0, t, e2);
    return e0 * t;
}
static void tint_ramp(uint8_t bytes[2048])
{
    const float locations[3] = {-1, 0, 10};
    const double cps[2][4] = {
        {0, 0, 1, 1}, {(double)0.60938f, (double)0.00663f, (double)0.47124f, (double)0.99115f}};
    float step = (locations[2] - locations[0]) / 256.f,
          x = (float)fma((double)step, .5, (double)locations[0]), end = locations[0], start = end,
          inv = INFINITY;
    unsigned k = 0, i0 = 0, i1 = 0, curve = 0, next = 0;
    for (unsigned i = 0; i < 256; i++) {
        while (!(x < end)) {
            i0 = i1;
            k++;
            float ne = 2;
            unsigned nxt;
            if (k >= 3) {
                end = 2;
                nxt = next;
                i1 = i0;
            } else {
                ne = locations[k];
                float seg = ne - end;
                i1 = i0 + 1;
                nxt = next + 1;
                inv = 1.f / seg;
            }
            curve = next;
            start = end;
            next = nxt;
            end = ne;
        }
        float alpha;
        if (!(end > start))
            alpha = i0 == 2 ? 0 : 1;
        else {
            float t = inv * (x - start);
            t = (float)timing(cps[curve], t, 1e-5);
            float a0 = i0 == 2 ? 0 : 1, a1 = i1 == 2 ? 0 : 1;
            alpha = fmaf(a1 - a0, t, a0);
        }
        uint16_t h = wm_half(alpha);
        for (unsigned c = 0; c < 4; c++)
            memcpy(bytes + (i * 4 + c) * 2, &h, 2);
        x += step;
    }
}
bool wm_recipe_pack_glass(const struct wm_recipe *r, const struct wm_render_domain *d,
                          struct wm_glass_packet *glass, uint32_t *texture_function)
{
    if (glass)
        *glass = (struct wm_glass_packet){};
    if (texture_function)
        *texture_function = 0;
    if (!r || !d || !glass || !texture_function || !d->source_width || !d->source_height ||
        !(d->source_scale > 0.) || !isfinite(d->source_scale) || !(d->gamma > 0.))
        return false;

    const struct wm_glass_parameters *u = &r->glass;
    const double *m = d->transform;
    double scale = d->source_scale;
    float texels = (float)(scale * fmax(hypot(m[0], m[1]), hypot(m[2], m[3])));
    if (!isfinite(texels))
        return false;
    wm_glass_pack(&glass->optics, u, 1.f, texels * 1.6f, d->source_width, d->source_height);
    glass->view = (struct wm_glass_view){
        .displacement = {(float)(m[0] * scale / d->source_width),
                         (float)(m[2] * scale / d->source_width),
                         (float)(m[1] * scale / d->source_height),
                         (float)(m[3] * scale / d->source_height)},
        .shadow_offset = {0, u->shadow_offset_y},
        .pixel_length = (float)r->pixel_length,
        .edge = {u->edge_spread, u->edge_amount, u->edge_bias, 0},
    };
    *texture_function = u->bleed_opacity > 0.f ? 0x45 : 0x47;
    return true;
}

static void pack_effects(const struct wm_recipe *r, const struct wm_render_domain *d,
                         struct wm_shader_packet *o)
{
    float hl[20] = {};
    for (unsigned i = 0; i < 3; ++i)
        for (unsigned j = 0; j < 4; ++j)
            hl[i * 5u + (j == 3u ? 4u : j)] = wm_glass_highlight_rows[r->input.style][i][j];
    float q = r->presence;
    if (q < 1.f && r->input.style == WM_CLEAR) {
        /* The highlight on clear glass starts at the regular material's
         * vibrant color matrix. Interpolate the YCC levels before division. */
        float black = .125f + .025f * q;
        float gain = 1.f / (.85f - .10f * q);
        wm_ycc_adjust(1, black * gain, (.9f + .2f * q) * gain, gain, hl);
        float headroom = wm_powf(1.2f, 1.f / (float)d->gamma);
        for (unsigned i = 0; i < 15; ++i)
            hl[i] = roundf(hl[i] * 10000.f) * .0001f * headroom;
    }
    hl[18] = 1.f;
    pack_matrix(hl, 1.2f, (float)d->gamma, o->highlight_vcm);
    if (r->input.tint.present) {
        uint16_t offset = wm_half((float)r->plan.tint_effect_offset);
        memcpy(o->tint_mask_fill, &offset, sizeof offset);
        float tint[20];
        memcpy(tint, r->tint_matrix, sizeof tint);
        tint[18] *= q * q;
        pack_matrix(tint, 0, (float)d->gamma, o->tint_vcm);
    }
    double angle = 0., height = 1., spread = r->spread;
    float opacity = (float)r->plan.highlight_opacity;
    if (d->global_light) {
        angle = d->light_angle - 0x1.921fb54442d18p+0;
        if (!isnan(d->light_opacity))
            opacity *= (float)clampd(d->light_opacity, 0., 1.);
        if (!isnan(d->light_height))
            height = d->light_height;
        if (!isnan(d->light_spread))
            spread = d->light_spread;
    }
    float sn, cs;
    wm_sincosf((float)angle, &sn, &cs);
    /* The two directions are antipodal. Their sharp and diffuse lobes share
     * a direction, so the second row can carry the diffuse spread and tone. */
    float effect[20] = {(float)height,
                        wm_cosf((float)spread),
                        sn,
                        -cs,
                        (float)(height * 8. * q),
                        wm_cosf((float)(spread * .65 * q)),
                        2.f / (.15f * q) - 2.f,
                        .75f,
                        0,
                        0,
                        0,
                        0};
    for (unsigned i = 12; i < 20; ++i)
        effect[i] = opacity;
    for (unsigned i = 0; i < 20; ++i) {
        uint16_t v = wm_half(effect[i]);
        memcpy(o->key_fill + 2 * i, &v, 2);
    }
}

bool wm_recipe_motion(struct wm_recipe *r, double diameter, float q, struct wm_shader_packet *o)
{
    if (!r || !o || !(diameter > 0.) || !isfinite(diameter) || !(q > 0.f && q <= 1.f))
        return false;
    if (r->D == diameter && r->presence == q)
        return true;
    r->input.width_points = r->input.height_points = diameter;
    resolve_motion(r, q);
    o->plan = r->plan;
    const struct wm_render_domain domain = {.gamma = 2.2};
    pack_effects(r, &domain, o);
    return true;
}

bool wm_recipe_pack(const struct wm_recipe *r, const struct wm_render_domain *d,
                    struct wm_shader_packet *o)
{
    if (!r || !d || !o || !d->source_width || !d->source_height || d->source_scale <= 0 ||
        d->gamma <= 0)
        return false;
    memset(o, 0, sizeof *o);
    o->plan = r->plan;
    if (!wm_recipe_pack_glass(r, d, &o->glass, &o->glass_texture_function))
        return false;
    pack_matrix(r->face_matrix, 0, (float)d->gamma, o->face_vcm);
    pack_effects(r, d, o);
    float grad[4] = {0, -1, 10, -1.f / 11.f};
    memcpy(o->tint_gradient, grad, 16);
    for (unsigned i = 0; i < 4; i++) {
        uint16_t one = 0x3c00;
        memcpy(o->tint_gradient + 16 + 2 * i, &one, 2);
        memcpy(o->tint_mask_fill + 8 + 2 * i, &one, 2);
    }
    tint_ramp(o->tint_ramp_rgba16f);
    return true;
}
