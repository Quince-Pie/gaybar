#include "plan_build.h"
#include "material/geometry.h"
#include "material/material_internal.h"
#include "material/material_math.h"
#include "raster.h"

#include <errno.h>
#include <float.h>
#include <limits.h>
#include <math.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>

double apple_log(double);

enum draw_stage : uint8_t {
    STAGE_CAPTURE = 0,
    STAGE_SDF = 1,
    STAGE_KEY = 2,
    STAGE_FINAL = 3,
};

struct gb_glass_build_draw {
    enum draw_stage stage;
    enum gb_glass_shader shader;
    uint32_t vert_count, idx_count;
    uint8_t *verts;
    uint16_t *indices;
    float vbuf2[16];
    float vbuf3[8];
    uint8_t fbuf1[264];
    uint32_t fbuf1_len;
    float viewport[6];
    int32_t scissor[4];
};

static double clampd(double x, double a, double b)
{
    x = x >= a ? x : a;
    return x > b ? b : x;
}

static float clamp01f(float x)
{
    x = x > 1.f ? 1.f : x;
    return x < 0.f ? 0.f : x;
}

static double gaussian_expansion(double o)
{
    if (o >= 0.505)
        return fma(o, 0.10101010101010102, 1.598989898989899);
    if (o <= 0.005)
        return 0.0;
    double t = o + -0.005;
    t = t < 0.0 ? 0.0 : t;
    if (t + t == 0.0 || isnan(t))
        return 0.0;
    double ln = apple_log(t + t);
    double r = fma(ln, 0.3, 1.65);
    return isfinite(ln) ? (r < 0.0 ? 0.0 : r) : 0.0;
}

static bool rect_empty(const double r[4])
{
    return !(r[2] > 0.0 && r[3] > 0.0);
}

static bool rect_bounded(const double r[4])
{
    return fmax(r[2], r[3]) < DBL_MAX;
}

static void rect_union(const double a[4], const double b[4], double out[4])
{
    if (rect_empty(a)) {
        memcpy(out, b, 32);
        return;
    }
    if (rect_empty(b)) {
        memcpy(out, a, 32);
        return;
    }
    double x0 = fmin(a[0], b[0]), y0 = fmin(a[1], b[1]);
    double x1 = fmax(a[0] + a[2], b[0] + b[2]), y1 = fmax(a[1] + a[3], b[1] + b[3]);
    double res[4] = {x0, y0, x1 - x0, y1 - y0};
    memcpy(out, res, 32);
}

static void rect_intersect(const double a[4], const double b[4], double out[4])
{
    double x0 = fmax(a[0], b[0]), y0 = fmax(a[1], b[1]);
    double x1 = fmin(a[0] + a[2], b[0] + b[2]), y1 = fmin(a[1] + a[3], b[1] + b[3]);
    double res[4] = {x0, y0, (x1 > x0 && y1 > y0) ? x1 - x0 : 0.0,
                     (x1 > x0 && y1 > y0) ? y1 - y0 : 0.0};
    memcpy(out, res, 32);
}

static void round_out(const double r[4], double out[4])
{
    double x0 = floor(r[0]), y0 = floor(r[1]);
    double res[4] = {x0, y0, ceil(r[0] + r[2]) - x0, ceil(r[1] + r[3]) - y0};
    memcpy(out, res, 32);
}

static void aa_round_d(const double r[4], bool antialias, double out[4])
{
    if (rect_empty(r)) {
        memset(out, 0, 32);
        return;
    }
    double I[4];
    round_out(r, I);
    if (antialias && (I[0] != r[0] || I[1] != r[1] || I[2] != r[2] || I[3] != r[3])) {
        I[0] -= 1.0;
        I[1] -= 1.0;
        I[2] += 2.0;
        I[3] += 2.0;
    }
    memcpy(out, I, 32);
}

static void glass_dod_eval(const struct wm_recipe *r, const double R[4], const double G_in[4],
                           double out[4])
{
    double x = R[0], y = R[1], w = R[2], h = R[3];
    bool live = rect_bounded(R) && fmin(w, h) > 0.0;
    double e = gaussian_expansion(r->shadow_opacity) * r->shadow_radius;
    double S1[4] = {x, y, w, h};
    if (live) {
        double d = -e;
        S1[0] = x + d;
        S1[1] = y + d;
        S1[2] = fma(e, 2.0, w);
        S1[3] = fma(e, 2.0, h);
        if (fmin(S1[2], S1[3]) <= 0.0)
            S1[2] = S1[3] = 0.0;
    }
    double two_blur = r->blur_radius;
    double bleed_r = r->bleed_opacity > 0.f ? r->bleed_blur * 0.5 : 0.0;
    double k = bleed_r < two_blur ? two_blur : bleed_r;
    double Rb[4] = {x, y, w, h};
    if (live) {
        double t = k * -2.8;
        Rb[0] = x + t;
        Rb[1] = y + t;
        Rb[2] = fma(k, 5.6, w);
        Rb[3] = fma(k, 5.6, h);
        if (Rb[2] <= 0.0 || Rb[3] <= 0.0)
            Rb[2] = Rb[3] = 0.0;
    }
    double S1_off[4] = {S1[0] + r->shadow_offset[0], S1[1] + r->shadow_offset[1], S1[2], S1[3]};
    double U[4];
    rect_union(Rb, S1_off, U);
    double G[4];
    memcpy(G, G_in, 32);
    if (r->shadow_vibrancy == 0.0) {
        double d0 = e - r->outer_amount;
        double d3 = d0 < 0.0 ? 0.0 : d0;
        double Gp[4];
        memcpy(Gp, G, 32);
        if (rect_bounded(G) && fmin(G[2], G[3]) > 0.0) {
            double dn = -(double)(float)d3;
            Gp[0] = G[0] + dn;
            Gp[1] = G[1] + dn;
            Gp[2] = G[2] - (dn + dn);
            Gp[3] = fma(dn, -2.0, G[3]);
            if (fmin(Gp[2], Gp[3]) <= 0.0)
                Gp[2] = Gp[3] = 0.0;
        }
        double Gp_off[4] = {Gp[0] + r->shadow_offset[0], Gp[1] + r->shadow_offset[1], Gp[2], Gp[3]};
        rect_union(G, Gp_off, G);
    }
    if (rect_empty(U)) {
        memcpy(out, U, 32);
    } else if (rect_empty(G)) {
        out[0] = U[0];
        out[1] = U[1];
        out[2] = out[3] = 0.0;
    } else {
        rect_intersect(U, G, out);
    }
}

static void glass_roi_eval(const struct wm_recipe *r, const double R[4], double out[4])
{
    double x = R[0], y = R[1], w = R[2], h = R[3];
    bool live = rect_bounded(R) && fmin(w, h) > 0.0;
    double A[4] = {x, y, w, h};
    if (live) {
        double e = -(r->shadow_radius * gaussian_expansion(r->shadow_opacity));
        A[0] = x + e;
        A[1] = y + e;
        A[2] = w - (e + e);
        A[3] = fma(e, -2.0, h);
        if (fmin(A[2], A[3]) <= 0.0)
            A[2] = A[3] = 0.0;
    }
    double m = r->plan.maximum_refraction;
    double Bm[4] = {x, y, w, h};
    if (live) {
        Bm[0] = x - m;
        Bm[1] = y - m;
        Bm[2] = fma(m, 2.0, w);
        Bm[3] = fma(m, 2.0, h);
        if (fmin(Bm[2], Bm[3]) <= 0.0)
            Bm[2] = Bm[3] = 0.0;
    }
    double two_blur = r->blur_radius;
    double bleed_r = r->bleed_opacity > 0.f ? r->bleed_blur * 0.5 : 0.0;
    double k = bleed_r < two_blur ? two_blur : bleed_r;
    double Rp[4] = {x, y, w, h};
    if (live) {
        Rp[0] = x + k * -2.8;
        Rp[1] = y + k * -2.8;
        Rp[2] = fma(k, 5.6, w);
        Rp[3] = fma(k, 5.6, h);
        if (Rp[2] <= 0.0 || Rp[3] <= 0.0)
            Rp[2] = Rp[3] = 0.0;
    }
    double A_off[4] = {A[0] - r->shadow_offset[0], A[1] - r->shadow_offset[1], A[2], A[3]};
    double U[4];
    rect_union(Rp, A_off, U);
    rect_union(U, Bm, U);
    if (r->shadow_vibrancy == 0.0) {
        if (rect_bounded(U) && fmin(U[2], U[3]) > 0.0) {
            U[0] -= 1.0;
            U[1] -= 1.0;
            U[2] += 2.0;
            U[3] += 2.0;
            if (U[2] <= 0.0 || U[3] <= 0.0)
                U[2] = U[3] = 0.0;
        }
        if (rect_bounded(U) && fmin(U[2], U[3]) > 0.0)
            round_out(U, U);
    }
    memcpy(out, U, 32);
}

static void proj_matrix(int32_t ox, int32_t oy, uint32_t w, uint32_t h, float out[16])
{
    memset(out, 0, 64);
    float l = (float)ox, r = (float)(ox + (int64_t)w);
    float t = (float)oy, b = (float)(oy + (int64_t)h);
    float ix = 1.f / (r - l);
    float iy = 1.f / (b - t);
    out[0] = ix + ix;
    out[5] = iy * -2.f;
    out[12] = -((r + l) * ix);
    out[13] = (b + t) * iy;
    out[15] = 1.f;
}

static void fill_color_premul(const struct wm_ycc *y, float out[4])
{
    memset(out, 0, 16);
    if (!(y->mask & 1u))
        return;
    float a = y->fill[0][3];
    for (unsigned i = 0; i < 3; ++i)
        out[i] = wm_srgb_encode(y->fill[0][i]) * a;
    out[3] = a;
}

static void composite_ycc_half(const struct wm_ycc *y, const float fill[4], uint8_t out[24])
{
    float c[20];
    wm_ca_ycc_composite(y->white, y->black, y->saturation, fill, c);
    unsigned n = 0;
    for (unsigned i = 0; i < 3; ++i)
        for (unsigned j = 0; j < 4; ++j) {
            uint16_t h = wm_half(c[i * 5 + (j == 3 ? 4 : j)]);
            memcpy(out + 2 * n++, &h, 2);
        }
}

