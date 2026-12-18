#ifndef GAYBAR_TEST_SURFACE_SERVER_H
#define GAYBAR_TEST_SURFACE_SERVER_H
#include "../support.h"
#include "fractional-scale-v1-server.h"
#include "viewporter-server.h"
#include "wayland/shell.h"
#include "wlr-layer-shell-unstable-v1-server.h"
#include <fcntl.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>
#include <wayland-server.h>

struct output_fixture {
    struct wl_global *global;
    struct wl_resource *resource;
    const char *name;
    uint32_t binds;
    const int32_t *millimetres;
    const char *description;
};
struct server_region_rect {
    int32_t x, y, width, height;
};
struct server_region {
    struct server_region_rect rects[32];
    uint32_t count;
};
struct server_surface {
    struct popup_probe *popup;
    struct wl_resource *color;
    unsigned color_pending, color_committed;
    struct gb_damage pending_damage, committed_damage;
    struct server_region pending_opaque, committed_opaque;
    struct server_region pending_input, committed_input;
    struct wl_resource *resource, *layer, *viewport, *fractional, *frame, *buffer;
    struct output_fixture *output;
    uint32_t serial, ack, commits, empty_commits, total_commits;
    uint32_t opaque_region_requests, input_region_requests;
    int32_t width, height, viewport_width, viewport_height;
    wl_fixed_t source_width, source_height;
    uint32_t source_requests, destination_requests, keyboard_interactivity;
    bool initial, destroyed, keyboard_interactivity_set;
    bool has_pending_opaque, has_committed_opaque;
    bool has_pending_input, has_committed_input;
    struct wl_list held;
};
struct held_buffer {
    struct wl_list link;
    struct wl_listener destroyed;
    struct wl_resource *resource;
};
static struct wl_display *server;
static struct server_surface views[24];
static unsigned view_count;
static bool automatic_server, client_alive;
static const char *expected_namespace = "gaybar-test";
static const char *hold_output;
static struct server_surface *hold_after_destroy;
static bool (*defer_initial_configure)(struct server_surface *);
static uint32_t expected_background = UINT32_C(0xff203040);
static uint32_t fixture_height = 31;
static void (*inspect_pixels)(struct server_surface *, struct wl_shm_buffer *);
static void (*inspect_native_buffer)(struct server_surface *);
static void (*inspect_commit)(struct server_surface *);
static void (*popup_initial)(struct server_surface *);
static void (*popup_parent_layer)(struct server_surface *, struct wl_resource *);
static struct wl_listener client_death;
static unsigned pools_created, pools_destroyed, buffers_created, buffers_destroyed;
static void record_protocol(void *data, enum wl_protocol_logger_type direction,
                            const struct wl_protocol_logger_message *message)
{
    (void)data;
    if (direction != WL_PROTOCOL_LOGGER_REQUEST)
        return;
    const char *interface = wl_resource_get_class(message->resource);
    if (!strcmp(interface, "wl_buffer") && !strcmp(message->message->name, "destroy"))
        ++buffers_destroyed;
    if (!strcmp(interface, "wl_shm") && !strcmp(message->message->name, "create_pool"))
        ++pools_created;
    if (!strcmp(interface, "wl_shm_pool")) {
        if (!strcmp(message->message->name, "destroy"))
            ++pools_destroyed;
        if (!strcmp(message->message->name, "create_buffer"))
            ++buffers_created;
    }
}
static void client_destroyed(struct wl_listener *listener, void *data)
{
    (void)listener;
    (void)data;
    client_alive = false;
}
static void held_destroyed(struct wl_listener *listener, void *data)
{
    (void)data;
    struct held_buffer *held = wl_container_of(listener, held, destroyed);
    CHECK(!client_alive); /* The client may not discard an unreleased buffer. */
    wl_list_remove(&held->destroyed.link);
    wl_list_remove(&held->link);
    free(held);
}
static void release_oldest(struct server_surface *v)
{
    CHECK(!wl_list_empty(&v->held));
    struct held_buffer *held = wl_container_of(v->held.next, held, link);
    wl_buffer_send_release(held->resource);
    wl_list_remove(&held->destroyed.link);
    wl_list_remove(&held->link);
    free(held);
}
static void destroy_resource(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    wl_resource_destroy(resource);
}
static void server_region_add(struct wl_client *client, struct wl_resource *resource, int32_t x,
                              int32_t y, int32_t w, int32_t h)
{
    (void)client;
    struct server_region *reg = wl_resource_get_user_data(resource);
    CHECK(reg && reg->count < sizeof(reg->rects) / sizeof(*reg->rects));
    reg->rects[reg->count++] = (struct server_region_rect){x, y, w, h};
}
static void server_region_sub(struct wl_client *client, struct wl_resource *resource, int32_t x,
                              int32_t y, int32_t w, int32_t h)
{
    (void)client;
    (void)resource;
    (void)x;
    (void)y;
    (void)w;
    (void)h;
}
static void server_region_destroyed(struct wl_resource *resource)
{
    free(wl_resource_get_user_data(resource));
}
static void surface_damage_legacy(struct wl_client *client, struct wl_resource *resource, int32_t x,
                                  int32_t y, int32_t w, int32_t h)
{
    (void)client;
    (void)resource;
    (void)x;
    (void)y;
    (void)w;
    (void)h;
}
static void surface_damage_buffer(struct wl_client *client, struct wl_resource *resource, int32_t x,
                                  int32_t y, int32_t w, int32_t h)
{
    (void)client;
    struct server_surface *v = wl_resource_get_user_data(resource);
    CHECK(x >= 0 && y >= 0 && w > 0 && h > 0 && x <= INT32_MAX - w && y <= INT32_MAX - h);
    CHECK(v->pending_damage.count < GB_DAMAGE_RECTS);
    v->pending_damage.rects[v->pending_damage.count++] =
        (struct gb_damage_rect){x, y, x + w, y + h};
}
static const struct wl_region_interface region_implementation = {
    destroy_resource, server_region_add, server_region_sub};
