#include "include/core/SkRegion.h"
#include "material/panel.h"
#include "src/core/SkTaskGroup.h"
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <thread>
#include <vector>

namespace
{

struct free_sized_ctx {
    size_t bytes;
};

static void release_sized_buffer(const void *ptr, void *ctx)
{
    auto *info = static_cast<free_sized_ctx *>(ctx);
    size_t n = info ? info->bytes : 0;
    delete info;
    if (ptr)
        free_sized(const_cast<void *>(ptr), n);
}

static sk_sp<SkData> adopt_sized_data(void *ptr, size_t bytes)
{
    auto *ctx = new (std::nothrow) free_sized_ctx{bytes};
    if (!ctx) {
        free_sized(ptr, bytes);
        return nullptr;
    }
    auto data = SkData::MakeWithProc(ptr, bytes, release_sized_buffer, ctx);
    if (!data)
        return nullptr;
    return data;
}

#include "glass_raster.h"

static constexpr char kGlassBindings[] = R"(
uniform shader pyramid;
uniform shader original;
uniform shader sdf_glass;

uniform float4 u_elem_box[8];
uniform float4 u_elem_shape[8];
uniform float4 u_mip_rects[16];
uniform float4 u_p[14];
uniform float4 u_opt[14];
float near_half(float d) {
    float unit = exp2(10.0-floor(log2(max(abs(d),0.00006103515625))));
    float x=abs(d)*unit;
    float k=floor(x+0.5);
    if (k-x==0.5 && k-floor(k*0.5)*2.0==1.0) k-=1.0;
    return (d<0.0?-k:k)/unit;
}

float4 sample_pyramid(float2 uv, float lod);

float4 get_mip_rect(int lv) {
    float4 r = u_mip_rects[0];
    if (lv <= 6) {
        float level = float(lv);
        float2 size = r.xy * exp2(-level);
        if (lv == 0) return r;
        if (lv == 1) return float4(size, r.y, 0.0);
        return float4(size, 1.5*r.y - 2.0*size.y, 0.5*r.x);
    }
    for (int i = 7; i < 16; ++i) {
        if (i == lv)
            r = u_mip_rects[i];
    }
    return r;
}

float4 sample_mip_level(float2 uv_clamped, int lv) {
    float4 rect = get_mip_rect(lv);
    float2 tc = clamp(uv_clamped * rect.xy, float2(0.5), rect.xy - 0.5) + rect.wz;
    return float4(pyramid.eval(tc));
}


)";

// Embed the same body that the software path compiles as short-vector
// expressions. The renderer is built with Clang and libc++ for both targets.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wc23-extensions"
static constexpr char kGlassBody[] = {
#embed "../material/shaders/lg_optics.inc" suffix(, )
#embed "../material/shaders/lg_shape.inc" suffix(, )
#embed "glass.sksl"
};
#pragma clang diagnostic pop

struct glass_effect_prog {
    sk_sp<SkRuntimeEffect> effect;
    sk_sp<SkShader> dummy_raw;
    size_t off_box = 0, off_shape = 0, off_mips = 0, off_p = 0, off_opt = 0;
    int idx_pyr = -1, idx_sdf_glass = -1, idx_original = -1;
    bool ok = false;
};

static const glass_effect_prog &get_glass_prog()
{
    static const glass_effect_prog prog = []() {
        glass_effect_prog g;
        SkString program(kGlassBindings);
        program.append(kGlassBody, sizeof(kGlassBody));
        auto res = SkRuntimeEffect::MakeForShader(program);
        if (!res.effect)
            return g;
        const auto *ub = res.effect->findUniform("u_elem_box");
        const auto *us = res.effect->findUniform("u_elem_shape");
        const auto *um = res.effect->findUniform("u_mip_rects");
        const auto *up = res.effect->findUniform("u_p");
        const auto *uo = res.effect->findUniform("u_opt");
        const auto *cp = res.effect->findChild("pyramid");
        const auto *cg = res.effect->findChild("sdf_glass");
        const auto *co = res.effect->findChild("original");
        if (!ub || !us || !um || !up || !uo || !cp || !cg || !co || ub->sizeInBytes() != 8 * 16 ||
            us->sizeInBytes() != 8 * 16 || um->sizeInBytes() != 16 * 16 ||
            up->sizeInBytes() != 14 * 16 || uo->sizeInBytes() != sizeof(wm_optical_packet))
            return g;

        static const uint8_t one_px[4] = {0, 0, 0, 255};
        auto data = SkData::MakeWithCopy(one_px, sizeof(one_px));
        auto img = SkImages::RasterFromData(
            SkImageInfo::Make(1, 1, kRGBA_8888_SkColorType, kUnpremul_SkAlphaType), std::move(data),
            4);
        if (!img)
            return g;
        g.dummy_raw = img->makeRawShader(SkSamplingOptions(SkFilterMode::kLinear));
        if (!g.dummy_raw)
            return g;

        g.effect = std::move(res.effect);
        g.off_box = ub->offset;
        g.off_shape = us->offset;
        g.off_mips = um->offset;
        g.off_p = up->offset;
        g.off_opt = uo->offset;
        g.idx_pyr = cp->index;
        g.idx_original = co->index;
        g.idx_sdf_glass = cg->index;
        g.ok = true;
        return g;
    }();
    return prog;
}

} // namespace