static void pack_vcm_blend(const float m[20], float clamp_val, uint8_t out[48])
{
    uint16_t words[24] = {};
    for (unsigned j = 0; j < 5; ++j)
        for (unsigned i = 0; i < 4; ++i)
            words[4 * j + i] = wm_half(m[5 * i + j]);
    words[20] = wm_half(clamp_val != 0.f ? wm_powf(clamp_val, 1.f / 2.2f) : 0.f);
    memcpy(out, words, 48);
}

static void pack_kfh_params(const struct wm_recipe *r, uint8_t out[40])
{
    double ka = r->spec.highlight.key_offset + (-0x1.921fb54442d18p-1);
    double fa = r->spec.highlight.fill_offset + (0x1.921fb54442d18p+1 + -0x1.921fb54442d18p-1);
    float sk, ck, sf, cf;
    wm_sincosf((float)ka, &sk, &ck);
    wm_sincosf((float)fa, &sf, &cf);
    float amt_inv = (float)(1.0 / (double)(float)r->spec.highlight.amount - 2.0);
    float effect[20] = {
        (float)r->key_height,
        wm_cosf((float)r->spread),
        amt_inv,
        sk,
        -ck,
        (float)r->fill_height,
        wm_cosf((float)r->spread),
        amt_inv,
        sf,
        -cf,
        (float)r->spec.highlight.curvature,
        0.f,
    };
    for (unsigned i = 0; i < 4; ++i) {
        effect[12 + i] = r->spec.highlight.key_opacity * (i == 3 ? 1.f : 1.f);
        effect[16 + i] = r->spec.highlight.fill_opacity * (i == 3 ? 1.f : 1.f);
    }
    for (unsigned i = 0; i < 20; ++i) {
        uint16_t v = wm_half(effect[i]);
        memcpy(out + 2 * i, &v, 2);
    }
}

static void pack_glass_lph(const struct wm_recipe *r, double source_scale,
                           const uint32_t source_size[2], bool sdf, const uint32_t sdf_tex_size[2],
                           uint8_t glass_lph[216], enum gb_glass_shader *shader_out)
{
    float sc = (float)source_scale;
    float mf[4] = {1.f, 0.f, 0.f, 1.f};
    float f[20];
    for (unsigned i = 0; i < 4; ++i)
        f[i] =
            (mf[i] * sc / (float)(i < 2 ? source_size[0] : source_size[1])) + mf[(i + 2) % 4] * 0.f;
    float k = sc * 1.6f;
    f[4] = (float)r->inner_amount;
    f[5] = (float)(1.0 / r->inner_height);
    f[6] = (float)r->outer_amount;
    f[7] = (float)(1.0 / r->outer_height);
    f[8] = (float)r->refraction_distances[0];
    f[9] = (float)r->refraction_distances[1];
    f[10] = (float)(r->blur_radius * 0.5) * k;
    f[11] = (float)(r->bleed_opacity > 0.f ? r->bleed_blur * 0.5 : 0.0) * k;
    f[12] = (float)r->bleed_amount;
    f[13] = (float)(1.0 / r->bleed_height);
    f[14] = (float)r->shadow_amount;
    f[15] = (float)(1.0 / r->shadow_height);
    if (sdf) {
        f[16] = -(float)r->shadow_offset[0];
        f[17] = -(float)r->shadow_offset[1];
    } else {
        float tx = (float)fma(1.0, r->shadow_offset[0], r->shadow_offset[1] * 0.0);
        float ty = (float)fma(1.0, r->shadow_offset[1], r->shadow_offset[0] * 0.0);
        f[16] = (tx * -1.f) / (float)sdf_tex_size[0];
        f[17] = (ty * -1.f) / (float)sdf_tex_size[1];
    }
    f[18] = k * (float)(r->shadow_opacity > 0.f ? r->shadow_blur * 0.5 : 0.0);
    f[19] = (float)(1.0 / r->shadow_radius);
    memcpy(glass_lph, f, 80);

    float face[4], bleed[4], shadow[4];
    fill_color_premul(&r->spec.face.ycc, face);
    fill_color_premul(&r->spec.bleed.ycc, bleed);
    fill_color_premul(&r->spec.shadow.ycc, shadow);
    /* SDR headroom = 1.0, maxHeadroom = 1.2 (or 0 when inactive) -> t = 0.0f */
    if (r->sdr_shadow > 0.f)
        shadow[3] += r->sdr_shadow;
    composite_ycc_half(&r->spec.face.ycc, face, glass_lph + 80);
    composite_ycc_half(&r->spec.bleed.ycc, bleed, glass_lph + 104);
    composite_ycc_half(&r->spec.shadow.ycc, shadow, glass_lph + 128);
    float extra[2] = {(float)r->shadow_vibrancy, shadow[3]};
    memcpy(glass_lph + 152, extra, 8);

    float blur_op = r->spec.blur.opacity;
    float bo[4] = {
        r->blur_opacities[0] * blur_op,
        r->blur_opacities[1] * blur_op,
        r->blur_opacities[2] * blur_op,
        r->blur_opacities[3] * blur_op,
    };
    float w_white = r->spec.face.ycc.white;
    float dec = wm_srgb_decode(fabsf(w_white));
    if (!(w_white > 0.f))
        dec = -dec;
    float input_clamp = dec >= 1.f ? dec : 1.f;
    bool sdr_enabled =
        r->sdr_shadow != 0.f && (r->pixel_length * -2.0 != 0.0 || -r->pixel_length != 0.0);
    float complex_refr =
        (f[6] != 0.f || f[4] != 0.f || bo[0] != bo[1] || bo[1] != bo[2] || bo[2] != bo[3]) ? 1.f
                                                                                           : 0.f;
    float h[28] = {
        bo[0],
        bo[0] - bo[1],
        bo[1] - bo[2],
        bo[2] - bo[3],
        (float)r->blur_distances[0],
        (float)r->blur_distances[1],
        (float)r->blur_distances[2],
        (float)r->blur_distances[3],
        1.f,
        0.f,
        clamp01f(r->bleed_opacity),
        clamp01f(r->spec.face.opacity),
        r->spec.bleed.darken ? 1.f : -1.f,
        r->spec.bleed.darken ? 0.f : 1.f,
        0.f,
        clamp01f(r->shadow_opacity),
        r->refraction_opacity,
        sdr_enabled ? 1.f : 0.f,
        r->sdr_shadow != 0.f ? (float)(r->pixel_length * -2.0) : 0.f,
        r->sdr_shadow != 0.f ? (float)-r->pixel_length : 0.f,
        wm_powf(input_clamp, 1.f / 2.2f),
        0.f,
        r->sdr_shadow != 0.f ? 0.97f : 1.f,
        0.f,
        complex_refr,
        0.f,
        0.f,
        0.f,
    };
    for (unsigned i = 0; i < 28; ++i) {
        uint16_t v = wm_half(h[i]);
        memcpy(glass_lph + 160 + 2 * i, &v, 2);
    }
    bool bleed_on = r->bleed_opacity > 0.f;
    *shader_out = sdf ? (bleed_on ? GB_GLASS_ANALYTIC : GB_GLASS_ANALYTIC_NO_BLEED)
                      : (bleed_on ? GB_GLASS_TEXTURE : GB_GLASS_TEXTURE_NO_BLEED);
}

static void build_uber(const void *image, size_t image_len, const void *blend, size_t blend_len,
                       const void *effect, size_t effect_len, uint8_t out[256])
{
    memset(out, 0, 256);
    if (image_len)
        memcpy(out, image, image_len);
    if (blend_len)
        memcpy(out + 96, blend, blend_len);
    const uint16_t ones[4] = {0x3c00, 0x3c00, 0x3c00, 0x3c00};
    memcpy(out + 144, ones, 8);
    if (effect_len)
        memcpy(out + 208, effect, effect_len);
}

static void pack_vertex(uint8_t dst[48], float px, float py, float u0, float v0, float u1, float v1)
{
    memset(dst, 0, 48);
    float f[8] = {px, py, 0.f, 1.f, u0, v0, u1, v1};
    memcpy(dst, f, 32);
    const uint16_t ones[4] = {0x3c00, 0x3c00, 0x3c00, 0x3c00};
    memcpy(dst + 32, ones, 8);
}

static int append_draw(struct gb_glass_build *plan, enum draw_stage stage,
                       enum gb_glass_shader shader, const uint8_t *verts, uint32_t vert_count,
                       const uint16_t *indices, uint32_t idx_count, const float vbuf2[16],
                       const float vbuf3[8], const void *fbuf1, uint32_t fbuf1_len,
                       const uint32_t size[2], const int32_t scissor[4])
{
    if (plan->draw_count == plan->draw_cap) {
        uint32_t next = plan->draw_cap ? plan->draw_cap * 2u : 16u;
        struct gb_glass_build_draw *grown = realloc(plan->draws, (size_t)next * sizeof(*grown));
        if (!grown)
            return -ENOMEM;
        plan->draws = grown;
        plan->draw_cap = next;
    }
    uint8_t *vcpy = malloc((size_t)vert_count * 48u);
    uint16_t *icpy = malloc((size_t)idx_count * sizeof(uint16_t));
    if (!vcpy || !icpy) {
        free(vcpy);
        free(icpy);
        return -ENOMEM;
    }
    memcpy(vcpy, verts, (size_t)vert_count * 48u);
    memcpy(icpy, indices, (size_t)idx_count * sizeof(uint16_t));
    struct gb_glass_build_draw *d = &plan->draws[plan->draw_count++];
    *d = (struct gb_glass_build_draw){
        .stage = stage,
        .shader = shader,
        .vert_count = vert_count,
        .idx_count = idx_count,
        .verts = vcpy,
        .indices = icpy,
        .fbuf1_len = fbuf1_len,
        .viewport = {0.f, 0.f, (float)size[0], (float)size[1], 0.f, 1.f},
    };
    memcpy(d->vbuf2, vbuf2, 64);
    memcpy(d->vbuf3, vbuf3, 32);
    memcpy(d->fbuf1, fbuf1, fbuf1_len);
    if (scissor) {
        memcpy(d->scissor, scissor, 16);
    } else {
        d->scissor[0] = 0;
        d->scissor[1] = 0;
        d->scissor[2] = (int32_t)size[0];
        d->scissor[3] = (int32_t)size[1];
    }
    return 0;
}