static void create_region(struct wl_client *client, struct wl_resource *resource, uint32_t id)
{
    (void)resource;
    struct server_region *data = calloc(1, sizeof(*data));
    CHECK(data);
    struct wl_resource *region = wl_resource_create(client, &wl_region_interface, 1, id);
    CHECK(region);
    wl_resource_set_implementation(region, &region_implementation, data, server_region_destroyed);
}
static void surface_destroyed(struct wl_resource *resource)
{
    struct server_surface *v = wl_resource_get_user_data(resource);
    if (automatic_server && client_alive) {
        while (v != hold_after_destroy && !wl_list_empty(&v->held))
            release_oldest(v);
        if (v->frame) {
            wl_resource_destroy(v->frame);
            v->frame = nullptr;
        }
    }
    v->destroyed = true;
    v->resource = nullptr;
}
static void attach(struct wl_client *client, struct wl_resource *resource,
                   struct wl_resource *buffer, int32_t x, int32_t y)
{
    (void)client;
    CHECK(x == 0 && y == 0);
    struct server_surface *v = wl_resource_get_user_data(resource);
    CHECK(!v->buffer);
    v->buffer = buffer;
}
static void request_frame(struct wl_client *client, struct wl_resource *resource, uint32_t id)
{
    struct server_surface *v = wl_resource_get_user_data(resource);
    CHECK(!v->frame);
    v->frame = wl_resource_create(client, &wl_callback_interface, 1, id);
    CHECK(v->frame);
}
static void server_set_opaque_region(struct wl_client *client, struct wl_resource *resource,
                                     struct wl_resource *r)
{
    (void)client;
    struct server_surface *v = wl_resource_get_user_data(resource);
    ++v->opaque_region_requests;
    if (!r) {
        v->has_pending_opaque = false;
        memset(&v->pending_opaque, 0, sizeof(v->pending_opaque));
    } else {
        struct server_region *sr = wl_resource_get_user_data(r);
        CHECK(sr);
        v->pending_opaque = *sr;
        v->has_pending_opaque = true;
    }
}
static void server_set_input_region(struct wl_client *client, struct wl_resource *resource,
                                    struct wl_resource *r)
{
    (void)client;
    struct server_surface *v = wl_resource_get_user_data(resource);
    ++v->input_region_requests;
    if (!r) {
        v->has_pending_input = false;
        memset(&v->pending_input, 0, sizeof(v->pending_input));
    } else {
        struct server_region *sr = wl_resource_get_user_data(r);
        CHECK(sr);
        v->pending_input = *sr;
        v->has_pending_input = true;
    }
}
static void set_transform(struct wl_client *client, struct wl_resource *resource, int32_t transform)
{
    (void)client;
    (void)resource;
    CHECK(transform == WL_OUTPUT_TRANSFORM_NORMAL);
}
static void set_scale(struct wl_client *client, struct wl_resource *resource, int32_t scale)
{
    (void)client;
    (void)resource;
    CHECK(scale == 1);
}
static void offset(struct wl_client *client, struct wl_resource *resource, int32_t x, int32_t y)
{
    (void)client;
    (void)resource;
    CHECK(!x && !y);
}
static void commit(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    struct server_surface *v = wl_resource_get_user_data(resource);
    CHECK((v->layer || v->popup) && v->fractional && v->viewport);
    ++v->total_commits;
    v->color_committed = v->color_pending;
    v->committed_damage = v->pending_damage;
    v->pending_damage.count = 0;
    v->committed_opaque = v->pending_opaque;
    v->has_committed_opaque = v->has_pending_opaque;
    v->committed_input = v->pending_input;
    v->has_committed_input = v->has_pending_input;
    if (inspect_commit)
        inspect_commit(v);
    if (!v->initial) {
        CHECK(!v->buffer && !v->frame);
        v->initial = true;
        v->serial = UINT32_MAX;
        wp_fractional_scale_v1_send_preferred_scale(v->fractional, 150);
        if (v->popup) {
            CHECK(popup_initial);
            popup_initial(v);
        } else if (!defer_initial_configure || !defer_initial_configure(v))
            zwlr_layer_surface_v1_send_configure(v->layer, v->serial, 641, fixture_height);
        wl_surface_send_enter(resource, v->output->resource);
        wl_surface_send_preferred_buffer_scale(resource, 2);
        wl_surface_send_preferred_buffer_transform(resource, WL_OUTPUT_TRANSFORM_90);
        return;
    }
    CHECK(v->ack == v->serial);
    if (!v->buffer) {
        ++v->empty_commits;
        return; /* An unchanged configure needs no new pixels. */
    }
    CHECK(v->buffer && v->frame);
    if (v->color)
        CHECK(v->color_committed);
    CHECK(v->viewport_width > 0 && v->viewport_height > 0);
    struct wl_shm_buffer *buffer = wl_shm_buffer_get(v->buffer);
    if (inspect_native_buffer) {
        inspect_native_buffer(v);
        v->buffer = nullptr;
        ++v->commits;
        return;
    }
    CHECK(buffer);
    CHECK(!v->source_width ||
          (v->source_width > 0 && v->source_height > 0 &&
           v->source_width <= (int64_t)wl_shm_buffer_get_width(buffer) * 256 &&
           v->source_height <= (int64_t)wl_shm_buffer_get_height(buffer) * 256));
    wl_shm_buffer_begin_access(buffer);
    CHECK(*(uint32_t *)wl_shm_buffer_get_data(buffer) == expected_background);
    if (inspect_pixels)
        inspect_pixels(v, buffer);
    wl_shm_buffer_end_access(buffer);
    struct held_buffer *held = calloc(1, sizeof(*held));
    CHECK(held);
    held->resource = v->buffer;
    held->destroyed.notify = held_destroyed;
    wl_resource_add_destroy_listener(v->buffer, &held->destroyed);
    wl_list_insert(v->held.prev, &held->link);
    v->buffer = nullptr;
    ++v->commits;
    if (automatic_server && (!hold_output || strcmp(v->output->name, hold_output))) {
        wl_callback_send_done(v->frame, 7);
        wl_resource_destroy(v->frame);
        v->frame = nullptr;
        while (!wl_list_empty(&v->held))
            release_oldest(v);
    }
}
static const struct wl_surface_interface surface_implementation = {
    .destroy = destroy_resource,
    .attach = attach,
    .damage = surface_damage_legacy,
    .frame = request_frame,
    .set_opaque_region = server_set_opaque_region,
    .set_input_region = server_set_input_region,
    .commit = commit,
    .set_buffer_transform = set_transform,
    .set_buffer_scale = set_scale,
    .damage_buffer = surface_damage_buffer,
    .offset = offset};