struct material_pyramid_asset {
    sk_sp<SkImage> image, base;
    sk_sp<SkShader> raw_shader, original;
    int32_t origin[2]{};
    size_t bytes = 0;
    uint32_t levels = 0;
    float mip_rects[WM_PANEL_MAX_MIP_LEVELS][4]{};
    float uv_scale[2]{};
    float uv_bias[2]{};
    float blur_texel_scale = 0.f;

    uint64_t revision = 0;
    wm_panel_capture capture{};

    bool matches(uint64_t id, const wm_panel_capture &next) const
    {
        return id == revision && !std::memcmp(&capture, &next, sizeof(capture));
    }
};

// A full baked layer is optional. If it will not fit, keep just these
// constants and a bounded tile allowance. The plan retains all samplers.
struct glass_tile {
    wm_optical_packet optics;
    float control[14][4], boxes[8][4], shapes[8][4];
    int capacity;
};

static glass_raster raster_job(const glass_tile &input, const material_pyramid_asset *pyr,
                               const SkImage *field)
{
    glass_raster job{};
    if (pyr) {
        job.original.bind(pyr->base.get());
        job.pyramid.bind(pyr->image.get());
        std::memcpy(job.u_mip_rects, pyr->mip_rects, sizeof(job.u_mip_rects));
    }
    job.sdf_glass.bind(field);
    std::memcpy(job.u_p, input.control, sizeof(job.u_p));
    std::memcpy(job.u_opt, input.optics.rows, sizeof(job.u_opt));
    std::memcpy(job.u_elem_box, input.boxes, sizeof(job.u_elem_box));
    std::memcpy(job.u_elem_shape, input.shapes, sizeof(job.u_elem_shape));
    return job;
}

struct material_cluster_draw {
    SkIRect bounds{};
    sk_sp<SkShader> shader;
    sk_sp<SkImage> field;
    std::shared_ptr<const glass_tile> tile;
    int32_t field_origin[2]{};
    size_t bytes = 0;
    bool responding = false;
};

struct material_face_plan {
    wm_panel_plan panel{};
    std::shared_ptr<const material_pyramid_asset> pyramid;
    std::vector<material_cluster_draw> clusters;
    size_t bytes_used = 0;
    uint32_t lifted = UINT32_MAX; // Paint ordinal, independent of the lens index.
    float lift_x = 0, lift_y = 0, zoom = 1.f;
    bool software = false, cached_sdf = false;

    ~material_face_plan()
    {
        wm_panel_plan_free(&panel);
    }
};

static int build_sdf_field(const wm_panel_plan &panel, uint32_t cluster_idx, size_t budget,
                           material_cluster_draw &draw)
{
    uint32_t size[2] = {};
    uint16_t *rgba16f = nullptr;
    size_t bytes = 0;
    int r = wm_panel_cluster_raster_sdf(&panel, cluster_idx, budget, glass_dispatch,
                                        draw.field_origin, size, &rgba16f, &bytes);
    if (r)
        return r;
    auto data = adopt_sized_data(rgba16f, bytes);
    if (!data)
        return -ENOMEM;
    draw.field = SkImages::RasterFromData(
        SkImageInfo::Make((int)size[0], (int)size[1], kRGBA_F16_SkColorType, kUnpremul_SkAlphaType),
        std::move(data), (size_t)size[0] * 8u);
    if (!draw.field)
        return -ENOMEM;
    draw.bytes += bytes;
    return 0;
}

static void pack_element(const wm_panel_resolved_elem &e, float box[4], float shape[4])
{
    box[0] = e.cx;
    box[1] = e.cy;
    box[2] = e.hw;
    box[3] = e.hh;
    shape[0] = e.corner_radius;
    shape[1] = e.circular_x;
    shape[2] = e.circular_y;
    shape[3] = e.circular_x == 1.f && e.circular_y == 1.f ? 1.f : 0.f;
}