void gb_glass_build_free(struct gb_glass_build *plan)
{
    if (!plan)
        return;
    for (uint32_t i = 0; i < plan->draw_count; ++i) {
        free(plan->draws[i].verts);
        free(plan->draws[i].indices);
    }
    free(plan->draws);
    *plan = (struct gb_glass_build){};
}

struct resolved_elem {
    double x, y, w, h;
    double corner_radius;
    bool continuous;
};

static void resolve_corner(double w, double h, double r, double *rad_out, bool *cont_out)
{
    if (r == 0.0) {
        *rad_out = 0.0;
        *cont_out = false;
        return;
    }
    double m = (h < w ? h : w) * 0.5;
    *rad_out = m < r ? m : r;
    *cont_out = true;
}

static int emit_element_draws(struct gb_glass_build *plan, const struct resolved_elem *elems,
                              size_t count, double smoothness, double ovalization, double pad,
                              const int32_t origin[2], const uint32_t size[2],
                              enum draw_stage stage)
{
    static constexpr float ident_tm[8] = {1.f, 1.f, 0.f, 0.f, 1.f, 1.f, 0.f, 0.f};
    float mvp[16];
    proj_matrix(origin[0], origin[1], size[0], size[1], mvp);
    double outset = fmin(pad, 4096.0);
    const double zero_off[2] = {0.0, 0.0};

    for (size_t i = 0; i < count; ++i) {
        const struct resolved_elem *el = &elems[i];
        float su[12];
        struct wm_sdf_grid geo;
        if (!wm_sdf_arguments(el->w, el->h, nullptr, el->corner_radius, el->continuous, ovalization,
                              outset, su) ||
            !wm_sdf_grid_build(el->w, el->h, el->corner_radius, el->continuous, outset, 4096.0, 0.0,
                               zero_off, false, 1.0, &geo))
            return -EINVAL;
        uint8_t verts[36 * 48];
        uint32_t vc = 0;
        for (uint32_t yi = 0; yi < geo.ny; ++yi) {
            for (uint32_t xi = 0; xi < geo.nx; ++xi) {
                pack_vertex(verts + (size_t)vc * 48u, (float)(el->x + geo.x[xi]),
                            (float)(el->y + geo.y[yi]), geo.sx[xi], geo.sy[yi], 0.f, 0.f);
                vc++;
            }
        }
        uint16_t blend_h = wm_half((float)fmax(smoothness, 1e-4));
        uint8_t u[256];
        build_uber(su, 48, i ? &blend_h : nullptr, i ? 2 : 0, nullptr, 0, u);

        for (uint32_t g = 0; g < geo.group_count; ++g) {
            const struct wm_mesh_group *mg = &geo.groups[g];
            uint16_t idx16[96];
            for (uint32_t k = 0; k < mg->index_count; ++k)
                idx16[k] = (uint16_t)mg->indices[k];
            bool corner = mg->image_function == 21u;
            enum gb_glass_shader sh = i ? (corner ? GB_GLASS_UNION_CORNER : GB_GLASS_UNION_EDGE)
                                        : (corner ? GB_GLASS_SDF_CORNER : GB_GLASS_SDF_EDGE);
            int rc = append_draw(plan, stage, sh, verts, vc, idx16, mg->index_count, mvp, ident_tm,
                                 u, 256, size, nullptr);
            if (rc)
                return rc;
        }
    }
    return 0;
}

static int emit_foreground(struct gb_glass_build *plan, const struct wm_recipe *r,
                           const struct resolved_elem *elems, size_t count, const double bounds[4])
{
    static constexpr float ident_tm[8] = {1.f, 1.f, 0.f, 0.f, 1.f, 1.f, 0.f, 0.f};
    static constexpr uint16_t quad_idx[6] = {0, 1, 2, 2, 3, 0};
    static constexpr uint16_t center_idx[6] = {5, 6, 10, 10, 9, 5};
    static constexpr uint32_t border_quads[32] = {
        0, 1, 5, 4, 3, 7, 6, 2, 10, 11, 15, 14, 9, 13, 12, 8,
        1, 2, 6, 5, 4, 5, 9, 8, 6,  7,  11, 10, 9, 10, 14, 13,
    };
    uint16_t border_idx[48];
    for (unsigned q = 0; q < 8; ++q) {
        border_idx[q * 6 + 0] = (uint16_t)border_quads[q * 4 + 0];
        border_idx[q * 6 + 1] = (uint16_t)border_quads[q * 4 + 1];
        border_idx[q * 6 + 2] = (uint16_t)border_quads[q * 4 + 2];
        border_idx[q * 6 + 3] = (uint16_t)border_quads[q * 4 + 2];
        border_idx[q * 6 + 4] = (uint16_t)border_quads[q * 4 + 3];
        border_idx[q * 6 + 5] = (uint16_t)border_quads[q * 4 + 0];
    }

    const uint32_t target_size[2] = {plan->width, plan->height};
    float target_mvp[16];
    proj_matrix(0, 0, plan->width, plan->height, target_mvp);

    uint8_t fblend[48];
    pack_vcm_blend(r->face_matrix, 0.f, fblend);

    /* 1. Face draws per element (exact round_rect_fill @0x18a8a27cc). */
    for (size_t i = 0; i < count; ++i) {
        const struct resolved_elem *el = &elems[i];
        double k = el->continuous ? 1.528665 : 1.0;
        double ex = el->corner_radius * k, ey = ex;
        if (fmin(ex, ey) < 1.0) {
            uint8_t v[4 * 48];
            float x0 = (float)el->x, y0 = (float)el->y;
            float x1 = (float)(el->x + el->w), y1 = (float)(el->y + el->h);
            pack_vertex(v + 0 * 48, x0, y0, 0.f, 0.f, 0.f, 0.f);
            pack_vertex(v + 1 * 48, x1, y0, 0.f, 0.f, 0.f, 0.f);
            pack_vertex(v + 2 * 48, x1, y1, 0.f, 0.f, 0.f, 0.f);
            pack_vertex(v + 3 * 48, x0, y1, 0.f, 0.f, 0.f, 0.f);
            uint8_t u[256];
            build_uber(nullptr, 0, fblend, 48, nullptr, 0, u);
            int rc = append_draw(plan, STAGE_FINAL, GB_GLASS_FACE, v, 4, quad_idx, 6, target_mvp,
                                 ident_tm, u, 256, target_size, nullptr);
            if (rc)
                return rc;
            continue;
        }
        float arg0[4] = {0.f, 0.f, 0.f, 0.f};
        if (el->continuous) {
            static constexpr double K1 = -1.4457785175867517;
            static constexpr double K2 = 2.8915570351735034;
            arg0[0] = (float)clampd(el->w * K1 / ex + K2, 0.0, 1.0);
            arg0[1] = (float)clampd(el->h * K1 / ey + K2, 0.0, 1.0);
        }
        double xs[4] = {el->x, el->x + ex, el->x + el->w - ex, el->x + el->w};
        double ys[4] = {el->y, el->y + ey, el->y + el->h - ey, el->y + el->h};
        float us[4] = {-1.f, 0.f, 0.f, 1.f};
        float vs[4] = {-1.f, 0.f, 0.f, 1.f};
        for (unsigned axis = 0; axis < 2; ++axis) {
            double *lines = axis ? ys : xs;
            float *tc = axis ? vs : us;
            if (lines[1] > lines[2]) {
                double mid = (double)(float)((lines[2] + lines[1]) * 0.5);
                float t = (float)((mid - lines[0]) / (lines[1] - lines[0]));
                tc[1] = (tc[1] - tc[0]) * t + tc[0];
                tc[2] = (tc[2] - tc[3]) * t + tc[3];
                lines[1] = lines[2] = mid;
            }
        }
        uint8_t v[16 * 48];
        for (unsigned yi = 0; yi < 4; ++yi)
            for (unsigned xi = 0; xi < 4; ++xi)
                pack_vertex(v + (yi * 4u + xi) * 48u, (float)xs[xi], (float)ys[yi], us[xi], vs[yi],
                            0.f, 0.f);
        uint8_t u_center[256], u_border[256];
        build_uber(nullptr, 0, fblend, 48, nullptr, 0, u_center);
        build_uber(arg0, 16, fblend, 48, nullptr, 0, u_border);
        int rc = append_draw(plan, STAGE_FINAL, GB_GLASS_FACE, v, 16, center_idx, 6, target_mvp,
                             ident_tm, u_center, 256, target_size, nullptr);
        if (!rc)
            rc = append_draw(plan, STAGE_FINAL, GB_GLASS_FACE_AA, v, 16, border_idx, 48, target_mvp,
                             ident_tm, u_border, 256, target_size, nullptr);
        if (rc)
            return rc;
    }

    /* 2. Key/fill highlight draws. */
    float sm_f = (float)r->plan.smoothness;
    float kh_f = (float)r->key_height, fh_f = (float)r->fill_height;
    float inner_base = kh_f > fh_f ? kh_f : fh_f;
    double pad = (double)(sm_f + 1.f);
    double maxd = (double)(sm_f + inner_base);

    uint8_t hblend[48], kfh_bytes[40];
    pack_vcm_blend(r->highlight_matrix, 1.f, hblend);
    pack_kfh_params(r, kfh_bytes);

    if (count > 1) {
        const int32_t zero_orig[2] = {0, 0};
        int rc = emit_element_draws(plan, elems, count, r->plan.smoothness, r->plan.ovalization,
                                    pad, zero_orig, target_size, STAGE_KEY);
        if (rc)
            return rc;
        plan->has_key = true;
        double grow = pad + 1.0;
        float x0 = (float)(bounds[0] - grow), y0 = (float)(bounds[1] - grow);
        float x1 = (float)(bounds[0] - grow + bounds[2] + 2.0 * grow);
        float y1 = (float)(bounds[1] - grow + bounds[3] + 2.0 * grow);
        uint8_t v[4 * 48];
        pack_vertex(v + 0 * 48, x0, y0, 0.f, 0.f, 0.f, 0.f);
        pack_vertex(v + 1 * 48, x1, y0, 0.f, 0.f, 0.f, 0.f);
        pack_vertex(v + 2 * 48, x1, y1, 0.f, 0.f, 0.f, 0.f);
        pack_vertex(v + 3 * 48, x0, y1, 0.f, 0.f, 0.f, 0.f);
        uint8_t u[256];
        build_uber(nullptr, 0, hblend, 48, kfh_bytes, 40, u);
        return append_draw(plan, STAGE_FINAL, GB_GLASS_KEY_FROM_MAP, v, 4, quad_idx, 6, target_mvp,
                           ident_tm, u, 256, target_size, nullptr);
    }

    const struct resolved_elem *el = &elems[0];
    double outset = fmin(pad, 4096.0);
    float su[12];
    struct wm_sdf_grid geo;
    const double zero_off[2] = {0.0, 0.0};
    if (!wm_sdf_arguments(el->w, el->h, nullptr, el->corner_radius, true, r->plan.ovalization,
                          outset, su) ||
        !wm_sdf_grid_build(el->w, el->h, el->corner_radius, true, outset, fmin(maxd, 4096.0), 0.0,
                           zero_off, false, 1.0, &geo))
        return -EINVAL;
    uint8_t verts[36 * 48];
    uint32_t vc = 0;
    for (uint32_t yi = 0; yi < geo.ny; ++yi) {
        for (uint32_t xi = 0; xi < geo.nx; ++xi) {
            pack_vertex(verts + (size_t)vc * 48u, (float)(el->x + geo.x[xi]),
                        (float)(el->y + geo.y[yi]), geo.sx[xi], geo.sy[yi], 0.f, 0.f);
            vc++;
        }
    }
    uint8_t u[256];
    build_uber(su, 48, hblend, 48, kfh_bytes, 40, u);
    for (uint32_t g = 0; g < geo.group_count; ++g) {
        const struct wm_mesh_group *mg = &geo.groups[g];
        uint16_t idx16[96];
        for (uint32_t k = 0; k < mg->index_count; ++k)
            idx16[k] = (uint16_t)mg->indices[k];
        enum gb_glass_shader sh =
            mg->image_function == 21u ? GB_GLASS_KEY_CORNER : GB_GLASS_KEY_EDGE;
        int rc = append_draw(plan, STAGE_FINAL, sh, verts, vc, idx16, mg->index_count, target_mvp,
                             ident_tm, u, 256, target_size, nullptr);
        if (rc)
            return rc;
    }
    return 0;
}

