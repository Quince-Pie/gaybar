/* One display owner. The seat provenance remains live independently of the
 * pointer frame, scene snapshots, and the native output-write wait. */
struct gb_popup_ticket {
    struct pointer_memory *memory;
    struct pointer_seat *seat;
    uint64_t device, surface;
    uint32_t serial;
};
int gb_shell_popup_ticket(struct gb_shell *s, const struct gb_pointer_frame *f, uint64_t origin,
                          uint64_t event, struct gb_popup_ticket **out)
{
    if (!out)
        return -EINVAL;
    *out = nullptr;
    uint64_t surface;
    uint32_t serial;
    int r = gesture_record(s, f, origin, event, &surface, &serial);
    if (r)
        return r;
    if (f->seat->references == UINT64_MAX || f->memory->references == UINT64_MAX)
        return -EOVERFLOW;
    r = pointer_space(f->memory, sizeof(struct gb_popup_ticket));
    if (r)
        return r;
    struct gb_popup_ticket *t = malloc(sizeof(*t));
    if (!t)
        return -ENOMEM;
    *t = (struct gb_popup_ticket){f->memory, f->seat, f->info.device, surface, serial};
    ++t->seat->references;
    ++t->memory->references;
    t->memory->used += sizeof(*t);
    s->popups_requested = true;
    *out = t;
    return 0;
}
void gb_popup_ticket_release(struct gb_popup_ticket **out)
{
    if (!out || !*out)
        return;
    struct gb_popup_ticket *t = *out;
    struct pointer_memory *m = t->memory;
    if (m->owner != &owner_cookie)
        abort();
    if (t->seat)
        pointer_seat_release(t->seat);
    m->used -= sizeof(*t);
    free(t);
    *out = nullptr;
    pointer_memory_release(m);
}
static void dismiss_surface(struct gb_surface *root)
{
    if (!root || root->status.closed)
        return;
    struct gb_surface *v = root;
    bool descend = true;
    for (;;) {
        if (descend)
            while (v->popup_children && !v->status.closed)
                v = v->popup_children;
        if (!v->status.closed) {
            v->status.closed = true;
            changed(v, GB_SURFACE_MAINTENANCE);
        }
        if (v == root)
            break;
        struct gb_surface *sibling = v->popup->sibling;
        descend = sibling != nullptr;
        v = descend ? sibling : v->popup->parent;
    }
}
static void popup_revoke_seat(struct pointer_seat *seat)
{
    for (struct gb_surface *v = seat->popups; v; v = v->popup->seat_next)
        dismiss_surface(v);
}
static int popup_rect(const struct gb_surface *parent, struct gb_sp120_rect from,
                      struct gb_popup_rect *to)
{
    if (from.u1 <= from.u0 || from.v1 <= from.v0)
        return -EINVAL;
    bool ov = false;
    int32_t x0 = scale_fixed_to_i32_checked(from.u0, 14400, parent->ui_scale, false, &ov);
    int32_t y0 = scale_fixed_to_i32_checked(from.v0, 14400, parent->ui_scale, false, &ov);
    int32_t x1 = scale_fixed_to_i32_checked(from.u1, 14400, parent->ui_scale, true, &ov);
    int32_t y1 = scale_fixed_to_i32_checked(from.v1, 14400, parent->ui_scale, true, &ov);
    if (ov)
        return -ERANGE;
    int32_t max_w = parent->destination_width > (uint32_t)INT32_MAX
                        ? INT32_MAX
                        : (int32_t)parent->destination_width;
    int32_t max_h = parent->destination_height > (uint32_t)INT32_MAX
                        ? INT32_MAX
                        : (int32_t)parent->destination_height;
    if (x0 < 0)
        x0 = 0;
    if (y0 < 0)
        y0 = 0;
    if (x1 > max_w)
        x1 = max_w;
    if (y1 > max_h)
        y1 = max_h;
    if (x1 <= x0 || y1 <= y0)
        return -ESTALE;
    *to = (struct gb_popup_rect){x0, y0, x1 - x0, y1 - y0};
    return 0;
}
int gb_surface_popup_anchor(const struct gb_surface *parent, struct gb_sp120_rect anchor,
                            struct gb_popup_rect *clipped)
{
    if (!parent || !clipped)
        return -EINVAL;
    int r = owned(parent->shell);
    if (r)
        return r;
    if (parent->status.closed || !parent->status.commits || !parent->destination_width ||
        !parent->destination_height)
        return -ESTALE;
    return popup_rect(parent, anchor, clipped);
}
static struct xdg_positioner *popup_positioner(struct gb_surface *v,
                                               const struct gb_popup_rect *rect)
{
    struct popup_role *p = v->popup;
    uint32_t pos_w = p->policy.width, pos_h = p->policy.height;
    int32_t off_x = p->policy.offset_x, off_y = p->policy.offset_y;
    if (ui_scale_u32(v->ui_scale, p->policy.width, &pos_w) ||
        ui_scale_u32(v->ui_scale, p->policy.height, &pos_h) ||
        ui_scale_i32(v->ui_scale, p->policy.offset_x, &off_x) ||
        ui_scale_i32(v->ui_scale, p->policy.offset_y, &off_y))
        return nullptr;
    struct xdg_positioner *pos =
        xdg_wm_base_create_positioner(v->shell->managers[POPUP_MANAGER].proxy);
    if (!pos)
        return nullptr;
    uint32_t anchor = p->policy.rules & 15, gravity = (p->policy.rules >> 4) & 15;
    uint32_t sides = p->parent->anchors;
    bool above = !p->parent->popup && (sides & 3) == 2,
         side = p->parent->popup || (((sides & 3) == 0 || (sides & 3) == 3) &&
                                     ((sides & 12) == 4 || (sides & 12) == 8));
    bool left = side && !p->parent->popup && (sides & 12) == 8;
    bool pointer = anchor == GB_POPUP_POINTER;
    if (pointer) {
        anchor = XDG_POSITIONER_ANCHOR_NONE;
        if (gravity == GB_POPUP_AUTO_EDGE)
            gravity = above  ? XDG_POSITIONER_GRAVITY_TOP
                      : left ? XDG_POSITIONER_GRAVITY_LEFT
                      : side ? XDG_POSITIONER_GRAVITY_RIGHT
                             : XDG_POSITIONER_GRAVITY_BOTTOM;
    } else if (anchor == GB_POPUP_AUTO_EDGE)
        anchor = above || left ? XDG_POSITIONER_ANCHOR_TOP_LEFT
                 : side        ? XDG_POSITIONER_ANCHOR_TOP_RIGHT
                               : XDG_POSITIONER_ANCHOR_BOTTOM_LEFT;
    if (gravity == GB_POPUP_AUTO_EDGE)
        gravity = above  ? XDG_POSITIONER_GRAVITY_TOP_RIGHT
                  : left ? XDG_POSITIONER_GRAVITY_BOTTOM_LEFT
                         : XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT;
    xdg_positioner_set_size(pos, (int32_t)pos_w, (int32_t)pos_h);
    xdg_positioner_set_anchor_rect(pos, rect->x, rect->y, pointer ? 1 : rect->width,
                                   pointer ? 1 : rect->height);
    xdg_positioner_set_anchor(pos, anchor);
    xdg_positioner_set_gravity(pos, gravity);
    xdg_positioner_set_constraint_adjustment(pos, (p->policy.rules >> 8) & 63u);
    if (off_x || off_y)
        xdg_positioner_set_offset(pos, off_x, off_y);
    if (p->policy.rules & GB_POPUP_REACTIVE)
        xdg_positioner_set_reactive(pos);
    return pos;
}
static void popup_geometry(void *owner, struct xdg_popup *proxy, int32_t x, int32_t y, int32_t w,
                           int32_t h)
{
    (void)proxy;
    struct gb_surface *v = owner;
    if (v->status.closed)
        return;
    struct popup_role *p = v->popup;
    p->x = x;
    p->y = y;
    p->width = w;
    p->height = h;
    p->geometry_seen = true;
}
static void popup_configure(void *owner, struct xdg_surface *proxy, uint32_t serial)
{
    (void)proxy;
    struct gb_surface *v = owner;
    if (v->status.closed)
        return;
    struct popup_role *p = v->popup;
    if (!p->geometry_seen || p->width <= 0 || p->height <= 0) {
        v->status.error = -EPROTO;
        dismiss_surface(v);
        return;
    }
    if (p->repositioned) {
        p->inflight = 0;
        p->repositioned = false;
    }
    configure(v, nullptr, serial, (uint32_t)p->width, (uint32_t)p->height);
}
static void popup_done(void *owner, struct xdg_popup *proxy)
{
    (void)proxy;
    dismiss_surface(owner);
}
static void popup_positioned(void *owner, struct xdg_popup *proxy, uint32_t token)
{
    (void)proxy;
    struct gb_surface *v = owner;
    if (v->status.closed)
        return;
    struct popup_role *p = v->popup;
    if (!p->inflight || p->inflight != token || p->repositioned) {
        v->status.error = -EPROTO;
        dismiss_surface(v);
        return;
    }
    p->repositioned = true;
}
static const struct xdg_surface_listener popup_surface_listener = {popup_configure};
static const struct xdg_popup_listener popup_listener = {popup_geometry, popup_done,
                                                         popup_positioned};