// The highlight mesh has straight bands and four curved corner patches.
// Metal rasterizes positions on an eight-bit subpixel grid, but interpolates
// the original point coordinates. Reconstruct that piecewise affine map
// once for a single control, reusing otherwise unused inline element slots.
static void pack_highlight_grid(const wm_panel_resolved_elem &e, float px, float boxes[8][4])
{
    auto snap = [](double x) { return std::nearbyint(x * 256.) / 256.; };
    double radius = e.corner_radius;
    double extent = (e.circular_x == 1.f && e.circular_y == 1.f) ? radius : radius * 1.528665;
    for (unsigned axis = 0; axis < 2; ++axis) {
        double c = axis ? e.cy : e.cx, h = axis ? e.hh : e.hw;
        double split = std::max(0., h - extent), outer = h + 9. * px;
        double a = c - outer, b = c - split, d = c + split, f = c + outer;
        double left = snap(a), lo = snap(b), hi = snap(d), right = snap(f);
        double l = b - lo, r = d - hi;
        boxes[1][axis] = (float)lo;
        boxes[1][axis + 2] = (float)hi;
        boxes[2][axis] = (float)l;
        boxes[2][axis + 2] = (float)r;
        boxes[3][axis] = lo > left ? (float)((l - (a - left)) / (lo - left)) : 0.f;
        boxes[3][axis + 2] = right > hi ? (float)(((f - right) - r) / (right - hi)) : 0.f;
        boxes[4][axis] = hi > lo ? (float)((r - l) / (hi - lo)) : 0.f;
        // The refracting pass extends just one point beyond the shape.
        double oa = c - (h + px), ob = c + (h + px);
        double sa = snap(oa), sb = snap(ob);
        boxes[5][axis] = lo > sa ? (float)((l - (oa - sa)) / (lo - sa)) : 0.f;
        boxes[5][axis + 2] = sb > hi ? (float)(((ob - sb) - r) / (sb - hi)) : 0.f;
        boxes[6][axis] = (float)sa;
        boxes[6][axis + 2] = (float)sb;
    }
}