static int build_glass_plan(struct gb_glass_build *plan, const struct wm_recipe *r,
                            const struct resolved_elem *elems, size_t count)
{
    double x0 = elems[0].x, y0 = elems[0].y;
    double x1 = elems[0].x + elems[0].w, y1 = elems[0].y + elems[0].h;
    for (size_t i = 1; i < count; ++i) {
        x0 = fmin(x0, elems[i].x);
        y0 = fmin(y0, elems[i].y);
        x1 = fmax(x1, elems[i].x + elems[i].w);
        y1 = fmax(y1, elems[i].y + elems[i].h);
    }
    const double bounds[4] = {x0, y0, x1 - x0, y1 - y0};
    double margin = r->plan.margin;
    double element_outset = r->plan.smoothness + r->plan.output_maximum;
    const double G[4] = {bounds[0] - margin, bounds[1] - margin, bounds[2] + 2.0 * margin,
                         bounds[3] + 2.0 * margin};

    double dod_tmp[4], region[4];
    glass_dod_eval(r, bounds, G, dod_tmp);
    aa_round_d(dod_tmp, true, region);
    for (size_t i = 0; i < count; ++i) {
        double R[4] = {elems[i].x - element_outset, elems[i].y - element_outset,
                       elems[i].w + 2.0 * element_outset, elems[i].h + 2.0 * element_outset};
        double rd[4], rround[4];
        glass_dod_eval(r, R, G, rd);
        aa_round_d(rd, true, rround);
        rect_union(region, rround, region);
    }

    const double canvas[4] = {0.0, 0.0, (double)plan->width, (double)plan->height};
    double vis[4];
    rect_intersect(region, canvas, vis);
    if (fmin(vis[2], vis[3]) <= 0.0) {
        plan->empty = true;
        return 0;
    }

    /* Capture plan (capture_backdrop @0x18a693f54). */
    double s = fmin(fmax((double)r->plan.backdrop_scale, 0.01), 1.0);
    double C[4];
    rect_intersect(G, canvas, C);
    bool replicate = r->plan.maximum_refraction != 0.0;
    double X0 = C[0] * s, Y0 = C[1] * s, X1 = (C[0] + C[2]) * s, Y1 = (C[1] + C[3]) * s;
    double Sx = replicate ? ceil(X0) : floor(X0);
    double Sy = replicate ? ceil(Y0) : floor(Y0);
    double Sw = (replicate ? floor(X1) : ceil(X1)) - Sx;
    double Sh = (replicate ? floor(Y1) : ceil(Y1)) - Sy;
    if (fmin(Sw, Sh) < 1.0)
        return emit_foreground(plan, r, elems, count, bounds);

    int32_t S_bounds[4] = {(int32_t)Sx, (int32_t)Sy, (int32_t)Sw, (int32_t)Sh};
    uint32_t cap_tex[2] = {((uint32_t)S_bounds[2] + 63u) & ~63u,
                           ((uint32_t)S_bounds[3] + 63u) & ~63u};
    uint32_t cap_ext[2] = {
        (uint32_t)S_bounds[2] + 17u < cap_tex[0] ? (uint32_t)S_bounds[2] + 17u : cap_tex[0],
        (uint32_t)S_bounds[3] + 17u < cap_tex[1] ? (uint32_t)S_bounds[3] + 17u : cap_tex[1]};
    plan->has_capture = true;
    plan->cap_tex_w = cap_tex[0];
    plan->cap_tex_h = cap_tex[1];
    plan->cap_ext_w = cap_ext[0];
    plan->cap_ext_h = cap_ext[1];

    float cap_mvp[16];
    proj_matrix(S_bounds[0], S_bounds[1], cap_tex[0], cap_tex[1], cap_mvp);
    float cap_tm[8] = {
        1.f / (float)plan->width, 1.f / (float)plan->height, 0.f, 0.f, 1.f, 1.f, 0.f, 0.f};

    enum gb_glass_shader cap_shader;
    uint8_t cap_fbuf[256];
    uint32_t cap_fbuf_len;
    if (s >= 0.5) {
        cap_shader = GB_GLASS_COPY;
        build_uber(nullptr, 0, nullptr, 0, nullptr, 0, cap_fbuf);
        cap_fbuf_len = 256;
    } else {
        double t =
            s >= 0.25 ? sqrt(fmin(2.0 - 4.0 * s, 1.0)) : 0.5 * sqrt(fmin(2.0 - 8.0 * s, 1.0)) + 0.5;
        cap_shader = s >= 0.25 ? GB_GLASS_CAPTURE4 : GB_GLASS_CAPTURE8;
        double taps[4][2];
        if (s >= 0.25) {
            taps[0][0] = -t;
            taps[0][1] = t;
            taps[1][0] = t;
            taps[1][1] = t;
            taps[2][0] = -t;
            taps[2][1] = -t;
            taps[3][0] = t;
            taps[3][1] = -t;
        } else {
            taps[0][0] = t;
            taps[0][1] = t;
            taps[1][0] = t;
            taps[1][1] = 3.0 * t;
            taps[2][0] = 3.0 * t;
            taps[2][1] = t;
            taps[3][0] = 3.0 * t;
            taps[3][1] = 3.0 * t;
        }
        memset(cap_fbuf, 0, 80);
        float offs[16] = {};
        for (unsigned i = 0; i < 4; ++i) {
            offs[2 * i + 0] = (float)(taps[i][0] / (double)plan->width);
            offs[2 * i + 1] = (float)(taps[i][1] / (double)plan->height);
        }
        memcpy(cap_fbuf, offs, 64);
        const uint16_t quarter[4] = {0x3400, 0x3400, 0x3400, 0x3400};
        memcpy(cap_fbuf + 64, quarter, 8);
        cap_fbuf_len = 80;
    }

    /* Emit capture quads (main + up to 8 1-texel edge-replication strips). */
    double rc_clip[4];
    rect_intersect(region, canvas, rc_clip);
    if (!rect_empty(rc_clip)) {
        float sf = (float)s, inv = 1.f / sf;
        float fx = (float)rc_clip[0], fy = (float)rc_clip[1];
        float fr = (float)(rc_clip[0] + rc_clip[2]), fb = (float)(rc_clip[1] + rc_clip[3]);
        float qx0 = floorf(sf * fx), qy0 = floorf(sf * fy);
        float qx1 = ceilf(sf * fr), qy1 = ceilf(sf * fb);
        float u0 = fmaf(fmaf(-sf, fx, qx0), inv, fx);
        float v0 = fmaf(fmaf(-sf, fy, qy0), inv, fy);
        float u1 = fmaf(fmaf(-sf, fr, qx1), inv, fr);
        float v1 = fmaf(fmaf(-sf, fb, qy1), inv, fb);
        float quads[9][8];
        unsigned qn = 0;
        quads[qn][0] = qx0;
        quads[qn][1] = qy0;
        quads[qn][2] = qx1;
        quads[qn][3] = qy1;
        quads[qn][4] = u0;
        quads[qn][5] = v0;
        quads[qn][6] = u1;
        quads[qn][7] = v1;
        qn++;
        if (s != 1.0) {
            bool L = C[0] == rc_clip[0], T = C[1] == rc_clip[1];
            bool R = (C[0] + C[2]) == (rc_clip[0] + rc_clip[2]);
            bool B = (C[1] + C[3]) == (rc_clip[1] + rc_clip[3]);
            if (L) {
                float q[8] = {qx0 - 1.f, qy0, qx0, qy1, u0 + 0.5f, v0, u0 + 0.5f, v1};
                memcpy(quads[qn++], q, 32);
                if (T) {
                    float c[8] = {qx0 - 1.f, qy0 - 1.f, qx0,       qy0,
                                  u0 + 0.5f, v0 + 0.5f, u0 + 0.5f, v0 + 0.5f};
                    memcpy(quads[qn++], c, 32);
                }
            }
            if (T) {
                float q[8] = {qx0, qy0 - 1.f, qx1, qy0, u0, v0 + 0.5f, u1, v0 + 0.5f};
                memcpy(quads[qn++], q, 32);
                if (R) {
                    float c[8] = {qx1,       qy0 - 1.f, qx1 + 1.f, qy0,
                                  u1 - 0.5f, v0 + 0.5f, u1 - 0.5f, v0 + 0.5f};
                    memcpy(quads[qn++], c, 32);
                }
            }
            if (R) {
                float q[8] = {qx1, qy0, qx1 + 1.f, qy1, u1 - 0.5f, v0, u1 - 0.5f, v1};
                memcpy(quads[qn++], q, 32);
                if (B) {
                    float c[8] = {qx1,       qy1,       qx1 + 1.f, qy1 + 1.f,
                                  u1 - 0.5f, v1 - 0.5f, u1 - 0.5f, v1 - 0.5f};
                    memcpy(quads[qn++], c, 32);
                }
            }
            if (B) {
                float q[8] = {qx0, qy1, qx1, qy1 + 1.f, u0, v1 - 0.5f, u1, v1 - 0.5f};
                memcpy(quads[qn++], q, 32);
                if (L) {
                    float c[8] = {qx0 - 1.f, qy1,       qx0,       qy1 + 1.f,
                                  u0 + 0.5f, v1 - 0.5f, u0 + 0.5f, v1 - 0.5f};
                    memcpy(quads[qn++], c, 32);
                }
            }
        }
        static constexpr uint16_t qidx[6] = {0, 1, 2, 2, 3, 0};
        for (unsigned qi = 0; qi < qn; ++qi) {
            const float *q = quads[qi];
            uint8_t v[4 * 48];
            pack_vertex(v + 0 * 48, q[0], q[1], q[4], q[5], 0.f, 0.f);
            pack_vertex(v + 1 * 48, q[2], q[1], q[6], q[5], 0.f, 0.f);
            pack_vertex(v + 2 * 48, q[2], q[3], q[6], q[7], 0.f, 0.f);
            pack_vertex(v + 3 * 48, q[0], q[3], q[4], q[7], 0.f, 0.f);
            int rc = append_draw(plan, STAGE_CAPTURE, cap_shader, v, 4, qidx, 6, cap_mvp, cap_tm,
                                 cap_fbuf, cap_fbuf_len, cap_tex, nullptr);
            if (rc)
                return rc;
        }
    }

    /* Blur pyramid plan (prepare_blur_mipmap @0x18a9029d4). */
    double source_scale = s;
    uint32_t source_size[2] = {cap_tex[0], cap_tex[1]};
    int32_t source_origin[2] = {S_bounds[0], S_bounds[1]};
    int32_t source_bounds_wh[2] = {S_bounds[2], S_bounds[3]};

    if (r->plan.blur_max > 0.0) {
        float r0 = (float)(r->plan.blur_min * s);
        float r1 = (float)(r->plan.blur_max * s);
        float R0 = r0 * 1.6f;
        float R1 = r1 * 1.6f;
        uint32_t max_wh = S_bounds[2] > S_bounds[3] ? (uint32_t)S_bounds[2] : (uint32_t)S_bounds[3];
        uint32_t L_size = (uint32_t)(floor(log2((double)max_wh)) + 1.0);
        uint32_t L_blur = R1 > 0.f ? (uint32_t)(fmax(ceil(log2((double)R1)), 0.0) + 1.0) : 1u;
        if (L_blur == 1u && R1 != 0.f)
            L_blur = 2u;
        uint32_t levels = L_blur < L_size ? L_blur : L_size;
        double align = (double)(1u << (levels < 7u ? levels : 7u));
        double vx = (double)S_bounds[0], vy = (double)S_bounds[1];
        double vw = (double)S_bounds[2], vh = (double)S_bounds[3];
        if (fmin(vw, vh) > 0.0) {
            double d = -(double)r1;
            vx += 2.8 * d;
            vy += 2.8 * d;
            vw += -5.6 * d;
            vh += -5.6 * d;
        }
        if (levels) {
            vx /= align;
            vy /= align;
            vw /= align;
            vh /= align;
            double X0p = floor(vx), Y0p = floor(vy);
            double X1p = ceil(vx + vw), Y1p = ceil(vy + vh);
            vx = X0p * align;
            vy = Y0p * align;
            vw = (X1p - X0p) * align;
            vh = (Y1p - Y0p) * align;
        }
        int32_t bx = (int32_t)trunc(vx + copysign(0.5, vx));
        int32_t by = (int32_t)trunc(vy + copysign(0.5, vy));
        int32_t bw = (int32_t)trunc((vx + vw) + copysign(0.5, vx + vw)) - bx;
        int32_t bh = (int32_t)trunc((vy + vh) + copysign(0.5, vy + vh)) - by;
        uint32_t lm = R0 > 0.f ? (uint32_t)fmax(floor(log2((double)R0)), 0.0) : 0u;
        uint32_t max_l = levels ? levels - 1u : 0u;
        bool no_base = (max_l < lm ? max_l : lm) != 0u;
        uint32_t n_mips = no_base ? levels - 1u : levels;
        int32_t pbounds[4] = {no_base ? bx / 2 : bx, no_base ? by / 2 : by, no_base ? bw / 2 : bw,
                              no_base ? bh / 2 : bh};
        uint32_t ptex[2] = {((uint32_t)pbounds[2] + 63u) & ~63u,
                            ((uint32_t)pbounds[3] + 63u) & ~63u};
        uint32_t dst0[2] = {no_base ? 2u * ptex[0] : ptex[0], no_base ? 2u * ptex[1] : ptex[1]};
        uint32_t dst1[2] = {no_base ? ptex[0] : (ptex[0] > 3u ? ptex[0] / 2u : 1u),
                            no_base ? ptex[1] : (ptex[1] > 3u ? ptex[1] / 2u : 1u)};
        uint16_t dst1_level = no_base ? 0u : 1u;

        plan->has_pyramid = true;
        plan->pyr_w = ptex[0];
        plan->pyr_h = ptex[1];
        plan->pyr_mips = n_mips;

        /* Pack BlurCopyBaseMipUniforms (<2h2x2x4h2H2HH?x = 28 bytes). */
        memset(plan->pyr_copy, 0, 28);
        int16_t base_i16[2] = {(int16_t)(bx - S_bounds[0]), (int16_t)(by - S_bounds[1])};
        int16_t clamp_i16[4] = {0, 0, (int16_t)(S_bounds[2] - 1), (int16_t)(S_bounds[3] - 1)};
        uint16_t sizes_u16[5] = {(uint16_t)dst0[0], (uint16_t)dst0[1], (uint16_t)dst1[0],
                                 (uint16_t)dst1[1], dst1_level};
        memcpy(plan->pyr_copy + 0, base_i16, 4);
        memcpy(plan->pyr_copy + 8, clamp_i16, 8);
        memcpy(plan->pyr_copy + 16, sizes_u16, 10);
        plan->pyr_copy[26] = no_base ? 1u : 0u;

        source_scale = s * (no_base ? 0.5 : 1.0);
        source_size[0] = ptex[0];
        source_size[1] = ptex[1];
        source_origin[0] = pbounds[0];
        source_origin[1] = pbounds[1];
        source_bounds_wh[0] = pbounds[2];
        source_bounds_wh[1] = pbounds[3];
    }

    /* Filter DOD scissor on target. */
    double gdod[4], clipped_dod[4], clip_d[4];
    glass_dod_eval(r, bounds, G, gdod);
    rect_intersect(gdod, canvas, clipped_dod);
    aa_round_d(clipped_dod, false, clip_d);
    int32_t glass_scissor[4] = {(int32_t)clip_d[0], (int32_t)clip_d[1], (int32_t)clip_d[2],
                                (int32_t)clip_d[3]};

    const uint32_t target_size[2] = {plan->width, plan->height};
    float target_mvp[16];
    proj_matrix(0, 0, plan->width, plan->height, target_mvp);

    if (count > 1) {
        /* Offscreen SDF pass + texture-SDF glass draw. */
        double pad = (double)((float)r->plan.smoothness + (float)r->plan.output_maximum);
        double b_roi[4];
        memcpy(b_roi, region, 32);
        for (size_t i = 0; i < count; ++i) {
            double er[4] = {elems[i].x - element_outset, elems[i].y - element_outset,
                            elems[i].w + 2.0 * element_outset, elems[i].h + 2.0 * element_outset};
            double er_out[4];
            round_out(er, er_out);
            rect_union(b_roi, er_out, b_roi);
        }
        /* glass_filter_source_roi */
        double bx = trunc(b_roi[0]), by = trunc(b_roi[1]);
        double bw = trunc(b_roi[2]), bh = trunc(b_roi[3]);
        double R_src[4] = {bx, by, bw, bh};
        double S_sdf_d[4] = {bx, by, bw, bh};
        if (rect_bounded(R_src) && fmin(bw, bh) > 0.0) {
            double d = -(r->shadow_radius * gaussian_expansion(r->shadow_opacity));
            R_src[0] = bx + d;
            R_src[1] = by + d;
            R_src[2] = bw - (d + d);
            R_src[3] = fma(d, -2.0, bh);
            if (fmin(R_src[2], R_src[3]) <= 0.0)
                R_src[2] = R_src[3] = 0.0;
        }
        if (!rect_empty(R_src)) {
            double sh_off[4] = {R_src[0] - r->shadow_offset[0], R_src[1] - r->shadow_offset[1],
                                R_src[2], R_src[3]};
            double sh_round[4];
            round_out(sh_off, sh_round);
            const double b_int[4] = {bx, by, bw, bh};
            rect_union(b_int, sh_round, S_sdf_d);
        }
        int32_t sdf_orig[2] = {(int32_t)S_sdf_d[0], (int32_t)S_sdf_d[1]};
        uint32_t sdf_sw = (uint32_t)S_sdf_d[2], sdf_sh = (uint32_t)S_sdf_d[3];
        uint32_t sdf_tex[2] = {(sdf_sw + 63u) & ~63u, (sdf_sh + 63u) & ~63u};

        double groi_c[4], roi_out[4];
        glass_roi_eval(r, C, groi_c);
        round_out(groi_c, roi_out);
        int64_t ext_x = (int64_t)roi_out[0] + (int64_t)roi_out[2] - ((int64_t)sdf_orig[0] + sdf_sw);
        int64_t ext_y = (int64_t)roi_out[1] + (int64_t)roi_out[3] - ((int64_t)sdf_orig[1] + sdf_sh);
        if (ext_x < 0)
            ext_x = 0;
        if (ext_y < 0)
            ext_y = 0;
        uint32_t sdf_ext[2] = {
            (uint64_t)sdf_sw + (uint64_t)ext_x + 1u < sdf_tex[0]
                ? (uint32_t)((uint64_t)sdf_sw + (uint64_t)ext_x + 1u)
                : sdf_tex[0],
            (uint64_t)sdf_sh + (uint64_t)ext_y + 1u < sdf_tex[1]
                ? (uint32_t)((uint64_t)sdf_sh + (uint64_t)ext_y + 1u)
                : sdf_tex[1],
        };
        plan->has_sdf = true;
        plan->sdf_tex_w = sdf_tex[0];
        plan->sdf_tex_h = sdf_tex[1];
        plan->sdf_ext_w = sdf_ext[0];
        plan->sdf_ext_h = sdf_ext[1];

        int rc = emit_element_draws(plan, elems, count, r->plan.smoothness, r->plan.ovalization,
                                    pad, sdf_orig, sdf_tex, STAGE_SDF);
        if (rc)
            return rc;

        uint8_t glass_lph[216];
        enum gb_glass_shader gshader;
        pack_glass_lph(r, source_scale, source_size, false, sdf_tex, glass_lph, &gshader);

        /* glass_background_quad @0x18a78bda0..c14c */
        float kf = 1.f / (float)source_scale;
        float s11 = 1.f / (float)source_scale;
        int32_t ox0 = source_origin[0], oy0 = source_origin[1];
        int32_t cw = source_bounds_wh[0], ch = source_bounds_wh[1];
        int32_t ox1 = sdf_orig[0], oy1 = sdf_orig[1];
        float px0, py0, px1, py1, t0[4][2], a_uv, b_uv, c_uv, d_uv;
        if ((float)r->shadow_vibrancy != 0.f) {
            px0 = kf * (float)ox0;
            py0 = kf * (float)oy0;
            px1 = kf * (float)(cw + ox0);
            py1 = kf * (float)(ch + oy0);
            t0[0][0] = 0.f;
            t0[0][1] = 0.f;
            t0[1][0] = (float)cw;
            t0[1][1] = 0.f;
            t0[2][0] = (float)cw;
            t0[2][1] = (float)ch;
            t0[3][0] = 0.f;
            t0[3][1] = (float)ch;
            a_uv = fmaf(s11, (float)ox0, -(float)ox1);
            b_uv = fmaf(s11, (float)oy0, -(float)oy1);
            c_uv = fmaf(s11, (float)(cw + ox0), -(float)ox1);
            d_uv = fmaf(s11, (float)(ch + oy0), -(float)oy1);
        } else {
            double ox = (double)((float)ox0 * kf), oy = (double)((float)oy0 * kf);
            float vw = (float)cw * kf, vh = (float)ch * kf;
            double w = (double)vw, h = (double)vh;
            double outer = fabs((double)(float)r->outer_amount);
            double shr = r->shadow_radius;
            double d3 = fma(shr, 5.6, -outer);
            double grow = d3 < 0.0 ? -0.0 : fma(-shr, 5.6, outer);
            double gx = ox, gy = oy, gw = w, gh = h;
            if (fmax(w, h) < DBL_MAX && fmin(w, h) > 0.0) {
                gx = grow + ox;
                gy = grow + oy;
                gw = w - (grow + grow);
                gh = fma(grow, -2.0, h);
                if (fmin(gw, gh) <= 0.0)
                    gw = gh = 0.0;
            }
            double tx = (double)(float)fma(0.0, r->shadow_offset[1], r->shadow_offset[0] * 1.0);
            double ty = (double)(float)fma(0.0, r->shadow_offset[0], r->shadow_offset[1] * 1.0);
            gx += tx;
            gy += ty;
            bool empty0 = (vw <= 0.f || vh <= 0.f), emptyg = (gw <= 0.0 || gh <= 0.0);
            if (!empty0 && !emptyg) {
                double ux0 = fmin(ox, gx), uy0 = fmin(oy, gy);
                double ux1 = fmax(ox + w, gx + gw), uy1 = fmax(oy + h, gy + gh);
                ox = ux0;
                oy = uy0;
                w = ux1 - ux0;
                h = uy1 - uy0;
            } else if (empty0 && !emptyg) {
                ox = gx;
                oy = gy;
                w = gw;
                h = gh;
            }
            double inv_k = 1.0 / (double)kf;
            px0 = (float)ox;
            py0 = (float)oy;
            px1 = (float)(w + ox);
            py1 = (float)(h + oy);
            double u0_d = fma(ox, inv_k, -(double)(float)ox0);
            double v0_d = fma(inv_k, oy, -(double)(float)oy0);
            t0[0][0] = (float)u0_d;
            t0[0][1] = (float)v0_d;
            t0[1][0] = (float)fma(w, inv_k, u0_d);
            t0[1][1] = (float)v0_d;
            t0[2][0] = (float)fma(w, inv_k, u0_d);
            t0[2][1] = (float)fma(h, inv_k, v0_d);
            t0[3][0] = (float)u0_d;
            t0[3][1] = (float)fma(h, inv_k, v0_d);
            double d2 = inv_k * ox, d4 = inv_k * oy;
            a_uv = (float)fma(d2, (double)s11, -(double)(float)ox1);
            b_uv = (float)fma(d4, (double)s11, -(double)(float)oy1);
            c_uv = (float)fma(fma(w, inv_k, d2), (double)s11, -(double)(float)ox1);
            d_uv = (float)fma(fma(h, inv_k, d4), (double)s11, -(double)(float)oy1);
        }
        uint8_t gv[4 * 48];
        pack_vertex(gv + 0 * 48, px0, py0, t0[0][0], t0[0][1], a_uv, b_uv);
        pack_vertex(gv + 1 * 48, px1, py0, t0[1][0], t0[1][1], c_uv, b_uv);
        pack_vertex(gv + 2 * 48, px1, py1, t0[2][0], t0[2][1], c_uv, d_uv);
        pack_vertex(gv + 3 * 48, px0, py1, t0[3][0], t0[3][1], a_uv, d_uv);
        float gtm[8] = {1.f / (float)source_size[0], 1.f / (float)source_size[1], 0.f, 0.f,
                        1.f / (float)sdf_tex[0],     1.f / (float)sdf_tex[1],     0.f, 0.f};
        static constexpr uint16_t qidx[6] = {0, 1, 2, 2, 3, 0};
        rc = append_draw(plan, STAGE_FINAL, gshader, gv, 4, qidx, 6, target_mvp, gtm, glass_lph,
                         216, target_size, glass_scissor);
        if (rc)
            return rc;
    } else {
        /* Analytic single-element glass draw(s). */
        const struct resolved_elem *el = &elems[0];
        uint8_t glass_lph[216];
        enum gb_glass_shader gshader;
        pack_glass_lph(r, source_scale, source_size, true, nullptr, glass_lph, &gshader);

        float su[12];
        struct wm_sdf_grid geo;
        double inner = (double)((float)r->plan.smoothness + 10000.f);
        if (!wm_sdf_arguments(el->w, el->h, nullptr, el->corner_radius, true, r->plan.ovalization,
                              0.0, su) ||
            !wm_sdf_grid_build(el->w, el->h, el->corner_radius, true, 0.0, fmin(inner, 4096.0),
                               r->plan.shadow_grow, r->shadow_offset, true, 1.0, &geo))
            return -EINVAL;

        const double aff[6] = {1.0, 0.0, 0.0, 1.0, el->x, el->y};
        const double src_orig_d[2] = {(double)source_origin[0], (double)source_origin[1]};
        struct wm_vertex wv[36];
        uint32_t vc = wm_sdf_vertices(&geo, aff, source_scale, src_orig_d, source_size, wv);
        uint8_t verts[36 * 48];
        for (uint32_t vi = 0; vi < vc; ++vi)
            pack_vertex(verts + (size_t)vi * 48u, wv[vi].position[0], wv[vi].position[1],
                        wv[vi].local_uv[0], wv[vi].local_uv[1], wv[vi].source_uv[0],
                        wv[vi].source_uv[1]);

        static constexpr float ident_tm[8] = {1.f, 1.f, 0.f, 0.f, 1.f, 1.f, 0.f, 0.f};
        for (uint32_t g = 0; g < geo.group_count; ++g) {
            const struct wm_mesh_group *mg = &geo.groups[g];
            uint16_t idx16[96];
            for (uint32_t k = 0; k < mg->index_count; ++k)
                idx16[k] = (uint16_t)mg->indices[k];
            uint8_t fbuf[264];
            memcpy(fbuf, su, 48);
            memcpy(fbuf + 8, &mg->mode, 4);
            memcpy(fbuf + 48, glass_lph, 216);
            int rc = append_draw(plan, STAGE_FINAL, gshader, verts, vc, idx16, mg->index_count,
                                 target_mvp, ident_tm, fbuf, 264, target_size, glass_scissor);
            if (rc)
                return rc;
        }
    }

    return emit_foreground(plan, r, elems, count, bounds);
}

