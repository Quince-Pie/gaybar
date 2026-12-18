#ifndef GAYBAR_TEST_POPUP_SERVER_H
#define GAYBAR_TEST_POPUP_SERVER_H
#include "xdg-shell-server.h"
struct popup_position_probe {
    int32_t width, height, x, y, w, h, dx, dy;
    uint32_t anchor, gravity, adjust, bits;
};
struct popup_probe {
    struct wl_resource *xdg, *role, *seat;
    struct server_surface *view, *parent;
    struct popup_position_probe pos;
    uint32_t serial, moves, reposition, destroyed_order;
    bool withheld;
};
static struct popup_probe popup_roles[sizeof(views) / sizeof(*views)];
static uint32_t popup_serial, popup_destructions, popup_pongs;
static bool popup_withhold, popup_hold_move, workspace_popup;
static void position_destroy(struct wl_resource *r)
{
    free(wl_resource_get_user_data(r));
}
static void pos_size(struct wl_client *c, struct wl_resource *r, int32_t w, int32_t h)
{
    (void)c;
    struct popup_position_probe *p = wl_resource_get_user_data(r);
    CHECK(w > 0 && h > 0);
    p->width = w;
    p->height = h;
    p->bits |= 1;
}
static void pos_rect(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w,
                     int32_t h)
{
    (void)c;
    struct popup_position_probe *p = wl_resource_get_user_data(r);
    CHECK(w > 0 && h > 0);
    p->x = x;
    p->y = y;
    p->w = w;
    p->h = h;
    p->bits |= 2;
}
static void pos_anchor(struct wl_client *c, struct wl_resource *r, uint32_t v)
{
    (void)c;
    struct popup_position_probe *p = wl_resource_get_user_data(r);
    CHECK(v <= 8);
    p->anchor = v;
    p->bits |= 4;
}
static void pos_gravity(struct wl_client *c, struct wl_resource *r, uint32_t v)
{
    (void)c;
    struct popup_position_probe *p = wl_resource_get_user_data(r);
    CHECK(v <= 8);
    p->gravity = v;
    p->bits |= 8;
}
static void pos_adjust(struct wl_client *c, struct wl_resource *r, uint32_t v)
{
    (void)c;
    struct popup_position_probe *p = wl_resource_get_user_data(r);
    CHECK(v < 64);
    p->adjust = v;
    p->bits |= 16;
}
static void pos_offset(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y)
{
    (void)c;
    struct popup_position_probe *p = wl_resource_get_user_data(r);
    p->dx = x;
    p->dy = y;
    p->bits |= 32;
}
static void pos_reactive(struct wl_client *c, struct wl_resource *r)
{
    (void)c;
    ((struct popup_position_probe *)wl_resource_get_user_data(r))->bits |= 64;
}
static const struct xdg_positioner_interface pos_ops = {.destroy = destroy_resource,
                                                        .set_size = pos_size,
                                                        .set_anchor_rect = pos_rect,
                                                        .set_anchor = pos_anchor,
                                                        .set_gravity = pos_gravity,
                                                        .set_constraint_adjustment = pos_adjust,
                                                        .set_offset = pos_offset,
                                                        .set_reactive = pos_reactive};
static void wm_positioner(struct wl_client *c, struct wl_resource *m, uint32_t id)
{
    struct wl_resource *r =
        wl_resource_create(c, &xdg_positioner_interface, wl_resource_get_version(m), id);
    struct popup_position_probe *p = calloc(1, sizeof(*p));
    CHECK(r && p);
    wl_resource_set_implementation(r, &pos_ops, p, position_destroy);
}
static void popup_validate_position(struct popup_probe *p)
{
    CHECK(p->parent && p->parent->commits && (p->pos.bits & 31) == 31 && p->pos.x >= 0 &&
          p->pos.y >= 0 && (int64_t)p->pos.x + p->pos.w <= p->parent->viewport_width &&
          (int64_t)p->pos.y + p->pos.h <= p->parent->viewport_height);
}
static void popup_geometry_only(struct popup_probe *p, int32_t w, int32_t h)
{
    CHECK(p->role && p->view->initial);
    p->view->serial = ++popup_serial;
    xdg_popup_send_configure(p->role, p->pos.x + p->pos.dx, p->pos.y + p->pos.h + p->pos.dy, w, h);
    xdg_surface_send_configure(p->xdg, p->view->serial);
}
static void popup_send(struct popup_probe *p, int32_t w, int32_t h)
{
    if (p->reposition) {
        xdg_popup_send_repositioned(p->role, p->reposition);
        p->reposition = 0;
    }
    popup_geometry_only(p, w, h);
}
static void popup_first(struct server_surface *v)
{
    struct popup_probe *p = v->popup;
    popup_validate_position(p);
    CHECK(v->output == p->parent->output);
    p->withheld = popup_withhold;
    if (!popup_withhold)
        popup_send(p, workspace_popup ? 641 : p->pos.width, workspace_popup ? 440 : p->pos.height);
}
static void popup_grabbed(struct wl_client *c, struct wl_resource *r, struct wl_resource *seat,
                          uint32_t serial)
{
    (void)c;
    struct popup_probe *p = wl_resource_get_user_data(r);
    CHECK(!p->seat && !p->view->initial && p->parent);
    p->seat = seat;
    p->serial = serial;
    if (p->parent->popup)
        CHECK(p->parent->popup->seat == seat);
}
static void popup_moved(struct wl_client *c, struct wl_resource *r, struct wl_resource *pos,
                        uint32_t token)
{
    (void)c;
    struct popup_probe *p = wl_resource_get_user_data(r);
    CHECK(p->view->commits && token && !p->reposition);
    ++p->moves;
    p->reposition = token;
    p->pos = *(struct popup_position_probe *)wl_resource_get_user_data(pos);
    popup_validate_position(p);
    if (!popup_hold_move)
        popup_send(p, p->pos.width, p->pos.height);
}
static void popup_destroyed(struct wl_resource *r)
{
    struct popup_probe *p = wl_resource_get_user_data(r);
    for (unsigned i = 0; i < view_count; ++i)
        CHECK(!popup_roles[i].role || popup_roles[i].parent != p->view);
    p->role = nullptr;
    p->destroyed_order = ++popup_destructions;
}
static const struct xdg_popup_interface popup_ops = {
    .destroy = destroy_resource, .grab = popup_grabbed, .reposition = popup_moved};
