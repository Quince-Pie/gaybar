#ifndef GAYBAR_TEST_IME_SERVER_H
#define GAYBAR_TEST_IME_SERVER_H
#include "protocol/caret.h"
#include "text-input-unstable-v3-server.h"
struct ime_fixture {
    struct wl_resource *text, *focus;
    struct gb_cursor_rect rect, pending, committed;
    uint32_t serial, enables, disables, hints, purpose, pending_hints, pending_purpose,
        pending_enable, attached;
    bool enabled, has_rect, apply_rect, has_type;
};
static struct ime_fixture *tracked_methods[2];
static void ime_fixture_surface_commit(struct server_surface *view)
{
    for (unsigned i = 0; i < 2; ++i) {
        struct ime_fixture *f = tracked_methods[i];
        if (f && f->apply_rect && f->focus == view->resource) {
            f->rect = f->committed;
            f->apply_rect = false;
            if (view->buffer)
                ++f->attached;
        }
    }
}
static void ime_fixture_enter(struct ime_fixture *f, struct server_surface *v)
{
    CHECK(f->text && !f->focus);
    f->focus = v->resource;
    f->rect = (struct gb_cursor_rect){};
    zwp_text_input_v3_send_enter(f->text, f->focus);
}
static void ime_fixture_leave(struct ime_fixture *f, struct server_surface *v)
{
    CHECK(f->focus == v->resource);
    zwp_text_input_v3_send_leave(f->text, f->focus);
    f->focus = nullptr;
    f->enabled = f->apply_rect = f->has_type = f->has_rect = false;
    f->pending_enable = 0;
    f->rect = (struct gb_cursor_rect){};
}
static void ime_fixture_enable(struct wl_client *client, struct wl_resource *object)
{
    (void)client;
    struct ime_fixture *f = wl_resource_get_user_data(object);
    CHECK(f->focus);
    f->pending_enable = 1;
    f->has_rect = f->has_type = false;
}
static void ime_fixture_disable(struct wl_client *client, struct wl_resource *object)
{
    (void)client;
    struct ime_fixture *f = wl_resource_get_user_data(object);
    CHECK(f->focus);
    f->pending_enable = 2;
}
static void ime_fixture_rectangle(struct wl_client *cl, struct wl_resource *r, int32_t x, int32_t y,
                                  int32_t w, int32_t h)
{
    (void)cl;
    struct ime_fixture *f = wl_resource_get_user_data(r);
    f->pending = (struct gb_cursor_rect){x, y, w, h};
    f->has_rect = true;
}
static void ime_fixture_type(struct wl_client *cl, struct wl_resource *r, uint32_t hints,
                             uint32_t purpose)
{
    (void)cl;
    struct ime_fixture *f = wl_resource_get_user_data(r);
    f->pending_hints = hints;
    f->pending_purpose = purpose;
    f->has_type = true;
}
static void ime_fixture_cause(struct wl_client *cl, struct wl_resource *r, uint32_t cause)
{
    (void)cl;
    (void)r;
    CHECK(cause <= 1);
}
static void ime_fixture_commit(struct wl_client *cl, struct wl_resource *r)
{
    (void)cl;
    struct ime_fixture *f = wl_resource_get_user_data(r);
    ++f->serial;
    if (f->pending_enable) {
        f->enabled = f->pending_enable == 1;
        if (f->enabled)
            ++f->enables;
        else
            ++f->disables;
        f->apply_rect = false;
        f->rect = (struct gb_cursor_rect){};
        f->hints = f->purpose = 0;
        f->pending_enable = 0;
    }
    if (f->has_type) {
        f->purpose = f->pending_purpose;
        f->hints = f->pending_hints;
        f->has_type = false;
    }
    if (f->has_rect) {
        f->committed = f->pending;
        f->apply_rect = true;
        f->has_rect = false;
    }
}
static const struct zwp_text_input_v3_interface ime_requests = {
    .destroy = destroy_resource,
    .enable = ime_fixture_enable,
    .disable = ime_fixture_disable,
    .set_text_change_cause = ime_fixture_cause,
    .set_content_type = ime_fixture_type,
    .set_cursor_rectangle = ime_fixture_rectangle,
    .commit = ime_fixture_commit};
static void ime_fixture_destroyed(struct wl_resource *r)
{
    struct ime_fixture *f = wl_resource_get_user_data(r);
    CHECK(f->text == r);
    f->text = f->focus = nullptr;
}
static void ime_fixture_get(struct wl_client *cl, struct wl_resource *r, uint32_t id,
                            struct wl_resource *seat)
{
    (void)r;
    struct input_seat *s = wl_resource_get_user_data(seat);
    struct ime_fixture *f = s->ime;
    CHECK(f && !f->text);
    f->serial = 0;
    f->enabled = false;
    f->text = wl_resource_create(cl, &zwp_text_input_v3_interface, 2, id);
    CHECK(f->text);
    wl_resource_set_implementation(f->text, &ime_requests, f, ime_fixture_destroyed);
}
static const struct zwp_text_input_manager_v3_interface ime_manager_requests = {
    .destroy = destroy_resource, .get_text_input = ime_fixture_get};
static void ime_fixture_bind(struct wl_client *cl, void *data, uint32_t version, uint32_t id)
{
    (void)data;
    CHECK(version == 2);
    struct wl_resource *r = wl_resource_create(cl, &zwp_text_input_manager_v3_interface, 2, id);
    CHECK(r);
    wl_resource_set_implementation(r, &ime_manager_requests, nullptr, nullptr);
}
#endif