int gb_glass_build_element(struct gb_glass_build *out, uint32_t width, uint32_t height,
                           const double frame[4], double radius, uint8_t style, bool dark,
                           bool active, double backing_scale)
{
    if (!out || style > 1u || !width || !height || width > 16384u || height > 16384u || !frame ||
        !isfinite(frame[0]) || !isfinite(frame[1]) || !isfinite(frame[2]) || !isfinite(frame[3]) ||
        !isfinite(radius) || fmin(frame[2], frame[3]) <= 0.0 || radius < 0.0 ||
        !isfinite(backing_scale) || backing_scale <= 0.0)
        return -EINVAL;
    *out = (struct gb_glass_build){.width = width, .height = height};

    double md = frame[3] < frame[2] ? frame[3] : frame[2];
    struct wm_recipe r;
    wm_recipe_eval_panel(&r, style, dark, active, backing_scale, md, md, 0.0);

    struct resolved_elem el = {.x = frame[0], .y = frame[1], .w = frame[2], .h = frame[3]};
    resolve_corner(el.w, el.h, radius, &el.corner_radius, &el.continuous);

    int rc = build_glass_plan(out, &r, &el, 1);
    if (rc)
        gb_glass_build_free(out);
    return rc;
}

int gb_glass_build_group(struct gb_glass_build *out, uint32_t width, uint32_t height,
                         const struct gb_glass_element *elements, size_t count, double radius,
                         uint8_t style, bool dark, bool active, double spacing,
                         double backing_scale)
{
    if (!out || !elements || !count || style > 1u || !width || !height || width > 16384u ||
        height > 16384u || !isfinite(radius) || radius < 0.0 || !isfinite(spacing) ||
        spacing < 0.0 || !isfinite(backing_scale) || backing_scale <= 0.0)
        return -EINVAL;
    for (size_t i = 0; i < count; ++i) {
        const struct gb_glass_element *e = &elements[i];
        if (!isfinite(e->x) || !isfinite(e->y) || !isfinite(e->w) || !isfinite(e->h) ||
            !isfinite(e->radius) || fmin(e->w, e->h) <= 0.0 || e->radius < 0.0)
            return -EINVAL;
    }
    *out = (struct gb_glass_build){.width = width, .height = height};

    struct resolved_elem *resolved = calloc(count, sizeof(*resolved));
    if (!resolved)
        return -ENOMEM;

    double md = INFINITY, mx = -INFINITY, best_area = -INFINITY, mdla = -INFINITY;
    for (size_t i = 0; i < count; ++i) {
        const struct gb_glass_element *e = &elements[i];
        /* AppKit y-up container registration followed by container_tree y-down hosting. */
        double vy = (double)height - e->y - e->h;
        double ry = (double)height - vy - e->h;
        resolved[i] = (struct resolved_elem){.x = e->x, .y = ry, .w = e->w, .h = e->h};
        resolve_corner(e->w, e->h, e->radius, &resolved[i].corner_radius, &resolved[i].continuous);

        double a = fabs(e->w), b = fabs(e->h);
        double mn = b < a ? b : a;
        double mxx = a <= b ? b : a;
        if (mn <= mxx) {
            double area = mn * mxx;
            if (mn < md)
                md = mn;
            if (mx < mxx)
                mx = mxx;
            if (best_area < area) {
                best_area = area;
                mdla = mn;
            }
        }
    }
    if (!(md <= mx)) {
        md = 0.0;
        mdla = 0.0;
    }

    struct wm_recipe r;
    wm_recipe_eval_panel(&r, style, dark, active, backing_scale, md, mdla, spacing);

    int rc = build_glass_plan(out, &r, resolved, count);
    free(resolved);
    if (rc)
        gb_glass_build_free(out);
    return rc;
}