static int material_face_build(const gb_text_geometry &target, const gb_paint_frame *frame,
                               const material_face_plan *old_plan, size_t budget,
                               std::shared_ptr<const material_face_plan> &out,
                               size_t *already_charged = nullptr)
{
    out.reset();
    // A retained visual owns its samplers until publication. When the
    // service has reserved that visual, only newly allocated storage
    // counts toward the remaining workspace. Report the full charge
    // on the successor so it can outlive the old plan.
    auto share = [&](size_t bytes) {
        if (!already_charged || bytes > SIZE_MAX - budget)
            return false;
        *already_charged += bytes;
        budget += bytes;
        return true;
    };
    const auto &face = target.face;
    if (!face.material.kind)
        return 0;
    if (budget < sizeof(material_face_plan))
        return -ENOSPC;

    double ui = face.layout ? gb_scale_factor(face.ui_scale) : 1.;
    double backing_scale = gb_scale_factor(face.backing);
    const gb_material_box *boxes = gb_paint_material_boxes(frame);
    bool controls = gb_material_controls(face.elements);
    uint32_t targets = face.layout            ? gb_paint_material_count(frame)
                       : face.elements.length ? gb_material_rect_count(face.elements)
                                              : 1u;
    uint32_t lenses = controls ? 1u : targets;
    if (!lenses)
        return 0;
    if ((size_t)lenses > (budget - sizeof(material_face_plan)) / sizeof(wm_panel_elem))
        return -ENOSPC;

    // Pick while the inputs are still in the same logical coordinates
    // as the host. Subtracting two rounded device coordinates can shift
    // the closed left edge past a pointer lying exactly on that edge.
    const auto &f = face.feedback;
    uint32_t hover_id = UINT32_MAX, press_id = UINT32_MAX;
    bool hover = f.contact != GB_GLASS_IDLE;
    bool press = f.glow > 0.f || f.lift != 0.f || f.contact == GB_GLASS_DOWN;
    float longest = 0.f, shortest = 0.f, zoom = 1.f;
    double policy = controls ? -1. : (double)face.material.radius * ui;
    std::vector<wm_panel_elem> elems;
    elems.reserve(lenses);
    if (controls) {
        elems.push_back({0, 0, face.width * backing_scale, face.height * backing_scale, -1});
        hover = hover && wm_panel_hit(f.x, f.y, face.width, face.height, face.material.radius);
        press = press &&
                wm_panel_hit(f.press_x, f.press_y, face.width, face.height, face.material.radius);
    }
    // At rest a continuous bar needs no scan of its marked controls.
    for (uint32_t i = 0; i < targets && (!controls || hover || press); ++i) {
        auto b = gb_material_source_rect(&face, boxes, i, ui);
        if (hover || press) {
            double radius = gb_material_corner(b, policy);
            if (hover &&
                wm_panel_hit((double)f.x - b.x, (double)f.y - b.y, b.width, b.height, radius))
                hover_id = i;
            if (press && wm_panel_hit((double)f.press_x - b.x, (double)f.press_y - b.y, b.width,
                                      b.height, radius)) {
                press_id = i;
                // A width of 120 pt changes both the spring and the two
                // light intensities. Preserve that point-space boundary.
                longest = (float)std::max(b.width, b.height);
                shortest = (float)std::min(b.width, b.height);
            }
        }
        if (!controls)
            elems.push_back({b.x * backing_scale, b.y * backing_scale, b.width * backing_scale,
                             b.height * backing_scale,
                             b.radius < 0.0 ? -1.0 : b.radius * backing_scale});
    }
    if (press_id != UINT32_MAX && face.layout &&
        (!f.press_source || boxes[press_id].source != f.press_source - 1))
        press_id = UINT32_MAX;

    auto plan = std::make_shared<material_face_plan>();
    // DMA-BUF frames carry a slot and no shared-memory row stride.
    plan->software = target.stride != 0;
    plan->cached_sdf = face.cached_sdf;
    size_t used = sizeof(material_face_plan);
    double lens_radius = controls ? (double)face.material.radius : policy;
    double def_radius = lens_radius < 0. ? -1. : lens_radius * backing_scale;
    double spacing = gb_material_spacing(face.elements) * ui * backing_scale;

    size_t input_bytes = elems.capacity() * sizeof(wm_panel_elem);
    if (input_bytes > budget - used)
        return -ENOSPC;
    int r = wm_panel_plan_build(&plan->panel, target.pixel_width, target.pixel_height,
                                (uint32_t)face.material.kind, backing_scale,
                                face.material.tint_amount, elems.data(), elems.size(), def_radius,
                                spacing, budget - used - input_bytes);
    std::vector<wm_panel_elem>().swap(elems);
    if (r)
        return r;
    if (!plan->panel.cluster_count)
        return 0;

    size_t plan_arrays = plan->panel.elem_cap_bytes + plan->panel.cluster_cap_bytes;
    if (plan_arrays > budget - used)
        return -ENOSPC;
    used += plan_arrays;

    // Translate original ordinals through culling and clustering. Lift
    // only the selected shape, before choosing the wallpaper crop.
    float px = (float)backing_scale;
    wm_panel_resolved_elem hover_control{}, press_control{};
    wm_panel_resolved_elem *hovered = nullptr, *pressed = nullptr;
    if (controls) {
        auto resolve = [&](uint32_t i) {
            auto b = gb_material_source_rect(&face, boxes, i, ui);
            return wm_panel_control(b.x, b.y, b.width, b.height, b.radius, backing_scale, i);
        };
        if (press_id != UINT32_MAX) {
            press_control = resolve(press_id);
            pressed = &press_control;
        }
        if (hover_id != UINT32_MAX) {
            if (hover_id == press_id)
                hovered = pressed;
            else {
                hover_control = resolve(hover_id);
                hovered = &hover_control;
            }
        }
    } else if (hover_id != UINT32_MAX || press_id != UINT32_MAX) {
        for (uint32_t i = 0; i < plan->panel.elem_count; ++i) {
            uint32_t ordinal = plan->panel.elems[i].ordinal;
            if (ordinal == hover_id)
                hovered = &plan->panel.elems[i];
            if (ordinal == press_id)
                pressed = &plan->panel.elems[i];
        }
    }
    if (pressed) {
        zoom = gb_glass_zoom(longest, f.lift);
        wm_panel_zoom(pressed, zoom);
        if (face.interactive && zoom != 1.f && (face.layout || !face.elements.length)) {
            plan->lifted = pressed->ordinal;
            plan->lift_x = pressed->cx;
            plan->lift_y = pressed->cy;
            plan->zoom = zoom;
        }
    }

    /* Build or reuse the output-aligned wallpaper mip-pyramid when bound. */
    if (face.backdrop.revision != 0 && face.backdrop.fd >= 0 && face.backdrop.wall_px_w &&
        face.backdrop.wall_px_h && face.backdrop.wall_wl_w && face.backdrop.wall_wl_h &&
        target.pixel_width && target.pixel_height && face.width && face.height) {
        auto mapping = gb_backdrop_map(&face.backdrop, face.backing, face.width, face.height,
                                       target.pixel_width, target.pixel_height);
        wm_panel_capture capture{};
        bool interactive = controls ? targets != 0 : face.interactive || f.contact || f.glow > 0.f;
        r = wm_panel_capture_prepare(&capture, &plan->panel, interactive, face.backdrop.wall_px_w,
                                     face.backdrop.wall_px_h, mapping.x, mapping.y, mapping.sx,
                                     mapping.sy);
        if (r)
            return r;
        if (old_plan && old_plan->pyramid &&
            old_plan->pyramid->matches(face.backdrop.revision, capture)) {
            if (!share(old_plan->pyramid->bytes) && old_plan->pyramid->bytes > budget - used)
                return -ENOSPC;
            plan->pyramid = old_plan->pyramid;
            used += plan->pyramid->bytes;
        } else {
            if (sizeof(material_pyramid_asset) > budget - used)
                return -ENOSPC;
            auto asset = std::make_shared<material_pyramid_asset>();
            wm_panel_pyramid raw_pyr{};
            r = wm_panel_pyramid_build(
                &raw_pyr, &capture, face.backdrop.fd, face.crop.rect.x1 ? &face.crop : nullptr,
                budget - used - sizeof(material_pyramid_asset), glass_dispatch);
            if (r)
                return r;
            if (raw_pyr.rgba && raw_pyr.levels > 0) {
                size_t pbytes = raw_pyr.rgba_bytes;
                asset->bytes = pbytes + sizeof(material_pyramid_asset);
                asset->levels = raw_pyr.levels;
                std::memcpy(asset->mip_rects, raw_pyr.mip_rects, sizeof(asset->mip_rects));
                std::memcpy(asset->uv_scale, raw_pyr.uv_scale, sizeof(asset->uv_scale));
                std::memcpy(asset->uv_bias, raw_pyr.uv_bias, sizeof(asset->uv_bias));
                asset->blur_texel_scale = raw_pyr.blur_texel_scale;
                asset->revision = face.backdrop.revision;
                asset->capture = capture;

                uint32_t aw = raw_pyr.atlas_w, ah = raw_pyr.atlas_h;
                uint8_t *rgba_ptr = raw_pyr.rgba;
                raw_pyr.rgba = nullptr;
                raw_pyr.rgba_bytes = 0;

                auto data = adopt_sized_data(rgba_ptr, pbytes);
                if (!data)
                    return -ENOMEM;
                if (raw_pyr.original[2]) {
                    auto *rect = raw_pyr.original;
                    size_t bytes = (size_t)rect[2] * (size_t)rect[3] * 4u;
                    auto base = SkImages::RasterFromData(
                        SkImageInfo::Make(rect[2], rect[3], kRGBA_8888_SkColorType,
                                          kUnpremul_SkAlphaType),
                        SkData::MakeSubset(data.get(), pbytes - bytes, bytes),
                        (size_t)rect[2] * 4u);
                    if (!base)
                        return -ENOMEM;
                    asset->base = base;
                    asset->original =
                        base->makeRawShader(SkSamplingOptions(SkFilterMode::kNearest));
                    if (!asset->original)
                        return -ENOMEM;
                    asset->origin[0] = rect[0];
                    asset->origin[1] = rect[1];
                }
                auto format = raw_pyr.half_float ? kRGBA_F16_SkColorType : kRGBA_8888_SkColorType;
                auto info = SkImageInfo::Make((int)aw, (int)ah, format, kUnpremul_SkAlphaType);
                asset->image = SkImages::RasterFromData(info, std::move(data), info.minRowBytes());
                if (!asset->image)
                    return -ENOMEM;
                asset->raw_shader =
                    asset->image->makeRawShader(SkSamplingOptions(SkFilterMode::kLinear));
                if (!asset->raw_shader)
                    return -ENOMEM;

                used += asset->bytes;
                plan->pyramid = std::move(asset);
            } else {
                wm_panel_pyramid_free(&raw_pyr);
            }
        }
    }

    // An adaptive frame keeps the resting lens. A hover and a fading press
    // can occupy two distant controls. Replace just those pixels, with a
    // two-pixel guard for the antialiasing derivative. On a full redraw or
    // under memory pressure the same shader can cover the whole bar once.
    wm_panel_cluster patches[2]{};
    uint32_t patch_count = 0;
    if (controls && already_charged) {
        auto append = [&](const wm_panel_resolved_elem &e) {
            SkIRect rect = SkRect::MakeLTRB(e.cx - e.hw - 2.f, e.cy - e.hh - 2.f, e.cx + e.hw + 2.f,
                                            e.cy + e.hh + 2.f)
                               .roundOut();
            const auto &bar = plan->panel.clusters[0];
            if (!rect.intersect(SkIRect::MakeLTRB(bar.x0, bar.y0, bar.x1, bar.y1)))
                return;
            if (patch_count) {
                auto &a = patches[0];
                SkIRect previous = SkIRect::MakeLTRB(a.x0, a.y0, a.x1, a.y1);
                if (SkIRect::Intersects(rect, previous)) {
                    rect.join(previous);
                    --patch_count;
                }
            }
            patches[patch_count++] = {0, 1, rect.left(), rect.top(), rect.right(), rect.bottom()};
        };
        if (hovered)
            append(*hovered);
        if (pressed && pressed != hovered && f.glow > 0.f)
            append(*pressed);
    }
    const uint32_t surfaces = plan->panel.cluster_count;
    auto cluster = [&](uint32_t i) -> const wm_panel_cluster & {
        return i < surfaces ? plan->panel.clusters[i] : patches[i - surfaces];
    };

    // Reserve the cheaper representation of every remaining cluster before
    // retaining an optional raster. An earlier cache hit must not starve a
    // later field or force an all-or-nothing rebuild.
    constexpr size_t u_size = (8 + 8 + 16 + 14 + 14) * 16;
    auto minimum = [&](uint32_t index) {
        const auto &c = cluster(index);
        size_t area = (size_t)(c.x1 - c.x0) * (size_t)(c.y1 - c.y0);
        size_t payload = plan->software ? std::min(area * 4u, sizeof(glass_tile) + 4u) : u_size;
        if (c.count > WM_PANEL_MAX_INLINE_ELEMS) {
            size_t field = wm_panel_field_bytes(&plan->panel, index);
            if (field > SIZE_MAX - payload)
                return SIZE_MAX;
            payload += field;
        }
        return payload;
    };
    if (patch_count) {
        size_t need = (size_t)(1 + patch_count) * sizeof(material_cluster_draw);
        for (uint32_t i = 0; i <= patch_count; ++i)
            need += minimum(i);
        if (need > budget - used)
            patch_count = 0;
    }
    uint32_t draws = surfaces + patch_count;
    size_t clusters_vec_bytes = (size_t)draws * sizeof(material_cluster_draw);
    if (clusters_vec_bytes > budget - used)
        return -ENOSPC;
    plan->clusters.reserve(draws);
    used += plan->clusters.capacity() * sizeof(material_cluster_draw);
    if (used > budget)
        return -ENOSPC;
    size_t remaining = 0;
    for (uint32_t i = 0; i < draws; ++i) {
        size_t bytes = minimum(i);
        if (bytes > budget - used - remaining)
            return -ENOSPC;
        remaining += bytes;
    }

    const auto &u = plan->panel.u;
    const auto *pyr = plan->pyramid.get();

    wm_optical_packet optics{};
    wm_glass_pack(&optics, &u, px, pyr ? pyr->blur_texel_scale : 0.f,
                  pyr ? (uint32_t)pyr->mip_rects[0][0] : 0,
                  pyr ? (uint32_t)pyr->mip_rects[0][1] : 0);

    bool same_material =
        old_plan && old_plan->software == plan->software &&
        old_plan->cached_sdf == plan->cached_sdf && old_plan->pyramid == plan->pyramid &&
        old_plan->panel.backing_scale == plan->panel.backing_scale &&
        old_plan->panel.kind == plan->panel.kind && !std::memcmp(&old_plan->panel.u, &u, sizeof(u));
    for (uint32_t ci = 0; ci < draws; ++ci) {
        const auto &c = cluster(ci);
        bool use_tex = c.count > WM_PANEL_MAX_INLINE_ELEMS;
        remaining -= minimum(ci);
        size_t allowance = budget - used - remaining;
        material_cluster_draw draw;
        draw.bounds = SkIRect::MakeLTRB(c.x0, c.y0, c.x1, c.y1);
        auto applies = [&](const wm_panel_resolved_elem *e) {
            if (!e)
                return false;
            if (controls)
                return !patch_count || ci >= surfaces;
            const auto *first = plan->panel.elems + c.first;
            return e >= first && e < first + c.count;
        };
        bool hover_here = applies(hovered);
        bool press_here = applies(pressed);
        draw.responding = hover_here || press_here;
        if (old_plan && ci < surfaces && ci < old_plan->panel.cluster_count) {
            const auto &old = old_plan->clusters[ci];
            const auto &before = old_plan->panel.clusters[ci];
            const auto &prev = old_plan->panel.u;
            bool same_geometry =
                old.bounds == draw.bounds && before.count == c.count &&
                old_plan->panel.backing_scale == plan->panel.backing_scale &&
                prev.ovalization == u.ovalization && prev.smoothness == u.smoothness &&
                prev.shadow_offset_y == u.shadow_offset_y &&
                !std::memcmp(old_plan->panel.elems + before.first, plan->panel.elems + c.first,
                             c.count * sizeof(*plan->panel.elems));
            if (same_geometry && same_material && !draw.responding && !old.responding &&
                (share(old.bytes) || old.bytes <= allowance)) {
                plan->clusters.push_back(old);
                used += old.bytes;
                continue;
            }
            if (same_geometry && old.field) {
                draw.field = old.field;
                std::memcpy(draw.field_origin, old.field_origin, sizeof(draw.field_origin));
                draw.bytes = draw.field->imageInfo().computeMinByteSize();
                if (share(draw.bytes))
                    allowance += draw.bytes;
                if (draw.bytes > allowance)
                    return -ENOSPC;
            }
        }
        if (use_tex && !draw.field) {
            r = build_sdf_field(plan->panel, ci, allowance, draw);
            if (r)
                return r;
        }
        glass_tile input{};
        auto &box_arr = input.boxes;
        auto &shape_arr = input.shapes;
        uint32_t inline_n = use_tex ? 0u : c.count;
        for (uint32_t ei = 0; ei < inline_n; ++ei) {
            pack_element(plan->panel.elems[c.first + ei], box_arr[ei], shape_arr[ei]);
        }

        if (inline_n == 1)
            pack_highlight_grid(plan->panel.elems[c.first], px, box_arr);
        auto &p = input.control;
        p[13][2] = plan->cached_sdf ? 1.f : 0.f;
        p[13][3] = target.pixel_height % 2u ? -1.f : 1.f;
        p[0][0] = pyr ? 1.f : 0.f;
        p[0][1] = use_tex ? 1.f : 0.f;
        p[0][2] = (float)inline_n;
        p[0][3] = pyr && pyr->levels > 0 ? (float)(pyr->levels - 1u) : 0.f;
        p[1][0] = u.smoothness;
        p[1][1] = u.ovalization;
        p[1][2] = (float)backing_scale;
        p[1][3] = u.highlight_enabled ? 1.f : 0.f;

        if (pyr) {
            p[2][0] = pyr->uv_scale[0];
            p[2][1] = pyr->uv_scale[1];
            p[2][2] = pyr->uv_bias[0];
            p[2][3] = pyr->uv_bias[1];
        }
        p[3][0] = u.edge_spread;
        p[3][1] = u.edge_amount;
        p[3][2] = u.edge_bias;
        p[4][0] = (float)draw.field_origin[0];
        p[4][1] = (float)draw.field_origin[1];
        p[4][2] = pyr ? (float)pyr->origin[0] : 0.f;
        p[4][3] = pyr ? (float)pyr->origin[1] : 0.f;

        std::memcpy(p[5], wm_glass_highlight_rows[((plan->panel.kind - 1u) & 2u) != 0u], 3 * 16);
        if (hover_here) {
            bool down = f.contact == GB_GLASS_DOWN && pressed == hovered;
            p[3][3] = u.dark ? 0.08f : (down ? -0.08f : -0.04f);
            pack_element(*hovered, p[8], p[9]);
        }
        // The control mask uses only xyz of its shape. Mark controls
        // clipped by a separate, stationary lens in the remaining lane.
        p[9][3] = controls ? 1.f : 0.f;
        if (press_here && f.glow > 0) {
            pack_element(*pressed, p[10], p[11]);
            float wide = longest < 120.f ? 0.75f : std::max(0.f, (160.f - longest) * 0.009375f);
            float spot = longest < 120.f ? 0.2625f : 0.0375f + wide * 0.95f;
            // The light is a child of the lifting control. Its center
            // and radius follow the same transform as the rounded mask.
            float radius = std::min(80.f, 0.75f * shortest) * px * f.spread * zoom;
            const auto &e = *pressed;
            p[12][0] = e.cx + (f.press_x * px - e.cx) * zoom;
            p[12][1] = e.cy + (f.press_y * px - e.cy) * zoom;
            p[12][2] = 1.f / std::max(0.0001f, radius);
            p[12][3] = (101.f / 255.f) * std::round(255.f * spot * f.glow) / 255.f;
            p[13][0] = std::round(255.f * wide * f.glow) / 255.f;
            p[13][1] = u.dark ? 1.f : 1.f / 2.4f;
        }
        size_t available = allowance - draw.bytes;
        size_t area = (size_t)draw.bounds.width() * (size_t)draw.bounds.height();
        if (plan->software) {
            input.optics = optics;
            if (area <= available / 4u) {
                auto job = raster_job(input, pyr, draw.field.get());
                draw.shader = job.bake(c);
                if (!draw.shader)
                    return -ENOMEM;
                draw.bytes += area * 4u;
            } else {
                if (available < sizeof(input) + 4u)
                    return -ENOSPC;
                // Reuse one tile's worth of transient storage per draw.
                size_t pixels = std::min<size_t>(16u * 1024u, (available - sizeof(input)) / 4u);
                input.capacity = (int)pixels;
                draw.tile = std::make_shared<glass_tile>(input);
                draw.bytes += sizeof(input) + pixels * 4u;
            }
            used += draw.bytes;
            plan->clusters.push_back(std::move(draw));
            continue;
        }
        if (u_size > available)
            return -ENOSPC;
        const auto &prog = get_glass_prog();
        if (!prog.ok || prog.effect->uniformSize() != u_size)
            return -EINVAL;
        auto udata = SkData::MakeZeroInitialized(u_size);
        if (!udata)
            return -ENOMEM;
        auto *ubytes = static_cast<uint8_t *>(udata->writable_data());
        std::memcpy(ubytes + prog.off_box, box_arr, sizeof(box_arr));
        std::memcpy(ubytes + prog.off_shape, shape_arr, sizeof(shape_arr));
        if (pyr)
            std::memcpy(ubytes + prog.off_mips, pyr->mip_rects, sizeof(pyr->mip_rects));
        std::memcpy(ubytes + prog.off_p, p, sizeof(p));
        std::memcpy(ubytes + prog.off_opt, &optics, sizeof(optics));

        sk_sp<SkShader> children[3];
        children[prog.idx_original] = pyr && pyr->original ? pyr->original : prog.dummy_raw;
        children[prog.idx_pyr] = pyr ? pyr->raw_shader : prog.dummy_raw;
        children[prog.idx_sdf_glass] =
            draw.field ? draw.field->makeRawShader(SkSamplingOptions(SkFilterMode::kLinear))
                       : prog.dummy_raw;
        if (!children[prog.idx_sdf_glass])
            return -ENOMEM;

        auto raw_sh = prog.effect->makeShader(std::move(udata), children, 3);
        if (!raw_sh)
            return -ENOMEM;
        auto cs_sh = raw_sh->makeWithWorkingColorSpace(SkColorSpace::MakeSRGB());
        if (!cs_sh)
            return -ENOMEM;

        draw.shader = std::move(cs_sh);
        draw.bytes += u_size;
        used += draw.bytes;
        plan->clusters.push_back(std::move(draw));
    }

    plan->bytes_used = used;
    out = std::move(plan);
    return 0;
}

