#ifndef GAYBAR_TEST_INPUT_SERVER_H
#define GAYBAR_TEST_INPUT_SERVER_H
#include "cursor-shape-v1-server.h"
#include "surface_server.h"
struct input_seat {
    struct wl_resource *seat, *pointer, *cursor, *keyboard;
    const char *name;
    unsigned generations;
    void (*configure_keyboard)(struct input_seat *);
    struct ime_fixture *ime;
    bool no_pointer;
};
static void input_pointer_destroyed(struct wl_resource *resource)
{
    struct input_seat *seat = wl_resource_get_user_data(resource);
    CHECK(seat->pointer == resource);
    seat->pointer = nullptr;
}
static const struct wl_pointer_interface input_pointer_impl = {.release = destroy_resource};
static void input_get_pointer(struct wl_client *client, struct wl_resource *resource, uint32_t id)
{
    struct input_seat *seat = wl_resource_get_user_data(resource);
    CHECK(!seat->pointer);
    seat->pointer = wl_resource_create(client, &wl_pointer_interface, 11, id);
    CHECK(seat->pointer);
    wl_resource_set_implementation(seat->pointer, &input_pointer_impl, seat,
                                   input_pointer_destroyed);
    ++seat->generations;
}
static void input_seat_destroyed(struct wl_resource *resource)
{
    struct input_seat *seat = wl_resource_get_user_data(resource);
    /* A disconnected client can lose its wl_seat before its independent child resources. */
    CHECK(seat->seat == resource);
    seat->seat = nullptr;
}
static const struct wl_keyboard_interface input_keyboard_impl = {.release = destroy_resource};
static void input_keyboard_destroyed(struct wl_resource *resource)
{
    struct input_seat *seat = wl_resource_get_user_data(resource);
    CHECK(seat->keyboard == resource);
    seat->keyboard = nullptr;
}
static void input_get_keyboard(struct wl_client *client, struct wl_resource *resource, uint32_t id)
{
    struct input_seat *seat = wl_resource_get_user_data(resource);
    CHECK(!seat->keyboard && seat->configure_keyboard);
    seat->keyboard = wl_resource_create(client, &wl_keyboard_interface, 11, id);
    CHECK(seat->keyboard);
    wl_resource_set_implementation(seat->keyboard, &input_keyboard_impl, seat,
                                   input_keyboard_destroyed);
    seat->configure_keyboard(seat);
}
static const struct wl_seat_interface input_seat_impl = {.get_pointer = input_get_pointer,
                                                         .get_keyboard = input_get_keyboard,
                                                         .release = destroy_resource};
static void input_bind_seat(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    struct input_seat *seat = data;
    CHECK(version == 11 && !seat->seat);
    seat->seat = wl_resource_create(client, &wl_seat_interface, 11, id);
    CHECK(seat->seat);
    wl_resource_set_implementation(seat->seat, &input_seat_impl, seat, input_seat_destroyed);
    wl_seat_send_capabilities(seat->seat,
                              (seat->no_pointer ? 0u : WL_SEAT_CAPABILITY_POINTER) |
                                  (seat->configure_keyboard ? WL_SEAT_CAPABILITY_KEYBOARD : 0));
    wl_seat_send_name(seat->seat, seat->name);
}
static void input_cursor_destroyed(struct wl_resource *resource)
{
    ((struct input_seat *)wl_resource_get_user_data(resource))->cursor = nullptr;
}
static void input_set_shape(struct wl_client *client, struct wl_resource *resource, uint32_t serial,
                            uint32_t shape)
{
    (void)client;
    (void)resource;
    (void)serial;
    CHECK(shape >= 1 && shape <= 36);
}
static const struct wp_cursor_shape_device_v1_interface input_cursor_impl = {
    .destroy = destroy_resource, .set_shape = input_set_shape};
static void input_get_cursor(struct wl_client *client, struct wl_resource *resource, uint32_t id,
                             struct wl_resource *pointer)
{
    (void)resource;
    struct input_seat *seat = wl_resource_get_user_data(pointer);
    CHECK(!seat->cursor);
    seat->cursor = wl_resource_create(client, &wp_cursor_shape_device_v1_interface, 2, id);
    CHECK(seat->cursor);
    wl_resource_set_implementation(seat->cursor, &input_cursor_impl, seat, input_cursor_destroyed);
}
static const struct wp_cursor_shape_manager_v1_interface input_cursor_manager_impl = {
    .destroy = destroy_resource, .get_pointer = input_get_cursor};
static void input_bind_cursor(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    (void)data;
    CHECK(version == 2);
    struct wl_resource *r =
        wl_resource_create(client, &wp_cursor_shape_manager_v1_interface, 2, id);
    CHECK(r);
    wl_resource_set_implementation(r, &input_cursor_manager_impl, nullptr, nullptr);
}
#endif
