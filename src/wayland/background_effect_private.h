/* ext-background-effect state belongs to the actual layer or XDG popup surface.
 * A region under construction is private until its matching buffer commits. */
static void blur_capabilities(void *data, struct ext_background_effect_manager_v1 *manager,
                              uint32_t flags)
{
    struct gb_shell *shell = data;
    (void)flags;
    if (manager != shell->managers[BACKGROUND_EFFECT].proxy)
        return;
    for (struct gb_surface *v = shell->surfaces; v; v = v->next) {
        if (!v->blur.enabled || v->blur.manager == shell->managers[BACKGROUND_EFFECT].name ||
            v->status.closed || !v->status.configured)
            continue;
        /* Invalidate in-flight frames too. A late capabilities event can arrive
         * after frame preparation, before its buffer is presented. */
        if (v->status.geometry.geometry == UINT64_MAX)
            v->status.error = -EOVERFLOW;
        else
            ++v->status.geometry.geometry;
        v->status.dirty = true;
        changed(v, GB_SURFACE_READY);
    }
}
static const struct ext_background_effect_manager_v1_listener blur_listener = {
    .capabilities = blur_capabilities};

void gb_surface_face_space(const struct gb_surface *v, uint32_t *width, uint32_t *height,
                           gb_raster_scale *backing)
{
    *width = v->wl_width;
    *height = v->wl_height;
    *backing = v->raster_scale ? v->raster_scale : v->compositor_scale;
}

void gb_surface_output_placement(const struct gb_surface *v, uint32_t out_wl_w, uint32_t out_wl_h,
                                 double *wl_x_out, double *wl_y_out, bool *docked_out)
{
    if (wl_x_out)
        *wl_x_out = 0;
    if (wl_y_out)
        *wl_y_out = 0;
    if (docked_out)
        *docked_out = false;
    if (!v || v->popup)
        return;
    double wx = 0, wy = 0;
    if ((v->anchors & 12u) == 12u) {
        double avail = (double)out_wl_w - (double)v->base_margins[3] - (double)v->base_margins[1];
        wx = (double)v->base_margins[3] + 0.5 * (avail - (double)v->wl_width);
    } else if (v->anchors & 4u) {
        wx = (double)v->base_margins[3];
    } else if (v->anchors & 8u) {
        wx = (double)out_wl_w - (double)v->wl_width - (double)v->base_margins[1];
    } else {
        wx = 0.5 * ((double)out_wl_w - (double)v->wl_width);
    }
    if ((v->anchors & 3u) == 3u) {
        double avail = (double)out_wl_h - (double)v->base_margins[0] - (double)v->base_margins[2];
        wy = (double)v->base_margins[0] + 0.5 * (avail - (double)v->wl_height);
    } else if (v->anchors & 1u) {
        wy = (double)v->base_margins[0];
    } else if (v->anchors & 2u) {
        wy = (double)out_wl_h - (double)v->wl_height - (double)v->base_margins[2];
    } else {
        wy = 0.5 * ((double)out_wl_h - (double)v->wl_height);
    }
    if (wl_x_out)
        *wl_x_out = wx;
    if (wl_y_out)
        *wl_y_out = wy;
    if (docked_out)
        *docked_out = !v->autohide_enabled && v->configured_exclusive_zone > 0;
}

static int32_t blur_edge(double edge, uint32_t bound)
{
    return (int32_t)fmax(0, fmin(ceil(edge - 0.5), bound));
}
/* Each quadrant is monotone in x. Search for the first cell inside the
 * left cap or outside the right cap with the same viewport-local conic as Skia. */
static int32_t clipped_cap_edge(const struct gb_pane_clip *clip, unsigned side, unsigned cap_y,
                                int32_t y, int32_t lo, int32_t hi)
{
    while (lo < hi) {
        int32_t mid = lo + (hi - lo) / 2;
        long double x = mid + 0.5L;
        bool central = side ? x < clip->x[2] : x >= clip->x[1];
        bool inside = central || gb_cap_inside(clip->caps[side][cap_y], x, y + 0.5L);
        if (inside != (side != 0))
            hi = mid;
        else
            lo = mid + 1;
    }
    return lo;
}

/* The SDF blends continuous and circular curves independently along
 * both axes. Its sublevel set is a single interval on each row. */
static int32_t glass_cap_edge(struct gb_material_rect b, double radius, double y, bool right,
                              int32_t lo, int32_t hi)
{
    while (lo < hi) {
        int32_t mid = lo + (hi - lo) / 2;
        if (wm_panel_hit(mid + 0.5 - b.x, y - b.y, b.width, b.height, radius) != right)
            hi = mid;
        else
            lo = mid + 1;
    }
    return lo;
}