static void draw_material_face(SkCanvas *canvas, const material_face_plan *plan,
                               const SkIRect *clip_rect = nullptr)
{
    if (!canvas || !plan || plan->clusters.empty())
        return;
    SkPaint paint;
    paint.setBlendMode(SkBlendMode::kSrcOver);
    auto draw_piece = [&](const material_cluster_draw &cd, SkIRect draw_box) {
        if (!cd.tile) {
            paint.setShader(cd.shader);
            canvas->drawRect(SkRect::Make(draw_box), paint);
            return;
        }
        auto job = raster_job(*cd.tile, plan->pyramid.get(), cd.field.get());
        int width = std::min(cd.tile->capacity, draw_box.width());
        int height = cd.tile->capacity / width;
        for (int y = draw_box.top(); y < draw_box.bottom();) {
            int y1 = y + std::min(height, draw_box.bottom() - y);
            for (int x = draw_box.left(); x < draw_box.right();) {
                int x1 = x + std::min(width, draw_box.right() - x);
                auto shader = job.bake({0, 0, x, y, x1, y1});
                if (!shader)
                    throw std::bad_alloc();
                paint.setShader(std::move(shader));
                canvas->drawRect(SkRect::MakeLTRB((float)x, (float)y, (float)x1, (float)y1), paint);
                // Release the previous tile before starting its successor.
                paint.setShader(nullptr);
                x = x1;
            }
            y = y1;
        }
    };
    for (size_t i = 0; i < plan->clusters.size(); ++i) {
        const auto &cd = plan->clusters[i];
        SkIRect box = cd.bounds;
        if (clip_rect && !box.intersect(*clip_rect))
            continue;
        if (i == 0 && plan->clusters.size() > plan->panel.cluster_count) {
            // The patches include the optical face. Drawing it twice
            // would darken translucent material over a live background.
            SkRegion rest(box);
            for (size_t j = 1; j < plan->clusters.size(); ++j)
                rest.op(plan->clusters[j].bounds, SkRegion::kDifference_Op);
            for (SkRegion::Iterator it(rest); !it.done(); it.next())
                draw_piece(cd, it.rect());
        } else {
            draw_piece(cd, box);
        }
    }
}