static void xdg_popup_role(struct wl_client *c, struct wl_resource *r, uint32_t id,
                           struct wl_resource *parent, struct wl_resource *pos)
{
    struct popup_probe *p = wl_resource_get_user_data(r);
    CHECK(!p->role && !p->view->initial);
    if (parent) {
        p->parent = ((struct popup_probe *)wl_resource_get_user_data(parent))->view;
        CHECK(p->parent->commits);
        p->view->output = p->parent->output;
    }
    p->pos = *(struct popup_position_probe *)wl_resource_get_user_data(pos);
    p->role = wl_resource_create(c, &xdg_popup_interface, wl_resource_get_version(r), id);
    CHECK(p->role);
    wl_resource_set_implementation(p->role, &popup_ops, p, popup_destroyed);
}
static void layer_parents_popup(struct server_surface *v, struct wl_resource *r)
{
    struct popup_probe *p = wl_resource_get_user_data(r);
    CHECK(!p->parent && !p->view->initial && v->layer && v->commits);
    p->parent = v;
    p->view->output = v->output;
}
static void xdg_ack(struct wl_client *c, struct wl_resource *r, uint32_t serial)
{
    (void)c;
    struct popup_probe *p = wl_resource_get_user_data(r);
    CHECK(p->view->initial && serial == p->view->serial && serial != p->view->ack);
    p->view->ack = serial;
}
static void xdg_gone(struct wl_resource *r)
{
    struct popup_probe *p = wl_resource_get_user_data(r);
    CHECK(!p->role);
    p->xdg = nullptr;
}
static const struct xdg_surface_interface xdg_ops = {
    .destroy = destroy_resource, .get_popup = xdg_popup_role, .ack_configure = xdg_ack};
static void wm_surface(struct wl_client *c, struct wl_resource *m, uint32_t id,
                       struct wl_resource *surface)
{
    struct server_surface *v = wl_resource_get_user_data(surface);
    CHECK(!v->layer && !v->popup && !v->initial);
    struct popup_probe *p = v->popup = &popup_roles[v - views];
    p->view = v;
    p->xdg = wl_resource_create(c, &xdg_surface_interface, wl_resource_get_version(m), id);
    CHECK(p->xdg);
    wl_resource_set_implementation(p->xdg, &xdg_ops, p, xdg_gone);
}
static void wm_pong(struct wl_client *c, struct wl_resource *r, uint32_t serial)
{
    (void)c;
    (void)r;
    CHECK(serial == 901 + popup_pongs);
    ++popup_pongs;
}
static void wm_destroy(struct wl_client *c, struct wl_resource *r)
{
    for (unsigned i = 0; i < view_count; ++i)
        CHECK(!popup_roles[i].xdg);
    destroy_resource(c, r);
}
static const struct xdg_wm_base_interface wm_ops = {.destroy = wm_destroy,
                                                    .create_positioner = wm_positioner,
                                                    .get_xdg_surface = wm_surface,
                                                    .pong = wm_pong};
static void bind_wm(struct wl_client *c, void *data, uint32_t v, uint32_t id)
{
    (void)data;
    struct wl_resource *r = wl_resource_create(c, &xdg_wm_base_interface, (int)v, id);
    CHECK(r);
    wl_resource_set_implementation(r, &wm_ops, nullptr, nullptr);
    xdg_wm_base_send_ping(r, 901 + popup_pongs);
    xdg_wm_base_send_ping(r, 902 + popup_pongs);
}
#endif