static int popup_attach(struct gb_surface *v, uint32_t serial)
{
    struct popup_role *p = v->popup;
    p->xdg = xdg_wm_base_get_xdg_surface(v->shell->managers[POPUP_MANAGER].proxy, v->proxy);
    if (!p->xdg)
        return -ENOMEM;
    if (xdg_surface_add_listener(p->xdg, &popup_surface_listener, v))
        abort();
    struct xdg_positioner *pos = popup_positioner(v, &p->wanted);
    if (!pos)
        return -ENOMEM;
    p->role =
        xdg_surface_get_popup(p->xdg, p->parent->popup ? p->parent->popup->xdg : nullptr, pos);
    xdg_positioner_destroy(pos);
    if (!p->role)
        return -ENOMEM;
    if (xdg_popup_add_listener(p->role, &popup_listener, v))
        abort();
    if (!p->parent->popup)
        zwlr_layer_surface_v1_get_popup(p->parent->layer, p->role);
    if (p->policy.rules & GB_POPUP_GRAB)
        xdg_popup_grab(p->role, p->seat->proxy, serial);
    p->sent = p->wanted;
    p->sent_width = p->policy.width;
    p->sent_height = p->policy.height;
    return 0;
}
static void popup_destroy_role(struct popup_role *p)
{
    if (p->role)
        xdg_popup_destroy(p->role);
    if (p->xdg)
        xdg_surface_destroy(p->xdg);
    p->role = nullptr;
    p->xdg = nullptr;
}
static void popup_link(struct gb_surface *v)
{
    struct popup_role *p = v->popup;
    p->sibling = p->parent->popup_children;
    p->sibling_link = &p->parent->popup_children;
    if (p->sibling)
        p->sibling->popup->sibling_link = &p->sibling;
    p->parent->popup_children = v;
    p->seat_next = p->seat->popups;
    p->seat_link = &p->seat->popups;
    if (p->seat_next)
        p->seat_next->popup->seat_link = &p->seat_next;
    p->seat->popups = v;
    if (p->policy.rules & GB_POPUP_GRAB)
        p->seat->popup_grab = v;
    ++v->shell->popup_roles;
    struct gb_surface *root = p->parent;
    while (root->popup)
        root = root->popup->parent;
    if (v->keyboard_input) {
        p->keyboard_promoted = true;
        ++root->popup_keyboard_children;
    }
    autohide_surface_activity(root);
}
static void popup_unlink(struct gb_surface *v)
{
    struct popup_role *p = v->popup;
    struct gb_surface *root = p->parent;
    while (root->popup)
        root = root->popup->parent;
    if (v->popup_children)
        abort();
    popup_destroy_role(p);
    if (p->keyboard_promoted) {
        p->keyboard_promoted = false;
        if (!root->popup_keyboard_children)
            abort();
        if (!--root->popup_keyboard_children && !root->status.closed &&
            root->sent_keyboard_mode != desired_layer_keyboard_mode(root)) {
            root->layer_state_dirty = true;
            changed(root, GB_SURFACE_MAINTENANCE);
        }
    }
    *p->sibling_link = p->sibling;
    if (p->sibling)
        p->sibling->popup->sibling_link = p->sibling_link;
    *p->seat_link = p->seat_next;
    if (p->seat_next)
        p->seat_next->popup->seat_link = p->seat_link;
    if (p->policy.rules & GB_POPUP_GRAB) {
        if (p->seat->popup_grab != v)
            abort();
        p->seat->popup_grab = p->parent->popup ? p->parent : nullptr;
    }
    pointer_seat_release(p->seat);
    --v->shell->popup_roles;
    if (p->parent->status.closed)
        changed(p->parent, GB_SURFACE_MAINTENANCE);
    autohide_surface_activity(root);
    free(p);
    v->popup = nullptr;
}
static int popup_move(struct gb_surface *v)
{
    struct popup_role *p = v->popup;
    if (p->token == UINT32_MAX)
        return -EOVERFLOW;
    int r = credit(v->shell, 112u + ((p->policy.offset_x || p->policy.offset_y) ? 16u : 0u) +
                                 ((p->policy.rules & GB_POPUP_REACTIVE) ? 8u : 0u));
    if (r)
        return r;
    struct xdg_positioner *pos = popup_positioner(v, &p->wanted);
    if (!pos)
        return -ENOMEM;
    xdg_popup_reposition(p->role, pos, ++p->token);
    xdg_positioner_destroy(pos);
    p->inflight = p->token;
    p->sent = p->wanted;
    p->sent_width = p->policy.width;
    p->sent_height = p->policy.height;
    return 0;
}
int gb_surface_popup_reposition(struct gb_surface *v, struct gb_sp120_rect from)
{
    if (!v || !v->popup)
        return -EINVAL;
    int r = owned(v->shell);
    if (r)
        return r;
    if (v->status.closed || v->popup->parent->status.closed)
        return -ESTALE;
    struct gb_popup_rect rect;
    r = popup_rect(v->popup->parent, from, &rect);
    if (r)
        return r;
    if (!memcmp(&v->popup->wanted, &rect, sizeof(rect)))
        return 0;
    v->popup->wanted = rect;
    changed(v, GB_SURFACE_MAINTENANCE);
    return 0;
}
int gb_surface_popup_resize(struct gb_surface *v, uint32_t width, uint32_t height,
                            struct gb_sp120_rect from)
{
    if (!v || !v->popup || !width || !height || width > INT32_MAX || height > INT32_MAX)
        return -EINVAL;
    int r = owned(v->shell);
    if (r)
        return r;
    if (v->status.closed || v->popup->parent->status.closed)
        return -ESTALE;
    struct gb_popup_rect rect;
    r = popup_rect(v->popup->parent, from, &rect);
    if (r)
        return r;
    struct popup_role *p = v->popup;
    uint32_t pref_w = width, pref_h = height;
    if ((r = ui_scale_u32(v->ui_scale, width, &pref_w)) < 0 ||
        (r = ui_scale_u32(v->ui_scale, height, &pref_h)) < 0)
        return r;
    if (p->policy.width == width && p->policy.height == height &&
        !memcmp(&p->wanted, &rect, sizeof(rect)))
        return 0;
    p->policy.width = width;
    p->policy.height = height;
    p->wanted = rect;
    v->preferred_width = pref_w;
    v->preferred_height = pref_h;
    changed(v, GB_SURFACE_MAINTENANCE);
    return 0;
}