/* Classify integer surface cells by their centers. Jump across the
 * entire straight band in one step. */
static struct region_box blur_row(struct gb_material_rect b, double radius,
                                  const struct gb_pane_clip *clip, int32_t y, int32_t end,
                                  uint32_t width)
{
    double center = y + 0.5;
    if (clip) {
        int32_t l = blur_edge(b.x, width), r = blur_edge(b.x + b.width, width);
        if ((long double)center >= clip->y[1] && (long double)center <= clip->y[2]) {
            int32_t next = blur_edge((double)clip->y[2], (uint32_t)end);
            return (struct region_box){l, y, r, next > y ? next : y + 1};
        }
        unsigned cap_y = (long double)center > clip->y[2];
        return (struct region_box){clipped_cap_edge(clip, 0, cap_y, y, l, r), y,
                                   clipped_cap_edge(clip, 1, cap_y, y, l, r), y + 1};
    }
    int32_t l = blur_edge(b.x, width), r = blur_edge(b.x + b.width, width);
    double extent = fmax(0.01, radius) * 1.528665;
    if (fmin(center - b.y, b.y + b.height - center) >= extent) {
        int32_t straight = blur_edge(b.y + b.height - extent, (uint32_t)end);
        return (struct region_box){l, y, r, straight > y ? straight : y + 1};
    }
    int32_t mid = blur_edge(b.x + 0.5 * b.width, width);
    return (struct region_box){glass_cap_edge(b, radius, center, false, l, mid), y,
                               glass_cap_edge(b, radius, center, true, mid, r), y + 1};
}

static uint32_t merged_row_spans(const struct wm_panel_resolved_elem *elems, uint32_t count,
                                 float sm, float oval, int32_t y, int32_t x0, int32_t x1,
                                 int32_t spans[][2], uint32_t max_spans)
{
    uint32_t n = 0;
    float py = (float)y + 0.5f;
    int32_t x = x0;
    while (x < x1) {
        float sdf[3];
        wm_panel_sdf_eval(elems, count, sm, oval, 0.f, (float)x + 0.5f, py, sdf);
        if (sdf[0] > 0.f) {
            float step = sdf[0] > 4.f ? floorf(sdf[0] * 0.5f) : 1.f;
            if ((double)step >= (double)(x1 - x))
                break;
            x += (int32_t)step;
            continue;
        }
        int32_t s0 = x++;
        while (x < x1) {
            wm_panel_sdf_eval(elems, count, sm, oval, 0.f, (float)x + 0.5f, py, sdf);
            if (sdf[0] > 0.f)
                break;
            ++x;
        }
        if (n < max_spans) {
            spans[n][0] = s0;
            spans[n][1] = x;
        }
        ++n;
    }
    return n;
}

static struct gb_material_rect lifted_rect(struct gb_material_rect b, double policy,
                                           struct gb_glass_lift lift, uint32_t index)
{
    if (lift.element == index + 1u) {
        double zoom = (double)lift.zoom;
        b.radius = gb_material_corner(b, policy) * zoom;
        b.x -= 0.5 * b.width * (zoom - 1.);
        b.y -= 0.5 * b.height * (zoom - 1.);
        b.width *= zoom;
        b.height *= zoom;
    }
    return b;
}

