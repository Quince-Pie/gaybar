/* Included alongside the paragraph engine. The immutable paint stream owns
 * the source identities. Physical draw bounds and caret metadata are ready
 * before any destination-specific damage clip is applied. */
namespace
{
template <class T> T visual_read(const uint8_t *p)
{
    T v;
    std::memcpy(&v, p, sizeof(v));
    return v;
}
constexpr size_t no_visual_clip = SIZE_MAX >> 4;
struct visual_clip {
    SkRect rect;
    SkRRect rrect;
    uint32_t rclip_id = UINT32_MAX;
    uint32_t parent_rclip = UINT32_MAX;
    bool is_rclip = false;
};
struct visual_op {
    const uint8_t *source;
    size_t clip : sizeof(size_t) * 8 - 4;
    size_t integral_fill : 1;
    size_t is_group : 1;
    size_t opaque_backdrop : 1;
    size_t has_phys : 1;
    uint32_t group_bytes = 0;
    gb_damage_rect ink{};
    SkRect rect{};
    size_t text = 0;
};
struct visual_text {
    sk_sp<SkPicture> picture;
    uint32_t unresolved = 0;
};
bool span_equal(gb_bytes a, gb_bytes b)
{
    return a.length == b.length &&
           (!a.length || a.data == b.data || !std::memcmp(a.data, b.data, a.length));
}
bool same_anchor(gb_text_anchor a, gb_text_anchor b)
{
    return a.identity == b.identity && a.byte == b.byte && a.spaces == b.spaces;
}
bool room(size_t count, size_t unit, size_t total, size_t &used)
{
    if (used > total || count > (total - used) / unit)
        return false;
    used += count * unit;
    return true;
}
int32_t physical_edge(double v, uint32_t max)
{
    return (int32_t)std::clamp(v, 0., static_cast<double>(max));
}
gb_damage_rect support(SkRect r, const SkRect *clip, uint32_t w, uint32_t h, bool exact = false)
{
    if (r.isEmpty())
        return {};
    double pad = exact ? 0.0 : 1.0;
    double l = std::floor((double)r.left()) - pad, t = std::floor((double)r.top()) - pad;
    double right = std::ceil((double)r.right()) + pad, b = std::ceil((double)r.bottom()) + pad;
    if (clip) {
        l = std::max(l, std::floor((double)clip->left()) - pad);
        t = std::max(t, std::floor((double)clip->top()) - pad);
        right = std::min(right, std::ceil((double)clip->right()) + pad);
        b = std::min(b, std::ceil((double)clip->bottom()) + pad);
    }
    if (l >= right || t >= b)
        return {};
    int32_t il = physical_edge(l, w), it = physical_edge(t, h);
    int32_t ir = physical_edge(right, w), ib = physical_edge(b, h);
    if (il >= ir || it >= ib)
        return {};
    return {il, it, ir, ib};
}
int rect_of(gb_paint_rect r, double scale, SkRect &rect)
{
    float x, y, right, b;
    if (r.width < 0 || r.height < 0 || !scalar(r.x * scale, &x) || !scalar(r.y * scale, &y) ||
        !scalar((r.x + r.width) * scale, &right) || !scalar((r.y + r.height) * scale, &b))
        return -ERANGE;
    rect = SkRect::MakeLTRB(x, y, right, b);
    return 0;
}
int rclip_of(const gb_paint_rclip &rc, const gb_text_geometry *target, double scale,
             const SkRect *phys_clip, visual_clip &vc)
{
    if (phys_clip) {
        vc.rect = *phys_clip;
    } else {
        float x, y, right, b;
        if (rc.width < 0 || rc.height < 0 || !scalar(rc.x * scale, &x) ||
            !scalar(rc.y * scale, &y) || !scalar((rc.x + rc.width) * scale, &right) ||
            !scalar((rc.y + rc.height) * scale, &b))
            return -ERANGE;
        vc.rect = SkRect::MakeLTRB(x, y, right, b);
    }
    int r = make_rclip_rrect(rc, target, scale, phys_clip != nullptr, vc.rrect);
    if (r)
        return r;
    vc.rclip_id = rc.header.value;
    vc.parent_rclip = rc.parent_rclip;
    vc.is_rclip = true;
    return 0;
}
} // namespace
struct gb_visual {
    const gb_paint_frame *source;
    gb_text_geometry target;
    std::shared_ptr<const material_face_plan> face;
    gb_damage_rect lifted_ink{};
    uint32_t subpixel = 0;
    gb_text_anchor anchor{};
    std::vector<uint8_t> overlays, positions;
    gb_cursor_rect caret{};
    std::vector<visual_op> draws;
    std::vector<visual_text> texts;
    std::vector<visual_clip> clips;
    uint32_t missing = 0;
    size_t charged = sizeof(gb_visual);
};
extern "C" size_t gb_visual_bytes(const gb_visual *v)
{
    return v ? v->charged : 0;
}
extern "C" uint32_t gb_visual_subpixel(const gb_visual *v)
{
    return v ? v->subpixel : 0;
}
extern "C" void gb_visual_destroy(gb_visual **v)
{
    if (v) {
        delete *v;
        *v = nullptr;
    }
}
static bool same_coordinates(const gb_visual *v, const gb_text_geometry *t)
{
    return v && t && v->target.identity == t->identity && v->target.width == t->width &&
           v->target.height == t->height && v->target.scale == t->scale &&
           v->target.pixel_width == t->pixel_width && v->target.pixel_height == t->pixel_height;
}
extern "C" bool gb_visual_same_space(const gb_visual *v, const gb_text_geometry *t)
{
    return same_coordinates(v, t) && v->target.background == t->background &&
           v->target.stride == t->stride;
}
namespace
{
bool same_ime(const gb_visual *v, const gb_render_composition *ime)
{
    gb_text_anchor anchor = ime ? ime->anchor : gb_text_anchor{};
    gb_bytes bytes = ime ? ime->overlays : gb_bytes{};
    return v->positions.size() / 24 == (ime ? ime->count : 0) && same_anchor(v->anchor, anchor) &&
           span_equal({v->overlays.data(), static_cast<uint32_t>(v->overlays.size())}, bytes);
}
const SkRect *clip_rect_of(const gb_visual &v, const visual_op &op)
{
    return op.clip == no_visual_clip ? nullptr : &v.clips[op.clip].rect;
}
void apply_visual_clip(SkCanvas *canvas, const gb_visual &v, size_t clip_idx)
{
    if (clip_idx == no_visual_clip)
        return;
    const auto &vc = v.clips[clip_idx];
    canvas->clipRect(vc.rect, true);
    if (!vc.is_rclip)
        return;
    canvas->clipRRect(vc.rrect, true);
    uint32_t pid = vc.parent_rclip;
    size_t guard = 0;
    while (pid != UINT32_MAX && guard++ < v.clips.size()) {
        bool found = false;
        for (const auto &anc : v.clips) {
            if (anc.is_rclip && anc.rclip_id == pid) {
                canvas->clipRRect(anc.rrect, true);
                pid = anc.parent_rclip;
                found = true;
                break;
            }
        }
        if (!found)
            break;
    }
}
bool equal_clip(const gb_visual &a, size_t ca, const gb_visual &b, size_t cb)
{
    if ((ca == no_visual_clip) != (cb == no_visual_clip))
        return false;
    if (ca == no_visual_clip)
        return true;
    const auto &va = a.clips[ca], &vb = b.clips[cb];
    if (va.rect != vb.rect || va.is_rclip != vb.is_rclip)
        return false;
    if (!va.is_rclip)
        return true;
    if (va.rrect != vb.rrect)
        return false;
    uint32_t pa = va.parent_rclip, pb = vb.parent_rclip;
    size_t guard = 0;
    while (pa != UINT32_MAX && pb != UINT32_MAX && guard++ < 64) {
        const visual_clip *na = nullptr, *nb = nullptr;
        for (const auto &x : a.clips)
            if (x.is_rclip && x.rclip_id == pa) {
                na = &x;
                break;
            }
        for (const auto &y : b.clips)
            if (y.is_rclip && y.rclip_id == pb) {
                nb = &y;
                break;
            }
        if (!na || !nb || na->rrect != nb->rrect)
            return false;
        pa = na->parent_rclip;
        pb = nb->parent_rclip;
    }
    return pa == pb;
}
bool integral_rect(SkRect r)
{
    return std::floor(r.left()) == r.left() && std::floor(r.right()) == r.right() &&
           std::floor(r.top()) == r.top() && std::floor(r.bottom()) == r.bottom();
}
size_t command_bytes_at(const uint8_t *p, size_t rem);
bool group_contains_anchor(const uint8_t *p, size_t n, uint64_t identity)
{
    if (!identity)
        return false;
    for (size_t at = 0; at < n;) {
        size_t step = command_bytes_at(p + at, n - at);
        if (!step)
            break;
        auto h = visual_read<gb_paint_header>(p + at);
        if (h.kind == GB_PAINT_TEXT) {
            const auto t = visual_read<gb_paint_text>(p + at);
            if (t.run && t.run->identity == identity)
                return true;
        } else if (h.kind == GB_PAINT_TEXT_EXT) {
            const auto t = visual_read<gb_paint_text_ext>(p + at);
            if (t.run && t.run->identity == identity)
                return true;
        } else if (h.kind == GB_PAINT_PROVIDER) {
            const auto pr = visual_read<gb_paint_provider>(p + at);
            if (pr.identity == identity)
                return true;
        }
        at += step;
    }
    return false;
}
bool equal_op(const gb_visual &a, const visual_op &x, const gb_visual &b, const visual_op &y,
              bool equal_ime)
{
    if (a.subpixel != b.subpixel || x.is_group != y.is_group ||
        x.opaque_backdrop != y.opaque_backdrop || x.has_phys != y.has_phys)
        return false;
    if (!equal_clip(a, x.clip, b, y.clip))
        return false;
    if (x.has_phys && x.rect != y.rect)
        return false;
    if (x.is_group) {
        if (x.group_bytes != y.group_bytes || std::memcmp(x.source, y.source, x.group_bytes))
            return false;
        if (!equal_ime && (group_contains_anchor(x.source, x.group_bytes, a.anchor.identity) ||
                           group_contains_anchor(y.source, y.group_bytes, b.anchor.identity)))
            return false;
        return true;
    }
    const auto h = visual_read<gb_paint_header>(x.source),
               j = visual_read<gb_paint_header>(y.source);
    if (h.kind != j.kind || h.value != j.value)
        return false;
    if (h.kind == GB_PAINT_TEXT) {
        auto v = visual_read<gb_paint_text>(x.source), w = visual_read<gb_paint_text>(y.source);
        if (v.x != w.x || v.y != w.y || v.width != w.width || v.run->identity != w.run->identity)
            return false;
        if ((v.run->identity == a.anchor.identity || w.run->identity == b.anchor.identity) &&
            !equal_ime)
            return false;
        return v.run == w.run ||
               (span_equal(v.run->text, w.run->text) && span_equal(v.run->profile, w.run->profile));
    }
    if (h.kind == GB_PAINT_TEXT_EXT) {
        auto v = visual_read<gb_paint_text_ext>(x.source),
             w = visual_read<gb_paint_text_ext>(y.source);
        if (v.x != w.x || v.y != w.y || v.width != w.width || v.height != w.height ||
            v.run->identity != w.run->identity || v.marquee_offset != w.marquee_offset ||
            v.marquee_cycle != w.marquee_cycle ||
            std::memcmp(&v.fg_linear, &w.fg_linear, sizeof(v.fg_linear)) ||
            std::memcmp(&v.dec_linear, &w.dec_linear, sizeof(v.dec_linear)))
            return false;
        if ((v.run->identity == a.anchor.identity || w.run->identity == b.anchor.identity) &&
            !equal_ime)
            return false;
        return v.run == w.run ||
               (span_equal(v.run->text, w.run->text) && span_equal(v.run->profile, w.run->profile));
    }
    if (h.kind == GB_PAINT_PROVIDER) {
        auto v = visual_read<gb_paint_provider>(x.source),
             w = visual_read<gb_paint_provider>(y.source);
        if (v.x != w.x || v.y != w.y || v.width != w.width || v.height != w.height ||
            v.identity != w.identity)
            return false;
        if ((v.identity == a.anchor.identity || w.identity == b.anchor.identity) && !equal_ime)
            return false;
        return span_equal({v.data, v.length}, {w.data, w.length});
    }
    if (h.kind == GB_PAINT_BOX || h.kind == GB_PAINT_SHADOW)
        return !std::memcmp(x.source + sizeof(uint64_t), y.source + sizeof(uint64_t),
                            sizeof(gb_paint_box) - sizeof(uint64_t));
    if (x.rect != y.rect)
        return false;
    return h.kind == GB_PAINT_FILL || visual_read<gb_paint_image>(x.source).asset ==
                                          visual_read<gb_paint_image>(y.source).asset;
}
size_t command_bytes_at(const uint8_t *p, size_t rem)
{
    if (rem < sizeof(gb_paint_header))
        return 0;
    auto h = visual_read<gb_paint_header>(p);
    switch (h.kind) {
    case GB_PAINT_RESET:
    case GB_PAINT_LAYER_POP:
        return sizeof(gb_paint_header);
    case GB_PAINT_FILL:
    case GB_PAINT_CLIP:
        return rem >= sizeof(gb_paint_rect) ? sizeof(gb_paint_rect) : 0;
    case GB_PAINT_RCLIP:
        return rem >= sizeof(gb_paint_rclip) ? sizeof(gb_paint_rclip) : 0;
    case GB_PAINT_TEXT:
        return rem >= sizeof(gb_paint_text) ? sizeof(gb_paint_text) : 0;
    case GB_PAINT_TEXT_EXT:
        return rem >= sizeof(gb_paint_text_ext) ? sizeof(gb_paint_text_ext) : 0;
    case GB_PAINT_IMAGE:
        return rem >= sizeof(gb_paint_image) ? sizeof(gb_paint_image) : 0;
    case GB_PAINT_BOX:
    case GB_PAINT_SHADOW:
        return rem >= sizeof(gb_paint_box) ? sizeof(gb_paint_box) : 0;
    case GB_PAINT_LAYER_PUSH:
        return rem >= sizeof(gb_paint_layer) ? sizeof(gb_paint_layer) : 0;
    case GB_PAINT_PROVIDER:
        return rem >= sizeof(gb_paint_provider) ? sizeof(gb_paint_provider) : 0;
    default:
        return 0;
    }
}
int normalize(gb_visual &v)
{
    size_t n;
    auto p = static_cast<const uint8_t *>(gb_paint_frame_commands(v.source, &n));
    double scale = gb_scale_factor(v.target.scale);
    size_t clip = no_visual_clip;
    bool surface_opaque = (v.target.background >> 24) == 255;
    std::vector<SkRect> opaque_boxes;
    auto covers_opaque = [&](SkRect r) {
        if (surface_opaque)
            return true;
        for (const auto &ob : opaque_boxes)
            if (ob.contains(r))
                return true;
        return false;
    };
    for (size_t at = 0; at < n;) {
        if (n - at < sizeof(gb_paint_header))
            return -EPROTO;
        const uint8_t *src = p + at;
        auto head = visual_read<gb_paint_header>(src);
        if (head.kind == GB_PAINT_RESET) {
            if (head.value)
                return -EPROTO;
            clip = no_visual_clip;
            at += sizeof(head);
            continue;
        }
        if (head.kind == GB_PAINT_RCLIP) {
            if (n - at < sizeof(gb_paint_rclip))
                return -EPROTO;
            visual_clip vc{};
            SkRect phys_clip;
            bool has_phys = resolve_op_phys(v.source, &v.target, at, head, src, phys_clip);
            int r = rclip_of(visual_read<gb_paint_rclip>(src), &v.target, scale,
                             has_phys ? &phys_clip : nullptr, vc);
            if (r)
                return r;
            clip = v.clips.size();
            v.clips.push_back(vc);
            at += sizeof(gb_paint_rclip);
            continue;
        }
        if (head.kind == GB_PAINT_LAYER_PUSH) {
            if (n - at < sizeof(gb_paint_layer))
                return -EPROTO;
            size_t scan = at + sizeof(gb_paint_layer);
            uint32_t depth = 1;
            while (scan < n && depth > 0) {
                size_t step = command_bytes_at(p + scan, n - scan);
                if (!step)
                    return -EPROTO;
                auto sh = visual_read<gb_paint_header>(p + scan);
                if (sh.kind == GB_PAINT_LAYER_PUSH)
                    ++depth;
                else if (sh.kind == GB_PAINT_LAYER_POP)
                    --depth;
                scan += step;
            }
            if (depth != 0 || scan - at > UINT32_MAX)
                return -EPROTO;
            visual_op op{};
            op.clip = clip;
            op.source = src;
            op.is_group = 1;
            op.group_bytes = static_cast<uint32_t>(scan - at);
            if (resolve_op_phys(v.source, &v.target, at, head, src, op.rect))
                op.has_phys = 1;
            op.text = v.texts.size();
            v.texts.emplace_back();
            v.draws.push_back(op);
            at = scan;
            continue;
        }
        visual_op op{};
        op.clip = clip;
        op.source = src;
        if (head.kind == GB_PAINT_TEXT) {
            if (n - at < sizeof(gb_paint_text))
                return -EPROTO;
            const auto text = visual_read<gb_paint_text>(src);
            if (!text.run)
                return -EPROTO;
            if (resolve_op_phys(v.source, &v.target, at, head, src, op.rect)) {
                op.has_phys = 1;
                op.opaque_backdrop =
                    covers_opaque(SkRect::MakeLTRB(op.rect.left(), op.rect.top(), op.rect.right(),
                                                   op.rect.top() + 1.0f))
                        ? 1
                        : 0;
            } else {
                float x, y, right;
                if (!scalar(text.x * scale, &x) || !scalar(text.y * scale, &y) ||
                    !std::isfinite(text.width) || text.width < 0 ||
                    !scalar((text.x + text.width) * scale, &right))
                    return -ERANGE;
                op.opaque_backdrop = covers_opaque(SkRect::MakeLTRB(x, y, right, y + 1.0f)) ? 1 : 0;
            }
            op.text = v.texts.size();
            v.texts.emplace_back();
            at += sizeof(gb_paint_text);
        } else if (head.kind == GB_PAINT_TEXT_EXT) {
            if (n - at < sizeof(gb_paint_text_ext))
                return -EPROTO;
            const auto text = visual_read<gb_paint_text_ext>(src);
            if ((head.value & GB_PAINT_TEXT_MARQUEE) &&
                (!std::isfinite(text.marquee_offset) || text.marquee_offset < 0.0 ||
                 !std::isfinite(text.marquee_cycle) || !(text.marquee_cycle > 0.0)))
                return -ERANGE;
            if (!text.run)
                return -EPROTO;
            if (resolve_op_phys(v.source, &v.target, at, head, src, op.rect)) {
                op.has_phys = 1;
                op.opaque_backdrop =
                    covers_opaque(SkRect::MakeLTRB(op.rect.left(), op.rect.top(), op.rect.right(),
                                                   op.rect.top() + 1.0f))
                        ? 1
                        : 0;
            } else {
                float x, y, right;
                if (!scalar(text.x * scale, &x) || !scalar(text.y * scale, &y) ||
                    !std::isfinite(text.width) || text.width < 0 || !std::isfinite(text.height) ||
                    text.height < 0 || !scalar((text.x + text.width) * scale, &right))
                    return -ERANGE;
                op.opaque_backdrop = covers_opaque(SkRect::MakeLTRB(x, y, right, y + 1.0f)) ? 1 : 0;
            }
            op.text = v.texts.size();
            v.texts.emplace_back();
            at += sizeof(gb_paint_text_ext);
        } else if (head.kind == GB_PAINT_PROVIDER) {
            if (n - at < sizeof(gb_paint_provider))
                return -EPROTO;
            const auto prov = visual_read<gb_paint_provider>(src);
            if (resolve_op_phys(v.source, &v.target, at, head, src, op.rect)) {
                op.has_phys = 1;
            } else {
                float x, y, right, b;
                if (prov.width < 0 || prov.height < 0 || !scalar(prov.x * scale, &x) ||
                    !scalar(prov.y * scale, &y) || !scalar((prov.x + prov.width) * scale, &right) ||
                    !scalar((prov.y + prov.height) * scale, &b))
                    return -ERANGE;
                op.rect = SkRect::MakeLTRB(x, y, right, b);
            }
            op.opaque_backdrop = covers_opaque(op.rect) ? 1 : 0;
            op.text = v.texts.size();
            v.texts.emplace_back();
            at += sizeof(gb_paint_provider);
        } else if (head.kind == GB_PAINT_SHADOW) {
            if (n - at < sizeof(gb_paint_box))
                return -EPROTO;
            const auto bcmd = visual_read<gb_paint_box>(src);
            if (resolve_op_phys(v.source, &v.target, at, head, src, op.rect))
                op.has_phys = 1;
            int r =
                shadow_ink_bounds(bcmd, scale, clip_rect_of(v, op), v.target.pixel_width,
                                  v.target.pixel_height, op.ink, op.has_phys ? &op.rect : nullptr);
            if (r)
                return r;
            at += sizeof(gb_paint_box);
        } else if (head.kind == GB_PAINT_BOX) {
            if (n - at < sizeof(gb_paint_box))
                return -EPROTO;
            const auto bcmd = visual_read<gb_paint_box>(src);
            if (resolve_op_phys(v.source, &v.target, at, head, src, op.rect)) {
                op.has_phys = 1;
            } else {
                gb_paint_rect br{bcmd.header, bcmd.x, bcmd.y, bcmd.width, bcmd.height};
                int r = rect_of(br, scale, op.rect);
                if (r)
                    return r;
            }
            op.ink =
                support(op.rect, clip_rect_of(v, op), v.target.pixel_width, v.target.pixel_height);
            bool solid_opaque = !(bcmd.visual.flags & GB_VISUAL_HAS_GRADIENT) &&
                                ((bcmd.visual.flags & GB_VISUAL_HAS_BG_LINEAR)
                                     ? bcmd.visual.background_linear.a >= 1.0f
                                     : (bcmd.background >> 24) == 255);
            if (solid_opaque && (clip == no_visual_clip || !v.clips[clip].is_rclip)) {
                float max_rad =
                    std::max({bcmd.visual.border_radius[0], bcmd.visual.border_radius[1],
                              bcmd.visual.border_radius[2], bcmd.visual.border_radius[3]}) *
                    static_cast<float>(scale);
                SkRect inner_op = op.rect.makeInset(max_rad, max_rad);
                if (auto cr = clip_rect_of(v, op))
                    (void)inner_op.intersect(*cr);
                if (!inner_op.isEmpty())
                    opaque_boxes.push_back(inner_op);
            }
            at += sizeof(gb_paint_box);
        } else {
            if (head.kind == GB_PAINT_IMAGE) {
                if (n - at < sizeof(gb_paint_image))
                    return -EPROTO;
                SkRect phys_box;
                bool has_phys = resolve_op_phys(v.source, &v.target, at, head, src, phys_box);
                int r = image_rectangle(visual_read<gb_paint_image>(src), scale, &op.rect,
                                        has_phys ? &phys_box : nullptr);
                if (r)
                    return r;
                if (has_phys)
                    op.has_phys = 1;
                at += sizeof(gb_paint_image);
            } else if (head.kind == GB_PAINT_FILL || head.kind == GB_PAINT_CLIP) {
                if (n - at < sizeof(gb_paint_rect))
                    return -EPROTO;
                if (resolve_op_phys(v.source, &v.target, at, head, src, op.rect)) {
                    op.has_phys = 1;
                } else {
                    int r = rect_of(visual_read<gb_paint_rect>(src), scale, op.rect);
                    if (r)
                        return r;
                }
                at += sizeof(gb_paint_rect);
                if (head.kind == GB_PAINT_CLIP) {
                    visual_clip vc{};
                    vc.rect = op.rect;
                    clip = v.clips.size();
                    v.clips.push_back(vc);
                    continue;
                }
                if ((head.value >> 24) == 255) {
                    SkRect cov = op.rect;
                    if (auto cr = clip_rect_of(v, op))
                        (void)cov.intersect(*cr);
                    if (!cov.isEmpty())
                        opaque_boxes.push_back(cov);
                }
            } else
                return -EPROTO;
            op.integral_fill = head.kind == GB_PAINT_FILL && integral_rect(op.rect) &&
                               (clip == no_visual_clip ||
                                (!v.clips[clip].is_rclip && integral_rect(v.clips[clip].rect)));
            op.ink = support(op.rect, clip_rect_of(v, op), v.target.pixel_width,
                             v.target.pixel_height, op.integral_fill != 0);
        }
        v.draws.push_back(op);
    }
    return 0;
}
struct visual_builder {
    gb_renderer *renderer;
    gb_visual &next;
    const gb_visual *old;
    gb_render_composition *ime;
    composition_ink ink;
    gb_damage &delta;
    size_t budget;
    bool same_composition;
    glass_content lift;
    SkRect resting_ink = SkRect::MakeEmpty();
    int realize(size_t index, const visual_op *match)
    {
        auto &op = next.draws[index];
        auto head = visual_read<gb_paint_header>(op.source);
        if (op.is_group || head.kind == GB_PAINT_TEXT || head.kind == GB_PAINT_TEXT_EXT ||
            head.kind == GB_PAINT_PROVIDER) {
            auto &layer = next.texts[op.text];
            if (match) {
                layer = old->texts[match->text];
                op.ink = match->ink;
                bool has_anchor = false;
                if (ime) {
                    if (op.is_group)
                        has_anchor =
                            group_contains_anchor(op.source, op.group_bytes, ime->anchor.identity);
                    else if (head.kind == GB_PAINT_TEXT || head.kind == GB_PAINT_TEXT_EXT) {
                        const gb_text_run *trun =
                            head.kind == GB_PAINT_TEXT
                                ? visual_read<gb_paint_text>(op.source).run
                                : visual_read<gb_paint_text_ext>(op.source).run;
                        has_anchor = trun && trun->identity == ime->anchor.identity;
                    } else if (head.kind == GB_PAINT_PROVIDER) {
                        const auto prov = visual_read<gb_paint_provider>(op.source);
                        has_anchor = prov.identity && prov.identity == ime->anchor.identity;
                    }
                }
                if (has_anchor) {
                    ime->base = old->caret;
                    if (ime->count)
                        std::memcpy(ime->positions, old->positions.data(), old->positions.size());
                }
            } else {
                SkPictureRecorder rec;
                SkRTreeFactory bounds;
                SkCanvas *c =
                    rec.beginRecording(static_cast<float>(next.target.pixel_width),
                                       static_cast<float>(next.target.pixel_height), &bounds);
                if (!c)
                    return -ENOMEM;
                if (op.is_group) {
                    apply_visual_clip(c, next, op.clip);
                    auto frame_base =
                        static_cast<const uint8_t *>(gb_paint_frame_commands(next.source, nullptr));
                    size_t base_off = static_cast<size_t>(op.source - frame_base);
                    int r = draw_command_range(renderer, nullptr, &next.target, next.source,
                                               base_off, op.source, op.group_bytes,
                                               &layer.unresolved, ime ? &ink : nullptr, ime, c);
                    if (r)
                        return r;
                } else if (head.kind == GB_PAINT_PROVIDER) {
                    const auto prov = visual_read<gb_paint_provider>(op.source);
                    int r =
                        draw_provider_subtree(renderer, c, prov, gb_scale_factor(next.target.scale),
                                              op.opaque_backdrop != 0, ime ? &ink : nullptr, ime,
                                              op.has_phys ? &op.rect : nullptr);
                    if (r)
                        return r;
                } else {
                    double tx, ty, tw, th = -1.0, mq_off = 0.0, mq_cyc = 0.0, box_h = 0.0;
                    const gb_text_run *orig_run = nullptr;
                    bool has_lfg = false, has_ldec = false;
                    SkColor4f lfg{}, ldec{};
                    if (head.kind == GB_PAINT_TEXT_EXT) {
                        const auto te = visual_read<gb_paint_text_ext>(op.source);
                        tx = te.x;
                        ty = te.y;
                        tw = te.width;
                        box_h = te.height;
                        orig_run = te.run;
                        if (head.value & GB_PAINT_TEXT_ELLIPSIS)
                            th = te.height;
                        if (head.value & GB_PAINT_TEXT_LINEAR_FG) {
                            has_lfg = true;
                            lfg = {te.fg_linear.r, te.fg_linear.g, te.fg_linear.b, te.fg_linear.a};
                        }
                        if (head.value & GB_PAINT_TEXT_LINEAR_DEC) {
                            has_ldec = true;
                            ldec = {te.dec_linear.r, te.dec_linear.g, te.dec_linear.b,
                                    te.dec_linear.a};
                        }
                        if (head.value & GB_PAINT_TEXT_MARQUEE) {
                            mq_off = te.marquee_offset;
                            mq_cyc = te.marquee_cycle;
                        }
                    } else {
                        const auto t = visual_read<gb_paint_text>(op.source);
                        tx = t.x;
                        ty = t.y;
                        tw = t.width;
                        orig_run = t.run;
                    }
                    text_target placement{c,
                                          tx,
                                          ty,
                                          tw,
                                          next.target.scale,
                                          nullptr,
                                          op.opaque_backdrop != 0,
                                          th,
                                          has_lfg,
                                          has_ldec,
                                          lfg,
                                          ldec,
                                          mq_off,
                                          mq_cyc,
                                          box_h,
                                          op.has_phys != 0,
                                          op.has_phys ? op.rect.left() : 0.0f,
                                          op.has_phys ? op.rect.top() : 0.0f,
                                          op.has_phys ? op.rect.width() : 0.0f,
                                          op.has_phys ? op.rect.height() : 0.0f};
                    auto run = *orig_run;
                    if (ime && run.identity == ime->anchor.identity) {
                        ink.available = budget - next.charged;
                        int r = ink.insert(&run);
                        if (r)
                            return r == -ENOSPC ? -ENOBUFS : r;
                        if (ink.joined.capacity() > ink.available)
                            return -ENOBUFS;
                        budget -= ink.joined.capacity();
                        placement.composition = &ink;
                    }
                    int r = execute(renderer, -1, 0, run.profile.data, run.profile.length, 0,
                                    &layer.unresolved, nullptr, 0, next.target.identity, &placement,
                                    &run, next.target.scale);
                    if (r)
                        return r;
                }
                layer.picture = rec.finishRecordingAsPicture();
                if (!layer.picture)
                    return -ENOMEM;
                SkRect pic_bounds = layer.picture->cullRect();
                if (!op.is_group && head.kind == GB_PAINT_TEXT_EXT &&
                    (head.value & GB_PAINT_TEXT_MARQUEE)) {
                    SkRect mclip;
                    if (op.has_phys) {
                        mclip = SkRect::MakeLTRB(op.rect.left(), op.rect.top() - 2.0f,
                                                 op.rect.right(), op.rect.bottom() + 2.0f);
                    } else {
                        const auto te = visual_read<gb_paint_text_ext>(op.source);
                        double s = gb_scale_factor(next.target.scale);
                        mclip = SkRect::MakeLTRB(static_cast<float>(te.x * s),
                                                 static_cast<float>(te.y * s) - 2.0f,
                                                 static_cast<float>((te.x + te.width) * s),
                                                 static_cast<float>((te.y + te.height) * s) + 2.0f);
                    }
                    if (!pic_bounds.intersect(mclip))
                        pic_bounds = SkRect::MakeEmpty();
                }
                op.ink = support(pic_bounds, clip_rect_of(next, op), next.target.pixel_width,
                                 next.target.pixel_height);
            }
            if (!room(layer.picture->approximateBytesUsed(), 1, budget, next.charged))
                return -ENOBUFS;
            if (layer.unresolved > UINT32_MAX - next.missing)
                return -EOVERFLOW;
            next.missing += layer.unresolved;
        }
        if (lift.intersects(op.source, op.group_bytes)) {
            // A draw can enter a stationary clip from outside. Use its
            // uncut bounds, including on a picture cache hit. A nested
            // layer or shadow only promises its enclosing clip here.
            if (op.is_group || head.kind == GB_PAINT_SHADOW) {
                const SkRect *clip = clip_rect_of(next, op);
                resting_ink.join(clip ? *clip
                                      : SkRect::MakeWH((float)next.target.pixel_width,
                                                       (float)next.target.pixel_height));
            } else if (head.kind == GB_PAINT_TEXT || head.kind == GB_PAINT_TEXT_EXT ||
                       head.kind == GB_PAINT_PROVIDER) {
                resting_ink.join(next.texts[op.text].picture->cullRect());
            } else {
                resting_ink.join(op.rect);
            }
        }
        if (!match)
            gb_damage_add(&delta, op.ink);
        return 0;
    }
    bool equal(size_t a, size_t b) const
    {
        return equal_op(*old, old->draws[a], next, next.draws[b], same_composition);
    }
    int gap(size_t a, size_t za, size_t b, size_t zb)
    {
        while (a < za && b < zb) {
            bool keep = equal(a, b);
            if (!keep)
                gb_damage_add(&delta, old->draws[a].ink);
            int r = realize(b, keep ? &old->draws[a] : nullptr);
            if (r)
                return r;
            ++a;
            ++b;
        }
        while (a < za)
            gb_damage_add(&delta, old->draws[a++].ink);
        while (b < zb) {
            int r = realize(b++, nullptr);
            if (r)
                return r;
        }
        return 0;
    }
    static uint64_t key(const visual_op &op)
    {
        auto h = visual_read<gb_paint_header>(op.source);
        if (op.is_group)
            return h.node * 7 + 6;
        if (h.kind == GB_PAINT_TEXT)
            return visual_read<gb_paint_text>(op.source).run->identity * 7 + 1;
        if (h.kind == GB_PAINT_TEXT_EXT)
            return visual_read<gb_paint_text_ext>(op.source).run->identity * 7 + 1;
        if (h.kind == GB_PAINT_PROVIDER)
            return h.node * 7 + 5;
        if (h.kind == GB_PAINT_IMAGE)
            return uint64_t(
                       reinterpret_cast<uintptr_t>(visual_read<gb_paint_image>(op.source).asset)) *
                       7 +
                   2;
        if (h.kind == GB_PAINT_BOX || h.kind == GB_PAINT_SHADOW)
            return (h.node * 31 + (uint64_t)h.kind * 7 + h.value) * 7 + 4;
        uint64_t val = h.value;
        for (float v : {op.rect.left(), op.rect.top(), op.rect.right(), op.rect.bottom()})
            val = (val ^ std::bit_cast<uint32_t>(v == 0 ? 0.f : v)) * UINT64_C(1099511628211);
        return val * 7 + 3;
    }
    int middle(size_t a, size_t za, size_t b, size_t zb)
    {
        size_t n = za - a, m = zb - b;
        if (n < 2 || m < 2)
            return gap(a, za, b, zb);
        if (n == m) {
            size_t i = 0;
            while (i < n && key(old->draws[a + i]) == key(next.draws[b + i]))
                ++i;
            if (i == n)
                return gap(a, za, b, zb);
        }
        using Key = std::pair<uint64_t, size_t>;
        struct Anchor {
            size_t source, dest, prior;
        };
        size_t charged = next.charged;
        if (!room(n, sizeof(Key), budget, charged) ||
            !room(m, sizeof(Anchor) + sizeof(size_t), budget, charged))
            return gap(a, za, b, zb);
        std::vector<Key> keys;
        std::vector<Anchor> matches;
        std::vector<size_t> tails;
        try {
            keys.reserve(n);
            matches.reserve(m);
            tails.reserve(m);
        } catch (const std::bad_alloc &) {
            std::vector<Key>().swap(keys);
            std::vector<Anchor>().swap(matches);
            return gap(a, za, b, zb);
        }
        for (size_t i = a; i < za; ++i)
            keys.emplace_back(key(old->draws[i]), i);
        std::sort(keys.begin(), keys.end());
        for (size_t j = b; j < zb; ++j) {
            uint64_t k = key(next.draws[j]);
            auto found = std::lower_bound(keys.begin(), keys.end(), Key{k, 0});
            if (found == keys.end() || found->first != k ||
                (found + 1 != keys.end() && found[1].first == k) || !equal(found->second, j))
                continue;
            auto pos = std::lower_bound(tails.begin(), tails.end(), found->second,
                                        [&](size_t i, size_t v) { return matches[i].source < v; });
            size_t previous = pos == tails.begin() ? SIZE_MAX : pos[-1];
            size_t at = matches.size();
            matches.push_back({found->second, j, previous});
            if (pos == tails.end())
                tails.push_back(at);
            else
                *pos = at;
        }
        size_t scratch = charged - next.charged;
        if (tails.empty()) {
            budget -= scratch;
            int r = gap(a, za, b, zb);
            budget += scratch;
            return r;
        }
        size_t at = tails.back();
        for (size_t i = tails.size(); i--;) {
            tails[i] = at;
            at = matches[at].prior;
        }
        budget -= scratch;
        for (auto i : tails) {
            const auto v = matches[i];
            int r = gap(a, v.source, b, v.dest);
            if (!r)
                r = realize(v.dest, &old->draws[v.source]);
            if (r)
                return r;
            a = v.source + 1;
            b = v.dest + 1;
        }
        int r = gap(a, za, b, zb);
        budget += scratch;
        return r;
    }
    int prepare()
    {
        if (ime)
            ime->workspace = budget - next.charged;
        int r = ink.read(ime);
        if (r)
            return r == -ENOSPC ? -ENOBUFS : r;
        budget -= ink.layers.capacity() * sizeof(gb_preedit_view);
        if (!old) {
            delta.count = GB_DAMAGE_FULL;
            return gap(0, 0, 0, next.draws.size());
        }
        size_t a = 0, za = old->draws.size(), zb = next.draws.size();
        while (a < za && a < zb && equal(a, a)) {
            r = realize(a, &old->draws[a]);
            if (r)
                return r;
            ++a;
        }
        size_t end = zb;
        while (a < za && a < zb && equal(za - 1, zb - 1)) {
            --za;
            --zb;
        }
        r = middle(a, za, a, zb);
        if (r)
            return r;
        while (zb < end) {
            r = realize(zb++, &old->draws[za++]);
            if (r)
                return r;
        }
        return 0;
    }
};
} // namespace
static bool same_backdrop_inputs(const gb_surface_backdrop &a, const gb_surface_backdrop &b)
{
    if (a.revision != b.revision)
        return false;
    if (!a.revision)
        return true;
    return a.wall_px_w == b.wall_px_w && a.wall_px_h == b.wall_px_h && a.wall_wl_w == b.wall_wl_w &&
           a.wall_wl_h == b.wall_wl_h && a.wall_scale == b.wall_scale && a.bar_wl_x == b.bar_wl_x &&
           a.bar_wl_y == b.bar_wl_y;
}
static bool same_face_inputs(const gb_surface_face &a, const gb_surface_face &b)
{
    return a.material.kind == b.material.kind && a.material.radius == b.material.radius &&
           a.interactive == b.interactive && a.delegated == b.delegated &&
           a.ui_scale == b.ui_scale && a.cached_sdf == b.cached_sdf &&
           a.material.tint_amount == b.material.tint_amount &&
           !std::memcmp(&a.feedback, &b.feedback, sizeof(a.feedback)) && a.width == b.width &&
           a.height == b.height && a.backing == b.backing && a.layout == b.layout &&
           span_equal(a.elements, b.elements) && same_backdrop_inputs(a.backdrop, b.backdrop);
}
extern "C" bool gb_visual_reusable(const gb_visual *v, const gb_text_geometry *t,
                                   const gb_paint_frame *p, const gb_render_composition *ime)
{
    return gb_visual_same_space(v, t) && v->source == p && same_ime(v, ime) &&
           same_face_inputs(v->target.face, t->face);
}
extern "C" void gb_visual_metadata(const gb_visual *v, gb_render_composition *ime,
                                   uint32_t *unresolved)
{
    *unresolved = v->missing;
    if (ime) {
        ime->base = v->caret;
        if (!v->positions.empty())
            std::memcpy(ime->positions, v->positions.data(), v->positions.size());
    }
}
extern "C" int gb_visual_prepare(gb_renderer *renderer, const gb_text_geometry *t,
                                 const gb_paint_frame *paint, gb_render_composition *ime,
                                 const gb_visual *old, size_t budget, gb_visual **out,
                                 gb_damage *delta)
{
    if (!renderer || !t || !paint || !out || !delta)
        return -EINVAL;
    try {
        auto count = gb_paint_frame_counts(paint);
        size_t charge = sizeof(gb_visual);
        if (charge > budget || !room(count.draws, sizeof(visual_op), budget, charge) ||
            !room(count.texts, sizeof(visual_text), budget, charge) ||
            !room(count.clips, sizeof(visual_clip), budget, charge) ||
            (ime && (!room(ime->count, 24, budget, charge) ||
                     !room(ime->overlays.length, 1, budget, charge))))
            return -ENOBUFS;
        auto v = std::make_unique<gb_visual>();
        v->source = paint;
        v->target = *t;
        v->subpixel = renderer->subpixel;
        v->charged = charge;
        v->draws.reserve(count.draws);
        v->texts.reserve(count.texts);
        v->clips.reserve(count.clips);
        if (ime) {
            v->anchor = ime->anchor;
            if (ime->overlays.length)
                v->overlays.assign(ime->overlays.data, ime->overlays.data + ime->overlays.length);
            v->positions.resize((size_t)ime->count * 24);
        }
        int r = normalize(*v);
        if (r)
            return r;
        if (v->draws.size() != count.draws || v->texts.size() != count.texts ||
            v->clips.size() > count.clips)
            return -EPROTO;
        gb_damage change{};
        if (!gb_visual_same_space(old, t))
            change.count = GB_DAMAGE_FULL;
        if (!same_coordinates(old, t))
            old = nullptr;
        if (t->face.material.kind) {
            bool reuse = old && same_face_inputs(old->target.face, t->face);
            if (reuse && t->face.layout && old->source != paint) {
                uint32_t n = gb_paint_material_count(paint);
                reuse = gb_paint_material_count(old->source) == n &&
                        (!n || !std::memcmp(gb_paint_material_boxes(old->source),
                                            gb_paint_material_boxes(paint),
                                            (size_t)n * sizeof(gb_material_box)));
            }
            size_t shared = 0;
            if (reuse) {
                v->face = old->face;
                shared = v->face ? v->face->bytes_used : 0;
            } else {
                int rc = material_face_build(*t, paint, old ? old->face.get() : nullptr,
                                             budget - v->charged, v->face, &shared);
                if (rc)
                    return rc == -ENOSPC || rc == -ENOMEM ? -ENOBUFS : rc;
            }
            if (shared > SIZE_MAX - budget || shared > gb_visual_bytes(old))
                return -ENOBUFS;
            budget += shared;
            if (v->face && !room(v->face->bytes_used, 1, budget, v->charged))
                return -ENOBUFS;
        }
        if (old &&
            (old->face != v->face || old->target.face.material.kind != t->face.material.kind)) {
            auto damage = [&](const material_cluster_draw &cd) {
                gb_damage_add(&change, {cd.bounds.left(), cd.bounds.top(), cd.bounds.right(),
                                        cd.bounds.bottom()});
            };
            size_t before = old->face ? old->face->clusters.size() : 0;
            size_t after = v->face ? v->face->clusters.size() : 0;
            for (size_t i = 0; i < std::max(before, after); ++i) {
                if (i < before && i < after &&
                    old->face->clusters[i].shader == v->face->clusters[i].shader &&
                    old->face->clusters[i].tile == v->face->clusters[i].tile)
                    continue;
                if (i < before)
                    damage(old->face->clusters[i]);
                if (i < after)
                    damage(v->face->clusters[i]);
            }
        }
        gb_render_composition working{};
        if (ime) {
            working = *ime;
            working.positions = v->positions.data();
        }
        visual_builder b{renderer,
                         *v,
                         old,
                         ime ? &working : nullptr,
                         {},
                         change,
                         budget,
                         old && same_ime(old, ime),
                         content_for(v->face.get(), paint, t->face.layout)};
        r = b.prepare();
        if (r)
            return r;
        /* Keep picture bounds in resting coordinates for reuse, even on
         * interrupted springs. A single conservative span covers old and
         * transformed ink, including a partially affected opacity group. */
        if (!b.resting_ink.isEmpty()) {
            SkMatrix matrix;
            matrix.setScale(b.lift.zoom, b.lift.zoom, b.lift.x, b.lift.y);
            SkRect bounds = matrix.mapRect(b.resting_ink);
            bounds.join(b.resting_ink);
            v->lifted_ink = support(bounds, nullptr, t->pixel_width, t->pixel_height);
        }
        if (old && (change.count || v->face != old->face || v->source != old->source)) {
            gb_damage_add(&change, old->lifted_ink);
            gb_damage_add(&change, v->lifted_ink);
        }
        if (ime)
            v->caret = working.base;
        *delta = change;
        *out = v.release();
        return 0;
    } catch (const std::bad_alloc &) {
        return -ENOBUFS;
    } catch (...) {
        return -EINVAL;
    }
}
extern "C" void gb_visual_extend_draw(const gb_visual *v, gb_damage *area)
{
    if (!v || !area->count || area->count == GB_DAMAGE_FULL)
        return;
    uint64_t last = gb_damage_pixels(area, v->target.pixel_width, v->target.pixel_height);
    auto admit = [&](const visual_op &op) {
        if (!op.integral_fill && gb_damage_intersects(area, op.ink))
            gb_damage_add(area, op.ink);
    };
    for (unsigned pass = 0; pass < 2; ++pass) {
        if (gb_damage_intersects(area, v->lifted_ink))
            gb_damage_add(area, v->lifted_ink);
        if (!pass)
            std::for_each(v->draws.begin(), v->draws.end(), admit);
        else
            std::for_each(v->draws.rbegin(), v->draws.rend(), admit);
        uint64_t now = gb_damage_pixels(area, v->target.pixel_width, v->target.pixel_height);
        if (now == last)
            return;
        last = now;
    }
    gb_damage_add(area, v->lifted_ink);
    for (const visual_op &op : v->draws)
        if (!op.integral_fill)
            gb_damage_add(area, op.ink);
}
extern "C" int gb_visual_draw(gb_renderer *renderer, const gb_canvas *dst, const gb_visual *v,
                              const gb_damage *area)
{
    if (!renderer || !dst || !dst->canvas || !v)
        return -EINVAL;
    if (area && area->count == 0)
        return 0;
    try {
        SkCanvas *canvas = dst->canvas;
        SkAutoCanvasRestore all(canvas, true);
        bool partial = area && area->count != GB_DAMAGE_FULL;
        SkRegion region;
        if (partial && !gb_physical_region(&region, area))
            return -ERANGE;
        /* Multi-rectangle SkRegion clips in Skia Graphite record depth-only MSAA
         * clip shapes, promoting the whole DrawPass to hardware MSAA. Iterating
         * the disjoint integer rectangles keeps single-sample analytic parity. */
        bool separate = partial && (dst->draw_damage_rects || (dst->texture && !region.isRect()));
        if (separate) {
            SkPaint background;
            background.setColor(v->target.background);
            background.setBlendMode(SkBlendMode::kSrc);
            for (SkRegion::Iterator i(region); !i.done(); i.next()) {
                SkIRect clip_box = i.rect();
                canvas->drawRect(SkRect::Make(clip_box), background);
                if (v->face && !v->face->clusters.empty()) {
                    SkAutoCanvasRestore clip(canvas, true);
                    canvas->clipIRect(clip_box);
                    draw_material_face(canvas, v->face.get(), &clip_box);
                }
            }
        } else {
            SkAutoCanvasRestore clear(canvas, partial);
            SkIRect region_bounds{};
            const SkIRect *clip_ptr = nullptr;
            if (partial) {
                canvas->clipRegion(region);
                region_bounds = region.getBounds();
                clip_ptr = &region_bounds;
            }
            canvas->clear(v->target.background);
            draw_material_face(canvas, v->face.get(), clip_ptr);
        }
        const int base = canvas->getSaveCount();
        size_t current = no_visual_clip;
        bool limited = false;
        double scale = gb_scale_factor(v->target.scale);
        const auto lift = content_for(v->face.get(), v->source, v->target.face.layout);
        bool draw_lift = lift.first && (!partial || gb_damage_intersects(area, v->lifted_ink));
        for (const auto &op : v->draws) {
            bool moves = draw_lift && lift.intersects(op.source, op.group_bytes);
            if (!moves && area && !gb_damage_intersects(area, op.ink))
                continue;
            auto h = visual_read<gb_paint_header>(op.source);
            bool pic_op = !op.is_group && (h.kind == GB_PAINT_TEXT || h.kind == GB_PAINT_TEXT_EXT ||
                                           h.kind == GB_PAINT_PROVIDER);
            // Ancestor clipping is in the resting coordinate system.
            // Install it outside the picture, before the button transform.
            size_t clip = op.clip;
            bool limit = partial && op.integral_fill && !separate && !moves;
            if (clip != current || limit != limited) {
                canvas->restoreToCount(base);
                if (clip != no_visual_clip || limit) {
                    canvas->save();
                    if (limit)
                        canvas->clipRegion(region);
                    apply_visual_clip(canvas, *v, clip);
                }
                current = clip;
                limited = limit;
            }
            SkAutoCanvasRestore moving(moves && !op.is_group ? canvas : nullptr, true);
            if (moves && !op.is_group)
                lift.apply(canvas);
            if (op.is_group) {
                composition_ink group_ink;
                gb_render_composition group_ime{};
                std::vector<uint8_t> group_pos;
                bool use_ime = group_contains_anchor(op.source, op.group_bytes, v->anchor.identity);
                if (use_ime) {
                    group_pos.resize(v->positions.size());
                    group_ime.anchor = v->anchor;
                    group_ime.count = static_cast<uint32_t>(v->positions.size() / 24);
                    group_ime.overlays = {v->overlays.data(),
                                          static_cast<uint32_t>(v->overlays.size())};
                    group_ime.positions = group_pos.data();
                    group_ime.workspace = SIZE_MAX;
                    int ir = group_ink.read(&group_ime);
                    if (ir)
                        return ir;
                }
                uint32_t ignored_missing = 0;
                auto frame_base =
                    static_cast<const uint8_t *>(gb_paint_frame_commands(v->source, nullptr));
                size_t base_off = static_cast<size_t>(op.source - frame_base);
                int r = draw_command_range(
                    renderer, dst, &v->target, v->source, base_off, op.source, op.group_bytes,
                    &ignored_missing, use_ime ? &group_ink : nullptr,
                    use_ime ? &group_ime : nullptr, canvas, moves ? &lift : nullptr);
                if (r)
                    return r;
            } else if (pic_op)
                v->texts[op.text].picture->playback(canvas);
            else if (h.kind == GB_PAINT_FILL) {
                SkPaint paint;
                paint.setColor(h.value);
                paint.setAntiAlias(true);
                if (separate && op.integral_fill && !moves) {
                    for (SkRegion::Iterator i(region); !i.done(); i.next()) {
                        SkRect piece = SkRect::Make(i.rect());
                        if (piece.intersect(op.rect))
                            canvas->drawRect(piece, paint);
                    }
                } else
                    canvas->drawRect(op.rect, paint);
            } else if (h.kind == GB_PAINT_BOX) {
                int r = draw_rich_box(canvas, visual_read<gb_paint_box>(op.source), scale,
                                      op.has_phys ? &op.rect : nullptr);
                if (r)
                    return r;
            } else if (h.kind == GB_PAINT_SHADOW) {
                int r = draw_box_shadow(canvas, visual_read<gb_paint_box>(op.source), scale,
                                        op.has_phys ? &op.rect : nullptr);
                if (r)
                    return r;
            } else if (!op.rect.isEmpty()) {
                int r = draw_image(renderer, dst, visual_read<gb_paint_image>(op.source), op.rect);
                if (r)
                    return r;
            }
        }
        return 0;
    } catch (const std::bad_alloc &) {
        return -ENOMEM;
    } catch (...) {
        return -EINVAL;
    }
}