static void create_surface(struct wl_client *client, struct wl_resource *resource, uint32_t id)
{
    CHECK(view_count < sizeof(views) / sizeof(*views));
    struct server_surface *v = &views[view_count++];
    wl_list_init(&v->held);
    v->resource =
        wl_resource_create(client, &wl_surface_interface, wl_resource_get_version(resource), id);
    CHECK(v->resource);
    wl_resource_set_implementation(v->resource, &surface_implementation, v, surface_destroyed);
}
static const struct wl_compositor_interface compositor_implementation = {
    .create_surface = create_surface, .create_region = create_region};
static void bind_compositor(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    (void)data;
    struct wl_resource *r = wl_resource_create(client, &wl_compositor_interface, (int)version, id);
    CHECK(r);
    wl_resource_set_implementation(r, &compositor_implementation, nullptr, nullptr);
}
static const struct wl_output_interface output_implementation = {.release = destroy_resource};
static void bind_output(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    struct output_fixture *o = data;
    ++o->binds;
    o->resource = wl_resource_create(client, &wl_output_interface, (int)version, id);
    CHECK(o->resource);
    wl_resource_set_implementation(o->resource, &output_implementation, o, nullptr);
    wl_output_send_geometry(o->resource, 0, 0, o->millimetres ? o->millimetres[0] : 600,
                            o->millimetres ? o->millimetres[1] : 340, WL_OUTPUT_SUBPIXEL_UNKNOWN,
                            "fixture", "panel", WL_OUTPUT_TRANSFORM_NORMAL);
    wl_output_send_mode(o->resource, WL_OUTPUT_MODE_CURRENT, 1920, 1080, 60000);
    wl_output_send_name(o->resource, o->name);
    wl_output_send_description(o->resource, o->description ? o->description : "Test panel");
    wl_output_send_scale(o->resource, 2);
    wl_output_send_done(o->resource);
}
static void layer_size(struct wl_client *c, struct wl_resource *r, uint32_t w, uint32_t h)
{
    (void)c;
    struct server_surface *v = wl_resource_get_user_data(r);
    v->width = (int32_t)w;
    v->height = (int32_t)h;
}
static void layer_uint(struct wl_client *c, struct wl_resource *r, uint32_t value)
{
    (void)c;
    (void)r;
    (void)value;
}
static void layer_int(struct wl_client *c, struct wl_resource *r, int32_t value)
{
    (void)c;
    (void)r;
    (void)value;
}
static void layer_margin(struct wl_client *c, struct wl_resource *r, int32_t t, int32_t right,
                         int32_t b, int32_t left)
{
    (void)c;
    (void)r;
    (void)t;
    (void)right;
    (void)b;
    (void)left;
}
static void layer_popup(struct wl_client *c, struct wl_resource *r, struct wl_resource *popup)
{
    (void)c;
    CHECK(popup_parent_layer);
    popup_parent_layer(wl_resource_get_user_data(r), popup);
}
static void acknowledge(struct wl_client *c, struct wl_resource *r, uint32_t serial)
{
    (void)c;
    struct server_surface *v = wl_resource_get_user_data(r);
    CHECK(serial == v->serial);
    v->ack = serial;
}
static void layer_keyboard(struct wl_client *c, struct wl_resource *r, uint32_t value)
{
    (void)c;
    struct server_surface *v = wl_resource_get_user_data(r);
    v->keyboard_interactivity = value;
    v->keyboard_interactivity_set = true;
}
static const struct zwlr_layer_surface_v1_interface layer_implementation = {
    .set_size = layer_size,
    .set_anchor = layer_uint,
    .set_exclusive_zone = layer_int,
    .set_margin = layer_margin,
    .set_keyboard_interactivity = layer_keyboard,
    .get_popup = layer_popup,
    .ack_configure = acknowledge,
    .destroy = destroy_resource,
    .set_layer = layer_uint,
    .set_exclusive_edge = layer_uint};
