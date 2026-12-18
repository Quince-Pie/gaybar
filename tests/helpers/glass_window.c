/* An ordinary xdg_toplevel for the isolated live glass test. It neither
 * binds a capture protocol nor knows anything about the glass extension.
 * The parent specifies patches in physical buffer coordinates so we can
 * test damage just outside an otherwise completely stationary popup. */
#include "viewporter-client.h"
#include "xdg-shell-client.h"
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>

struct window {
    struct wl_shm *shm;
    struct wl_compositor *compositor;
    struct xdg_wm_base *base;
    struct wp_viewporter *viewporter;
    int32_t width, height;
    bool configured, waiting;
};

static void global(void *data, struct wl_registry *registry, uint32_t id, const char *name,
                   uint32_t v)
{
    struct window *w = data;
    if (!strcmp(name, "wl_shm"))
        w->shm = wl_registry_bind(registry, id, &wl_shm_interface, 1);
    if (!strcmp(name, "wl_compositor") && v >= 4)
        w->compositor = wl_registry_bind(registry, id, &wl_compositor_interface, 4);
    if (!strcmp(name, "xdg_wm_base"))
        w->base = wl_registry_bind(registry, id, &xdg_wm_base_interface, 1);
    if (!strcmp(name, "wp_viewporter"))
        w->viewporter = wl_registry_bind(registry, id, &wp_viewporter_interface, 1);
}

static void removed(void *data, struct wl_registry *registry, uint32_t id)
{
    (void)data;
    (void)registry;
    (void)id;
}

static void ping(void *data, struct xdg_wm_base *base, uint32_t serial)
{
    (void)data;
    xdg_wm_base_pong(base, serial);
}

static void configure(void *data, struct xdg_surface *surface, uint32_t serial)
{
    xdg_surface_ack_configure(surface, serial);
    ((struct window *)data)->configured = true;
}

static void resize(void *data, struct xdg_toplevel *top, int32_t width, int32_t height,
                   struct wl_array *states)
{
    (void)top;
    (void)states;
    struct window *w = data;
    if (width > 0 && height > 0) {
        w->width = width;
        w->height = height;
    }
}

static void closed(void *data, struct xdg_toplevel *top)
{
    (void)data;
    (void)top;
    exit(0);
}

static void released(void *data, struct wl_buffer *buffer)
{
    (void)buffer;
    *(bool *)data = false;
}

static void done(void *data, struct wl_callback *callback, uint32_t time)
{
    (void)time;
    wl_callback_destroy(callback);
    ((struct window *)data)->waiting = false;
}

static uint64_t now(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t))
        exit(1);
    return (uint64_t)t.tv_sec * 1000000000 + (uint64_t)t.tv_nsec;
}