int gb_glass_build_configured(struct gb_glass_build *out, uint32_t width, uint32_t height,
                              const double frame[4], double radius, uint32_t kind,
                              const void *encoded, size_t encoded_len, double scale)
{
    if (!out || kind < 1u || kind > 8u || !isfinite(scale) || scale <= 0.0 || !frame)
        return -EINVAL;
    bool active = kind <= 4u;
    uint8_t style = ((kind - 1u) % 4u) < 2u ? 0u : 1u;
    bool dark = (kind % 2u) == 0u;
    if (!encoded || !encoded_len) {
        double r = radius < 0.0 ? fmin(frame[2], frame[3]) * 0.5 : radius;
        return gb_glass_build_element(out, width, height, frame, r, style, dark, active, scale);
    }
    if (encoded_len < 16u)
        return -EINVAL;
    const uint8_t *bytes = encoded;
    bool gge1 = memcmp(bytes, "GGE1", 4) == 0;
    bool gge2 = memcmp(bytes, "GGE2", 4) == 0;
    uint32_t count;
    double spacing;
    memcpy(&count, bytes + 4, 4);
    memcpy(&spacing, bytes + 8, 8);
    size_t stride = gge2 ? 40u : 32u, expected;
    if ((!gge1 && !gge2) || !isfinite(spacing) || spacing < 0.0 ||
        ckd_mul(&expected, (size_t)count, stride) || ckd_add(&expected, expected, 16u) ||
        encoded_len != expected)
        return -EINVAL;
    if (!count) {
        if (!width || !height || width > 16384u || height > 16384u)
            return -EINVAL;
        *out = (struct gb_glass_build){.width = width, .height = height, .empty = true};
        return 0;
    }
    struct gb_glass_element *elems = calloc(count, sizeof(*elems));
    if (!elems)
        return -ENOMEM;
    for (uint32_t i = 0; i < count; ++i) {
        double vals[5] = {0.0, 0.0, 0.0, 0.0, -1.0};
        memcpy(vals, bytes + 16u + (size_t)i * stride, stride);
        double corner = vals[4];
        if (!isfinite(corner) || (corner < 0.0 && corner != -1.0)) {
            free(elems);
            return -EINVAL;
        }
        double r = corner >= 0.0 ? corner * scale : radius;
        elems[i] = (struct gb_glass_element){
            .x = frame[0] + vals[0] * scale,
            .y = frame[1] + vals[1] * scale,
            .w = vals[2] * scale,
            .h = vals[3] * scale,
            .radius = r < 0.0 ? fmin(vals[2], vals[3]) * scale * 0.5 : r,
        };
    }
    int rc = gb_glass_build_group(out, width, height, elems, count, elems[0].radius, style, dark,
                                  active, spacing * scale, scale);
    free(elems);
    return rc;
}

