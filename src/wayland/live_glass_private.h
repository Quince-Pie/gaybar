/* A group belongs to one popup. Construction can span writable events.
 * Only apply/clear affects pending wl_surface state, and both are emitted
 * inside the matching buffer's non-failing commit section. */
static bool glass_fixed_fits(double x)
{
    return x >= (double)INT32_MIN / 256. && x <= (double)INT32_MAX / 256.;
}

int gb_surface_stage_glass(struct gb_surface *v, const struct gb_frame *frame, uint64_t revision,
                           struct gb_panel_material material, double radius, struct gb_bytes group,
                           uint32_t hover, uint32_t press, const struct gb_glass_feedback *f,
                           bool cached_sdf)
{
    if (!v || !frame || !v->popup || !v->blur.enabled || !f || !group.data || group.length < 16)
        return -EINVAL;
    int r = owned(v->shell);
    if (r || v->status.closed || !v->status.rendering || !same_frame(frame, &v->job) ||
        v->status.geometry.geometry != frame->geometry)
        return r ? r : -ESTALE;
    struct manager *manager = &v->shell->managers[LIVE_GLASS];
    if (!manager->proxy || !has_global(v->shell, manager->name))
        return -ENOTSUP;
    struct popup_glass *g = &v->popup->glass;
    g->ticket = 0;
    uint32_t count = gb_material_rect_count(group);
    double spacing = gb_material_spacing(group);
    if (hover > count || press > count || material.kind < GB_MATERIAL_REGULAR_LIGHT ||
        material.kind > GB_MATERIAL_CLEAR_DARK_INACTIVE ||
        !(material.tint_amount >= 0 && material.tint_amount <= 1) ||
        !(f->lift >= -0.25f && f->lift <= 1.5f && f->glow >= 0.f && f->glow <= 1.f &&
          f->spread >= 0.f && f->spread <= 4.f) ||
        !glass_fixed_fits(spacing) || !glass_fixed_fits((double)f->press_x) ||
        !glass_fixed_fits((double)f->press_y))
        return -ERANGE;
    if ((count != 0) != (g->group != nullptr) || g->geometry != frame->geometry ||
        g->revision != revision || g->radius != radius || g->manager != manager->name) {
        if (!gb_material_group_valid(group) || gb_material_uses_view(group) ||
            (!isfinite(radius) || (radius < 0 && radius != -1)))
            return -EINVAL;
        uint32_t bytes = (g->group ? 8u : 0u) + (count ? 12u : 0u);
        if (bytes && (r = credit(v->shell, bytes)))
            return r;
        if (g->group)
            gaybar_live_glass_group_v2_destroy(g->group);
        *g = (struct popup_glass){.geometry = frame->geometry,
                                  .revision = revision,
                                  .radius = radius,
                                  .manager = manager->name};
        if (count) {
            g->group = gaybar_live_glass_manager_v2_create_group(manager->proxy);
            if (!g->group)
                return v->shell->error = -ENOMEM;
        }
    }
    if (g->sent < count) {
        double pixel =
            1. / gb_scale_factor(v->raster_scale ? v->raster_scale : v->compositor_scale);
        for (; g->sent < count; ++g->sent) {
            struct gb_material_rect b = gb_material_rect_at(group, g->sent);
            if (v->blur.interactive)
                b = gb_glass_control_rect(b, pixel);
            double corner = gb_material_corner(b, radius);
            if (!glass_fixed_fits(b.x) || !glass_fixed_fits(b.y) || !glass_fixed_fits(b.width) ||
                !glass_fixed_fits(b.height) || !glass_fixed_fits(corner))
                return -ERANGE;
            if ((r = credit(v->shell, 28)))
                return r;
            gaybar_live_glass_group_v2_add(g->group, wl_fixed_from_double(b.x),
                                           wl_fixed_from_double(b.y), wl_fixed_from_double(b.width),
                                           wl_fixed_from_double(b.height),
                                           wl_fixed_from_double(corner));
        }
    }

    struct glass_parameters next = {
        .kind = material.kind,
        .tint = (uint32_t)lroundf(material.tint_amount * 65536.f),
        .spacing = wl_fixed_from_double(spacing),
        .hover = hover,
        .press = press,
        .flags = (f->contact == GB_GLASS_DOWN ? 1u : 0u) | (cached_sdf ? 2u : 0u),
    };
    if (press) {
        next.x = wl_fixed_from_double((double)f->press_x);
        next.y = wl_fixed_from_double((double)f->press_y);
        next.lift = (int32_t)lroundf(f->lift * 65536.f);
        next.glow = (uint32_t)lroundf(f->glow * 65536.f);
        next.spread = (uint32_t)lroundf(f->spread * 65536.f);
    }
    /* Text-only frames reuse the committed surface state. A cancelled
     * ticket never marks its parameters as applied. */
    if (!g->applied || (count && memcmp(&g->parameters, &next, sizeof(next)))) {
        g->parameters = next;
        g->applied = false;
        g->ticket = frame->ticket;
    }
    return 0;
}

/* The manager may disappear while a completed frame waits for credit.
 * Check before either presenter starts committing. A rejection must take
 * the same ownership-release path as a cancelled render. */
static bool live_glass_ready(const struct gb_surface *v, const struct gb_frame *frame)
{
    if (!v->popup)
        return true;
    const struct popup_glass *g = &v->popup->glass;
    /* Reusing applied material still delegates this foreground. */
    if (!g->manager || (!g->group && g->ticket != frame->ticket))
        return true;
    if (g->geometry != frame->geometry || (!g->applied && g->ticket != frame->ticket))
        return false;
    const struct manager *manager = &v->shell->managers[LIVE_GLASS];
    return manager->proxy && manager->name == v->popup->glass.manager &&
           has_global(v->shell, manager->name);
}

static void apply_live_glass(struct gb_surface *v, const struct gb_frame *frame)
{
    struct popup_glass *g = &v->popup->glass;
    if (!g->ticket || g->ticket != frame->ticket || g->geometry != frame->geometry)
        return;
    const struct glass_parameters *p = &g->parameters;
    if (g->group)
        gaybar_live_glass_group_v2_apply(g->group, v->proxy, p->kind, p->tint, p->spacing, p->hover,
                                         p->press, p->flags, p->x, p->y, p->lift, p->glow,
                                         p->spread);
    else
        gaybar_live_glass_manager_v2_clear(v->shell->managers[LIVE_GLASS].proxy, v->proxy);
    g->ticket = 0;
    g->applied = true;
}
