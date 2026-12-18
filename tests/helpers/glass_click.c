#include "pointer-client.h"
#include <errno.h>
#include <linux/input-event-codes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wayland-client.h>

struct input {
    struct wl_seat *seat;
    struct zwlr_virtual_pointer_manager_v1 *manager;
};

static void global(void *context, struct wl_registry *registry, uint32_t id, const char *interface,
                   uint32_t version)
{
    (void)version;
    struct input *input = context;
    if (!input->seat && !strcmp(interface, wl_seat_interface.name))
        input->seat = wl_registry_bind(registry, id, &wl_seat_interface, 1);
    if (!input->manager && !strcmp(interface, zwlr_virtual_pointer_manager_v1_interface.name))
        input->manager =
            wl_registry_bind(registry, id, &zwlr_virtual_pointer_manager_v1_interface, 1);
}

static void removed(void *context, struct wl_registry *registry, uint32_t id)
{
    (void)context;
    (void)registry;
    (void)id;
}

static uint32_t millis(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t))
        exit(1);
    return (uint32_t)((uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000);
}

/* The session test passes its own nested compositor socket and capture extent. */
int main(int argc, char **argv)
{
    bool track = argc == 7 && !strcmp(argv[6], "--track");
    if ((!track && argc != 6) || argv[1][0] != '/')
        return 2;
    uint32_t coords[4];
    for (unsigned i = 0; i < 4; ++i) {
        char *end;
        errno = 0;
        unsigned long n = strtoul(argv[i + 2], &end, 10);
        if (errno || end == argv[i + 2] || *end || n > UINT32_MAX)
            return 2;
        coords[i] = (uint32_t)n;
    }
    if (coords[0] >= coords[2] || coords[1] >= coords[3])
        return 2;
    struct wl_display *display = wl_display_connect(argv[1]);
    if (!display)
        return 1;
    struct wl_registry *registry = wl_display_get_registry(display);
    struct input input = {};
    static const struct wl_registry_listener listener = {global, removed};
    if (wl_registry_add_listener(registry, &listener, &input) ||
        wl_display_roundtrip(display) < 0 || !input.manager || !input.seat)
        return 1;
    struct zwlr_virtual_pointer_v1 *p =
        zwlr_virtual_pointer_manager_v1_create_virtual_pointer(input.manager, input.seat);
    zwlr_virtual_pointer_v1_motion_absolute(p, millis(), coords[0], coords[1], coords[2],
                                            coords[3]);
    zwlr_virtual_pointer_v1_frame(p);
    if (wl_display_roundtrip(display) < 0)
        return 1;
    if (track) {
        /* Keep the same seat and focus while the test observes each frame. */
        unsigned x, y, down;
        bool held = false;
        while (scanf("%u %u %u", &x, &y, &down) == 3) {
            if (x >= coords[2] || y >= coords[3] || down > 1)
                return 2;
            zwlr_virtual_pointer_v1_motion_absolute(p, millis(), x, y, coords[2], coords[3]);
            if (held != (bool)down) {
                zwlr_virtual_pointer_v1_button(p, millis(), BTN_LEFT, down);
                held = (bool)down;
            }
            zwlr_virtual_pointer_v1_frame(p);
            if (wl_display_roundtrip(display) < 0)
                return 1;
        }
        if (held) {
            zwlr_virtual_pointer_v1_button(p, millis(), BTN_LEFT, WL_POINTER_BUTTON_STATE_RELEASED);
            zwlr_virtual_pointer_v1_frame(p);
        }
    } else {
        zwlr_virtual_pointer_v1_button(p, millis(), BTN_LEFT, WL_POINTER_BUTTON_STATE_PRESSED);
        zwlr_virtual_pointer_v1_frame(p);
        zwlr_virtual_pointer_v1_button(p, millis(), BTN_LEFT, WL_POINTER_BUTTON_STATE_RELEASED);
        zwlr_virtual_pointer_v1_frame(p);
    }
    int result = wl_display_roundtrip(display);
    zwlr_virtual_pointer_v1_destroy(p);
    zwlr_virtual_pointer_manager_v1_destroy(input.manager);
    wl_seat_destroy(input.seat);
    wl_registry_destroy(registry);
    wl_display_disconnect(display);
    return result < 0;
}