void gb_glass_build_crop(struct gb_glass_build *plan, uint32_t crop_out[4])
{
    memset(crop_out, 0, 16);
    if (!plan || plan->empty || !plan->draw_count)
        return;
    int64_t w = (int64_t)plan->width, h = (int64_t)plan->height;
    int64_t lo[2] = {w, h}, hi[2] = {0, 0};

    for (uint32_t di = 0; di < plan->draw_count; ++di) {
        const struct gb_glass_build_draw *d = &plan->draws[di];
        bool in_cap = d->stage == STAGE_CAPTURE;
        if (!in_cap && d->stage != STAGE_KEY && d->stage != STAGE_FINAL)
            continue;
        float taps[8] = {};
        if (in_cap && d->shader < GB_GLASS_COPY)
            memcpy(taps, d->fbuf1, 32);

        for (unsigned axis = 0; axis < 2; ++axis) {
            double size_d = axis ? (double)h : (double)w;
            int64_t size_i = axis ? h : w;
            double min_c = INFINITY, max_c = -INFINITY;
            for (uint32_t ii = 0; ii < d->idx_count; ++ii) {
                uint16_t vi = d->indices[ii];
                float v[8];
                memcpy(v, d->verts + (size_t)vi * 48u, 32);
                double coord = in_cap ? ((double)v[4 + axis] * (double)d->vbuf3[axis] +
                                         (double)d->vbuf3[2 + axis]) *
                                            size_d
                                      : (double)v[axis];
                if (coord < min_c)
                    min_c = coord;
                if (coord > max_c)
                    max_c = coord;
            }
            int64_t a, b;
            if (in_cap) {
                double max_tap = 0.0;
                if (d->shader < GB_GLASS_COPY) {
                    for (unsigned ti = axis; ti < 8; ti += 2) {
                        double at = fabs((double)taps[ti]);
                        if (at > max_tap)
                            max_tap = at;
                    }
                }
                double pad = max_tap * size_d + 1.0;
                a = (int64_t)floor(min_c - pad);
                b = (int64_t)ceil(max_c + pad);
            } else {
                int64_t sc_lo = d->scissor[axis];
                int64_t sc_hi = (int64_t)d->scissor[axis] + d->scissor[axis + 2];
                int64_t fa = (int64_t)floor(min_c) - 1;
                int64_t fb = (int64_t)ceil(max_c) + 1;
                a = fa > sc_lo ? fa : sc_lo;
                b = fb < sc_hi ? fb : sc_hi;
            }
            int64_t ca = a > 0 ? a : 0;
            int64_t cb = b < size_i ? b : size_i;
            if (ca < lo[axis])
                lo[axis] = ca;
            if (cb > hi[axis])
                hi[axis] = cb;
        }
    }

    if (lo[0] >= hi[0] || lo[1] >= hi[1]) {
        plan->empty = true;
        return;
    }
    int64_t x = lo[0] & ~INT64_C(1), y = lo[1] & ~INT64_C(1);
    int64_t rx1 = (hi[0] + 1) & ~INT64_C(1), ry1 = (hi[1] + 1) & ~INT64_C(1);
    if (rx1 > w)
        rx1 = w;
    if (ry1 > h)
        ry1 = h;
    int64_t rw = rx1 - x, rh = ry1 - y;
    if (rw <= 0 || rh <= 0) {
        plan->empty = true;
        return;
    }

    for (uint32_t di = 0; di < plan->draw_count; ++di) {
        struct gb_glass_build_draw *d = &plan->draws[di];
        if (d->stage != STAGE_KEY && d->stage != STAGE_FINAL)
            continue;
        d->viewport[0] -= (float)x;
        d->viewport[1] -= (float)y;
        int64_t sx = d->scissor[0], sy = d->scissor[1];
        int64_t sw = d->scissor[2], sh = d->scissor[3];
        int64_t left = x > sx ? x : sx;
        int64_t top = y > sy ? y : sy;
        int64_t l_rel = left - x > 0 ? left - x : 0;
        int64_t t_rel = top - y > 0 ? top - y : 0;
        if (l_rel > rw)
            l_rel = rw;
        if (t_rel > rh)
            t_rel = rh;
        int64_t r_end = (x + rw < sx + sw ? x + rw : sx + sw) - left;
        int64_t b_end = (y + rh < sy + sh ? y + rh : sy + sh) - top;
        d->scissor[0] = (int32_t)l_rel;
        d->scissor[1] = (int32_t)t_rel;
        d->scissor[2] = (int32_t)(r_end > 0 ? r_end : 0);
        d->scissor[3] = (int32_t)(b_end > 0 ? b_end : 0);
    }

    plan->width = (uint32_t)rw;
    plan->height = (uint32_t)rh;
    crop_out[0] = (uint32_t)x;
    crop_out[1] = (uint32_t)y;
    crop_out[2] = (uint32_t)rw;
    crop_out[3] = (uint32_t)rh;
}

struct arena_builder {
    uint8_t *data;
    uint32_t size, cap;
    struct arena_span {
        uint32_t offset, len;
    } *spans;
    uint32_t span_count, span_cap;
};