static void get_layer(struct wl_client *c, struct wl_resource *r, uint32_t id,
                      struct wl_resource *surface, struct wl_resource *output, uint32_t layer,
                      const char *name)
{
    CHECK(output && layer == 2 && !strcmp(name, expected_namespace));
    struct server_surface *v = wl_resource_get_user_data(surface);
    CHECK(!v->layer);
    v->output = wl_resource_get_user_data(output);
    v->layer =
        wl_resource_create(c, &zwlr_layer_surface_v1_interface, wl_resource_get_version(r), id);
    CHECK(v->layer);
    wl_resource_set_implementation(v->layer, &layer_implementation, v, nullptr);
}
static const struct zwlr_layer_shell_v1_interface shell_implementation = {get_layer,
                                                                          destroy_resource};
static void bind_layer(struct wl_client *c, void *data, uint32_t version, uint32_t id)
{
    (void)data;
    struct wl_resource *r = wl_resource_create(c, &zwlr_layer_shell_v1_interface, (int)version, id);
    CHECK(r);
    wl_resource_set_implementation(r, &shell_implementation, nullptr, nullptr);
}
static void source_rect(struct wl_client *c, struct wl_resource *r, wl_fixed_t x, wl_fixed_t y,
                        wl_fixed_t w, wl_fixed_t h)
{
    (void)c;
    struct server_surface *v = wl_resource_get_user_data(r);
    ++v->source_requests;
    if (x == -256 && y == -256 && w == -256 && h == -256)
        v->source_width = v->source_height = 0;
    else {
        CHECK(!x && !y && w > 0 && h > 0);
        v->source_width = w;
        v->source_height = h;
    }
}
static void destination(struct wl_client *c, struct wl_resource *r, int32_t w, int32_t h)
{
    (void)c;
    struct server_surface *v = wl_resource_get_user_data(r);
    ++v->destination_requests;
    v->viewport_width = w;
    v->viewport_height = h;
}
static const struct wp_viewport_interface viewport_implementation = {destroy_resource, source_rect,
                                                                     destination};