int gb_surface_stage_blur(struct gb_surface *v, const struct gb_frame *frame, uint64_t revision,
                          enum gb_material_kind kind, double radius, struct gb_bytes elements,
                          struct gb_glass_lift lift)
{
    if (!v || !frame || !v->blur.enabled)
        return -EINVAL;
    int r = owned(v->shell);
    if (r || v->status.closed || !v->status.rendering || !same_frame(frame, &v->job) ||
        v->status.geometry.geometry != frame->geometry)
        return r ? r : -ESTALE;
    struct surface_blur *blur = &v->blur;
    blur->clear_pending = false;
    struct manager *manager = &v->shell->managers[BACKGROUND_EFFECT];
    /* The capability controls what the compositor displays. The protocol
     * permits persistent preferences while blur is disabled, so a subsequent
     * enable uses the shape of the currently committed frame immediately. */
    if (!manager->proxy && !blur->effect) {
        if (blur->region) {
            if ((r = credit(v->shell, 8)))
                return r;
            wl_region_destroy(blur->region);
            blur->region = nullptr;
            blur->complete = false;
        }
        if (blur->plan_valid) {
            wm_panel_plan_free(&blur->plan);
            blur->plan_valid = false;
        }
        return 0;
    }
    if (manager->proxy && blur->effect && blur->manager != manager->name) {
        if ((r = credit(v->shell, 8)))
            return r;
        ext_background_effect_surface_v1_destroy(blur->effect);
        blur->effect = nullptr;
        blur->ticket = 0;
    }
    if (!blur->effect) {
        if ((r = credit(v->shell, 16)))
            return r;
        blur->effect =
            ext_background_effect_manager_v1_get_background_effect(manager->proxy, v->proxy);
        if (!blur->effect)
            return -ENOMEM;
        blur->manager = manager->name;
        blur->geometry = 0;
    }
    if (blur->geometry != frame->geometry || blur->revision != revision || blur->kind != kind ||
        blur->lift.element != lift.element || blur->lift.zoom != lift.zoom) {
        if ((r = credit(v->shell, 12u + (blur->region ? 8u : 0u))))
            return r;
        if (blur->region)
            wl_region_destroy(blur->region);
        blur->region = wl_compositor_create_region(v->shell->managers[COMPOSITOR].proxy);
        if (!blur->region)
            return -ENOMEM;
        if (blur->plan_valid) {
            wm_panel_plan_free(&blur->plan);
            blur->plan_valid = false;
        }
        blur->geometry = frame->geometry;
        blur->revision = revision;
        blur->kind = kind;
        blur->lift = lift;
        blur->pane = 0;
        blur->row = 0;
        blur->col = 0;
        blur->complete = false;
    }
    blur->ticket = frame->ticket;
    if (blur->complete)
        return 0;
    uint32_t count = elements.length ? gb_material_rect_count(elements) : 1;
    double spacing = gb_material_spacing(elements);
    double pixel = blur->interactive ? 1. / gb_scale_factor(v->raster_scale ? v->raster_scale
                                                                            : v->compositor_scale)
                                     : 0.;
    if (count > 1u && spacing > 0.0) {
        if (!v->wl_width || !v->wl_height) {
            blur->complete = true;
            return 0;
        }
        if (!blur->plan_valid) {
            size_t eb = 0;
            if (ckd_mul(&eb, (size_t)count, sizeof(struct wm_panel_elem)))
                return -EOVERFLOW;
            struct wm_panel_elem *pe = malloc(eb);
            if (!pe)
                return -ENOMEM;
            for (uint32_t i = 0; i < count; ++i) {
                struct gb_material_rect mr =
                    gb_glass_control_rect(gb_material_rect_at(elements, i), pixel);
                pe[i] = (struct wm_panel_elem){mr.x, mr.y, mr.width, mr.height, mr.radius};
            }
            int pr =
                wm_panel_plan_build(&blur->plan, v->wl_width, v->wl_height, kind, 1.0, 0.5f, pe,
                                    count, radius < 0.0 ? -1.0 : radius, spacing, 1u << 24);
            free_sized(pe, eb);
            if (pr)
                return pr;
            /* The optical response is selected at rest. A press moves
             * that element without changing the group's ovalization. */
            if (lift.element) {
                for (uint32_t i = 0; i < blur->plan.elem_count; ++i) {
                    struct wm_panel_resolved_elem *e = &blur->plan.elems[i];
                    if (e->ordinal == lift.element - 1) {
                        wm_panel_zoom(e, lift.zoom);
                        break;
                    }
                }
            }
            blur->plan_valid = true;
        }
        float sm = blur->plan.u.smoothness;
        float oval = blur->plan.u.ovalization;
        double pad = ceil((double)sm * 0.5) + 2.;
        while (blur->pane < blur->plan.cluster_count) {
            const struct wm_panel_cluster *c = &blur->plan.clusters[blur->pane];
            const struct wm_panel_resolved_elem *ce = blur->plan.elems + c->first;
            double fx0 = (double)v->wl_width, fy0 = (double)v->wl_height, fx1 = 0.0, fy1 = 0.0;
            for (uint32_t i = 0; i < c->count; ++i) {
                double l = (double)ce[i].cx - (double)ce[i].hw;
                double t = (double)ce[i].cy - (double)ce[i].hh;
                double rr = (double)ce[i].cx + (double)ce[i].hw;
                double bb = (double)ce[i].cy + (double)ce[i].hh;
                if (l < fx0)
                    fx0 = l;
                if (t < fy0)
                    fy0 = t;
                if (rr > fx1)
                    fx1 = rr;
                if (bb > fy1)
                    fy1 = bb;
            }
            int32_t bx0 = blur_edge(fx0 - (double)pad, v->wl_width);
            int32_t by0 = blur_edge(fy0 - (double)pad, v->wl_height);
            int32_t bx1 = blur_edge(fx1 + (double)pad, v->wl_width);
            int32_t by1 = blur_edge(fy1 + (double)pad, v->wl_height);
            int32_t y = blur->row > by0 ? blur->row : by0;
            while (y < by1 && bx0 < bx1) {
                int32_t spans[8][2];
                int32_t start_x = blur->col > bx0 ? blur->col : bx0;
                uint32_t ns = merged_row_spans(ce, c->count, sm, oval, y, start_x, bx1, spans, 8u);
                if (!ns) {
                    blur->col = 0;
                    ++y;
                    continue;
                }
                if (blur->col == 0 && ns <= 8u) {
                    int32_t y1 = y + 1;
                    while (y1 < by1) {
                        int32_t next_s[8][2];
                        uint32_t nns =
                            merged_row_spans(ce, c->count, sm, oval, y1, bx0, bx1, next_s, 8u);
                        if (nns != ns || memcmp(spans, next_s, (size_t)ns * sizeof(spans[0])) != 0)
                            break;
                        ++y1;
                    }
                    if ((r = credit(v->shell, 24u * ns))) {
                        blur->row = y;
                        return r;
                    }
                    for (uint32_t k = 0; k < ns; ++k)
                        wl_region_add(blur->region, spans[k][0], y, spans[k][1] - spans[k][0],
                                      y1 - y);
                    y = y1;
                } else {
                    uint32_t emit_n = ns < 8u ? ns : 8u;
                    for (uint32_t k = 0; k < emit_n; ++k) {
                        if ((r = credit(v->shell, 24u))) {
                            blur->row = y;
                            blur->col = spans[k][0];
                            return r;
                        }
                        wl_region_add(blur->region, spans[k][0], y, spans[k][1] - spans[k][0], 1);
                    }
                    if (ns > 8u) {
                        blur->col = spans[7][1];
                    } else {
                        blur->col = 0;
                        ++y;
                    }
                }
            }
            ++blur->pane;
            blur->row = 0;
            blur->col = 0;
        }
        wm_panel_plan_free(&blur->plan);
        blur->plan_valid = false;
        blur->complete = true;
        return 0;
    }
    while (blur->pane < count) {
        struct gb_material_rect b =
            elements.length ? gb_material_rect_at(elements, blur->pane)
                            : (struct gb_material_rect){0, 0, v->wl_width, v->wl_height, -1};
        b = lifted_rect(gb_glass_control_rect(b, pixel), radius, lift, blur->pane);
        int32_t y = blur_edge(b.y, v->wl_height);
        if (blur->row > y)
            y = blur->row;
        int32_t end = blur_edge(b.y + b.height, v->wl_height);
        double corner = gb_material_corner(b, radius);
        if (b.x < v->wl_width && b.x + b.width > 0) {
            struct gb_pane_clip clip;
            const struct gb_pane_clip *wide = nullptr;
            if (corner > 16384 && y < end) {
                clip = gb_pane_clip_make(b, corner);
                wide = &clip;
            }
            while (y < end) {
                struct region_box band = blur_row(b, corner, wide, y, end, v->wl_width);
                while (band.y1 < end) {
                    struct region_box next = blur_row(b, corner, wide, band.y1, end, v->wl_width);
                    if (band.x0 != next.x0 || band.x1 != next.x1)
                        break;
                    band.y1 = next.y1;
                }
                if (band.x0 < band.x1) {
                    if ((r = credit(v->shell, 24))) {
                        blur->row = y;
                        return r;
                    }
                    wl_region_add(blur->region, band.x0, y, band.x1 - band.x0, band.y1 - y);
                }
                y = band.y1;
            }
        }
        ++blur->pane;
        blur->row = 0;
    }
    blur->complete = true;
    return 0;
}

int gb_surface_stage_clear_blur(struct gb_surface *v, const struct gb_frame *frame)
{
    if (!v || !frame)
        return -EINVAL;
    int r = owned(v->shell);
    if (r || v->status.closed || !v->status.rendering || !same_frame(frame, &v->job) ||
        v->status.geometry.geometry != frame->geometry)
        return r ? r : -ESTALE;
    struct surface_blur *blur = &v->blur;
    if (blur->region) {
        if ((r = credit(v->shell, 8)))
            return r;
        wl_region_destroy(blur->region);
        blur->region = nullptr;
    }
    if (blur->plan_valid) {
        wm_panel_plan_free(&blur->plan);
        blur->plan_valid = false;
    }
    blur->complete = false;
    blur->geometry = 0;
    blur->revision = 0;
    if (blur->effect) {
        blur->clear_pending = true;
        blur->ticket = frame->ticket;
    } else {
        blur->clear_pending = false;
    }
    return 0;
}