static int arena_store(struct arena_builder *a, const void *bytes, uint32_t len, uint32_t align,
                       uint32_t pair_out[2])
{
    for (uint32_t i = 0; i < a->span_count; ++i) {
        if (a->spans[i].len == len && a->spans[i].offset % align == 0 &&
            memcmp(a->data + a->spans[i].offset, bytes, len) == 0) {
            pair_out[0] = a->spans[i].offset;
            pair_out[1] = len;
            return 0;
        }
    }
    uint32_t pad = (align - (a->size % align)) % align;
    uint32_t need;
    if (ckd_add(&need, a->size, pad) || ckd_add(&need, need, len))
        return -EOVERFLOW;
    if (need > a->cap) {
        uint32_t next = a->cap ? a->cap : 4096u;
        while (next < need) {
            if (ckd_mul(&next, next, 2u)) {
                next = need;
                break;
            }
        }
        uint8_t *grown = realloc(a->data, next);
        if (!grown)
            return -ENOMEM;
        a->data = grown;
        a->cap = next;
    }
    if (pad)
        memset(a->data + a->size, 0, pad);
    uint32_t off = a->size + pad;
    memcpy(a->data + off, bytes, len);
    a->size = need;

    if (a->span_count == a->span_cap) {
        uint32_t next = a->span_cap ? a->span_cap * 2u : 32u;
        struct arena_span *grown = realloc(a->spans, (size_t)next * sizeof(*grown));
        if (!grown)
            return -ENOMEM;
        a->spans = grown;
        a->span_cap = next;
    }
    a->spans[a->span_count++] = (struct arena_span){off, len};
    pair_out[0] = off;
    pair_out[1] = len;
    return 0;
}

static uint32_t bit_length_u32(uint32_t x)
{
    return x ? (uint32_t)(32 - __builtin_clz(x)) : 0u;
}

int gb_glass_build_pack(const struct gb_glass_build *plan, uint8_t **bytes_out, size_t *size_out)
{
    if (!plan || !bytes_out || !size_out)
        return -EINVAL;
    if (plan->empty || !plan->draw_count) {
        uint8_t *buf = calloc(1, 88);
        if (!buf)
            return -ENOMEM;
        memcpy(buf, "GGL1\3\0\0\0", 8);
        memcpy(buf + 8, &plan->width, 4);
        memcpy(buf + 12, &plan->height, 4);
        uint32_t flags = 2u;
        memcpy(buf + 84, &flags, 4);
        *bytes_out = buf;
        *size_out = 88u;
        return 0;
    }

    /* Locate first target draw (STAGE_KEY or STAGE_FINAL) for shared grid centering. */
    const struct gb_glass_build_draw *first_target = nullptr;
    uint32_t cap_n = 0, sdf_n = 0, key_n = 0, final_n = 0;
    for (uint32_t i = 0; i < plan->draw_count; ++i) {
        const struct gb_glass_build_draw *d = &plan->draws[i];
        if (d->stage == STAGE_CAPTURE)
            cap_n++;
        else if (d->stage == STAGE_SDF)
            sdf_n++;
        else if (d->stage == STAGE_KEY) {
            if (!first_target)
                first_target = d;
            key_n++;
        } else {
            if (!first_target)
                first_target = d;
            final_n++;
        }
    }
    if (!first_target)
        return -EINVAL;

    float vx = first_target->viewport[0], vy = first_target->viewport[1];
    float full_w = first_target->viewport[2], full_h = first_target->viewport[3];
    uint32_t pw = 1u << bit_length_u32(plan->width - 1u);
    uint32_t ph = 1u << bit_length_u32(plan->height - 1u);
    float target_proj[16] = {};
    target_proj[0] = 2.f / (float)pw;
    target_proj[5] = -2.f / (float)ph;
    target_proj[15] = 1.f;
    float capture_space[4] = {full_w, full_h, vx == 0.f ? 0.f : -vx, vy == 0.f ? 0.f : -vy};
    const float zero_f2[2] = {0.f, 0.f};
    const uint16_t one_h = 0x3c00;

    int shift_x = 23 - (int)bit_length_u32((uint32_t)((int)full_w - 1));
    int shift_y = 23 - (int)bit_length_u32((uint32_t)((int)full_h - 1));
    double center_x = (double)pw * 0.5 - (double)vx;
    double center_y = (double)ph * 0.5 - (double)vy;

    struct arena_builder arena = {};
    uint32_t total_draws = cap_n + sdf_n + key_n + final_n;
    uint8_t *records = calloc(total_draws, 96u);
    if (!records)
        return -ENOMEM;

    int rc = 0;
    uint32_t rec_idx = 0;
    for (unsigned pass = 0; pass < 4 && !rc; ++pass) {
        enum draw_stage st = (enum draw_stage)pass;
        for (uint32_t i = 0; i < plan->draw_count && !rc; ++i) {
            const struct gb_glass_build_draw *d = &plan->draws[i];
            if (d->stage != st)
                continue;
            bool is_target = (st == STAGE_KEY || st == STAGE_FINAL);
            uint32_t vpair[2], ipair[2], u0[2], u1[2], u2[2], u3[2], u4[2];
            uint32_t vbytes = d->vert_count * 48u;
            if (is_target) {
                uint8_t *centered = malloc(vbytes);
                if (!centered) {
                    rc = -ENOMEM;
                    break;
                }
                memcpy(centered, d->verts, vbytes);
                for (uint32_t vi = 0; vi < d->vert_count; ++vi) {
                    float xy[2];
                    memcpy(xy, centered + (size_t)vi * 48u, 8);
                    double sx = ldexp((double)xy[0], shift_x);
                    double lx = floor(sx);
                    double rx = lx + ((lx != sx && fmod(lx, 2.0) == 0.0) ? 1.0 : 0.0);
                    xy[0] = (float)(ldexp(rx, -shift_x) - center_x);

                    double sy = ldexp((double)xy[1], shift_y);
                    double ly = floor(sy);
                    double ry = ly + ((ly != sy && fmod(ly, 2.0) == 0.0) ? 1.0 : 0.0);
                    xy[1] = (float)(ldexp(ry, -shift_y) - center_y);
                    memcpy(centered + (size_t)vi * 48u, xy, 8);
                }
                rc = arena_store(&arena, centered, vbytes, 4u, vpair);
                free(centered);
            } else {
                rc = arena_store(&arena, d->verts, vbytes, 4u, vpair);
            }
            if (!rc)
                rc = arena_store(&arena, d->indices, d->idx_count * 2u, 2u, ipair);
            if (!rc)
                rc = arena_store(&arena, is_target ? target_proj : d->vbuf2, 64u, 256u, u0);
            if (!rc)
                rc = arena_store(&arena, d->vbuf3, 32u, 256u, u1);
            if (!rc)
                rc = arena_store(&arena, d->fbuf1, d->fbuf1_len, 256u, u2);
            if (!rc)
                rc =
                    arena_store(&arena, st == STAGE_CAPTURE ? (const void *)capture_space : zero_f2,
                                st == STAGE_CAPTURE ? 16u : 8u, 256u, u3);
            if (!rc)
                rc = arena_store(&arena, &one_h, 2u, 256u, u4);
            if (rc)
                break;

            uint8_t *rec = records + (size_t)rec_idx++ * 96u;
            uint32_t head6[6] = {(uint32_t)d->shader,     d->idx_count,
                                 (uint32_t)d->scissor[0], (uint32_t)d->scissor[1],
                                 (uint32_t)d->scissor[2], (uint32_t)d->scissor[3]};
            float vp4[4] = {is_target ? 0.f : d->viewport[0], is_target ? 0.f : d->viewport[1],
                            is_target ? (float)pw : d->viewport[2],
                            is_target ? (float)ph : d->viewport[3]};
            uint32_t tail14[14] = {vpair[0], vpair[1], ipair[0], ipair[1], u0[0], u0[1], u1[0],
                                   u1[1],    u2[0],    u2[1],    u3[0],    u3[1], u4[0], u4[1]};
            memcpy(rec + 0, head6, 24);
            memcpy(rec + 24, vp4, 16);
            memcpy(rec + 40, tail14, 56);
        }
    }

    if (rc) {
        free(records);
        free(arena.data);
        free(arena.spans);
        return rc;
    }

    bool has_ext = plan->has_sdf || key_n > 0;
    size_t header_bytes = has_ext ? 112u : 88u;
    size_t rec_bytes = (size_t)total_draws * 96u;
    size_t total_bytes = header_bytes + rec_bytes + arena.size;
    uint8_t *out = malloc(total_bytes);
    if (!out) {
        free(records);
        free(arena.data);
        free(arena.spans);
        return -ENOMEM;
    }

    memcpy(out, "GGL1\3\0\0\0", 8);
    uint32_t dims[12] = {
        plan->width,
        plan->height,
        plan->has_capture ? plan->cap_tex_w : 0u,
        plan->has_capture ? plan->cap_tex_h : 0u,
        plan->has_capture ? plan->cap_ext_w : 0u,
        plan->has_capture ? plan->cap_ext_h : 0u,
        plan->has_pyramid ? plan->pyr_w : 0u,
        plan->has_pyramid ? plan->pyr_h : 0u,
        plan->has_pyramid ? plan->pyr_mips : 0u,
        cap_n,
        final_n,
        arena.size,
    };
    memcpy(out + 8, dims, 48);
    if (plan->has_pyramid)
        memcpy(out + 56, plan->pyr_copy, 28);
    else
        memset(out + 56, 0, 28);
    uint32_t flags = has_ext ? 1u : 0u;
    memcpy(out + 84, &flags, 4);
    if (has_ext) {
        uint32_t ext[6] = {
            plan->has_sdf ? plan->sdf_tex_w : 0u,
            plan->has_sdf ? plan->sdf_tex_h : 0u,
            plan->has_sdf ? plan->sdf_ext_w : 0u,
            plan->has_sdf ? plan->sdf_ext_h : 0u,
            sdf_n,
            key_n,
        };
        memcpy(out + 88, ext, 24);
    }
    memcpy(out + header_bytes, records, rec_bytes);
    if (arena.size)
        memcpy(out + header_bytes + rec_bytes, arena.data, arena.size);

    free(records);
    free(arena.data);
    free(arena.spans);
    *bytes_out = out;
    *size_out = total_bytes;
    return 0;
}