static void get_viewport(struct wl_client *c, struct wl_resource *r, uint32_t id,
                         struct wl_resource *surface)
{
    (void)r;
    struct server_surface *v = wl_resource_get_user_data(surface);
    CHECK(!v->viewport);
    v->viewport = wl_resource_create(c, &wp_viewport_interface, 1, id);
    CHECK(v->viewport);
    wl_resource_set_implementation(v->viewport, &viewport_implementation, v, nullptr);
}
static const struct wp_viewporter_interface viewporter_implementation = {destroy_resource,
                                                                         get_viewport};
static void bind_viewporter(struct wl_client *c, void *data, uint32_t version, uint32_t id)
{
    (void)data;
    struct wl_resource *r = wl_resource_create(c, &wp_viewporter_interface, (int)version, id);
    CHECK(r);
    wl_resource_set_implementation(r, &viewporter_implementation, nullptr, nullptr);
}
static const struct wp_fractional_scale_v1_interface fractional_implementation = {destroy_resource};
static void get_fractional(struct wl_client *c, struct wl_resource *r, uint32_t id,
                           struct wl_resource *surface)
{
    (void)r;
    struct server_surface *v = wl_resource_get_user_data(surface);
    CHECK(!v->fractional);
    v->fractional = wl_resource_create(c, &wp_fractional_scale_v1_interface, 1, id);
    CHECK(v->fractional);
    wl_resource_set_implementation(v->fractional, &fractional_implementation, v, nullptr);
}
static const struct wp_fractional_scale_manager_v1_interface fractional_manager_implementation = {
    destroy_resource, get_fractional};
static void bind_fractional(struct wl_client *c, void *data, uint32_t version, uint32_t id)
{
    (void)data;
    struct wl_resource *r =
        wl_resource_create(c, &wp_fractional_scale_manager_v1_interface, (int)version, id);
    CHECK(r);
    wl_resource_set_implementation(r, &fractional_manager_implementation, nullptr, nullptr);
}

#include "color_server.h"
#endif