int main(int argc, char **argv)
{
    if (argc != 4 || argv[1][0] != '/')
        return 2;
    int width = atoi(argv[2]), height = atoi(argv[3]);
    if (width < 1 || width > 16384 || height < 1 || height > 16384 ||
        width * height > INT32_MAX / 8)
        return 2;
    struct wl_display *display = wl_display_connect(argv[1]);
    if (!display)
        return 1;
    struct window w = {.width = width, .height = height};
    struct wl_registry *registry = wl_display_get_registry(display);
    static const struct wl_registry_listener reg = {global, removed};
    static const struct xdg_wm_base_listener wm = {ping};
    static const struct xdg_surface_listener xdg = {configure};
    static const struct xdg_toplevel_listener listener = {.configure = resize, .close = closed};
    static const struct wl_buffer_listener release = {released};
    static const struct wl_callback_listener frame = {done};
    wl_registry_add_listener(registry, &reg, &w);
    if (wl_display_roundtrip(display) < 0 || !w.shm || !w.compositor || !w.base || !w.viewporter)
        return 1;
    xdg_wm_base_add_listener(w.base, &wm, &w);
    struct wl_surface *surface = wl_compositor_create_surface(w.compositor);
    struct wp_viewport *viewport = wp_viewporter_get_viewport(w.viewporter, surface);
    struct xdg_surface *s = xdg_wm_base_get_xdg_surface(w.base, surface);
    struct xdg_toplevel *top = xdg_surface_get_toplevel(s);
    xdg_surface_add_listener(s, &xdg, &w);
    xdg_toplevel_add_listener(top, &listener, &w);
    xdg_toplevel_set_app_id(top, "gaybar-glass-test-window");
    xdg_toplevel_set_title(top, "Moving pattern");
    xdg_toplevel_set_maximized(top);
    wl_surface_commit(surface);
    while (!w.configured)
        if (wl_display_dispatch(display) < 0)
            return 1;

    int bytes = width * height * 4;
    size_t length = (size_t)bytes * 2;
    int fd = memfd_create("test-window", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, (off_t)length))
        return 1;
    uint32_t *storage = mmap(nullptr, length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (storage == MAP_FAILED)
        return 1;
    struct wl_shm_pool *pool = wl_shm_create_pool(w.shm, fd, (int)length);
    close(fd);
    struct wl_buffer *buffers[2];
    bool busy[2] = {};
    for (int i = 0; i < 2; ++i) {
        buffers[i] = wl_shm_pool_create_buffer(pool, i * bytes, width, height, width * 4,
                                               WL_SHM_FORMAT_XRGB8888);
        wl_buffer_add_listener(buffers[i], &release, busy + i);
    }
    wl_shm_pool_destroy(pool);
    struct pollfd fds[] = {{STDIN_FILENO, POLLIN, 0}, {wl_display_get_fd(display), POLLIN, 0}};
    setvbuf(stdin, nullptr, _IONBF, 0);
    setvbuf(stdout, nullptr, _IOLBF, 0);
    int index = 0;
    uint32_t *last = nullptr;
    while (wl_display_dispatch_pending(display) >= 0 && wl_display_flush(display) >= 0 &&
           poll(fds, 2, -1) > 0) {
        if (fds[1].revents && wl_display_dispatch(display) < 0)
            return 1;
        if (!fds[0].revents)
            continue;
        int x, y, dx, dy, phase, count;
        if (scanf("%d %d %d %d %d %d", &x, &y, &dx, &dy, &phase, &count) != 6)
            break;
        if (x < 0 || y < 0 || dx < 1 || dy < 1 || x > width - dx || y > height - dy || phase < 0 ||
            count < 1 || phase > INT32_MAX - count)
            return 2;
        for (int k = 0; k < count; ++k) {
            while (busy[index])
                if (wl_display_dispatch(display) < 0)
                    return 1;
            uint32_t *pixels = storage + index * width * height;
            if (last && (dx != width || dy != height))
                memcpy(pixels, last, (size_t)bytes);
            for (int row = y; row < y + dy; ++row)
                for (int col = x; col < x + dx; ++col) {
                    unsigned u = (unsigned)col + 53u * (unsigned)(phase + k);
                    unsigned v = (unsigned)row + 17u * (unsigned)(phase + k);
                    unsigned r = (3 * u + v) % 256, g = (11 * v + u / 2) % 256;
                    unsigned b = ((u / 12) % 2) * 255;
                    pixels[row * width + col] = 0xff000000u | (r << 16) | (g << 8) | b;
                }
            wp_viewport_set_destination(viewport, w.width, w.height);
            wl_surface_attach(surface, buffers[index], 0, 0);
            wl_surface_damage_buffer(surface, x, y, dx, dy);
            wl_callback_add_listener(wl_surface_frame(surface), &frame, &w);
            w.waiting = busy[index] = true;
            wl_surface_commit(surface);
            last = pixels;
            index ^= 1;
            while (w.waiting)
                if (wl_display_dispatch(display) < 0)
                    return 1;
            printf("%d %d %llu\n", w.width, w.height, (unsigned long long)now());
        }
    }
    xdg_toplevel_destroy(top);
    xdg_surface_destroy(s);
    wp_viewport_destroy(viewport);
    wl_surface_destroy(surface);
    for (int i = 0; i < 2; ++i)
        wl_buffer_destroy(buffers[i]);
    wl_display_disconnect(display);
    munmap(storage, length);
    return 0;
}
