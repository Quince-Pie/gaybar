#define _GNU_SOURCE
#include "presentation-time-client.h"
#include "wlr-layer-shell-unstable-v1-client.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>

#define REQUIRE(condition)                                                                         \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);                        \
            exit(EXIT_FAILURE);                                                                    \
        }                                                                                          \
    } while (0)

static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct zwlr_layer_shell_v1 *shell;
static struct wp_presentation *presentation;
static struct wl_surface *surface;
static struct wl_buffer *buffers[2];
static uint32_t w, h, clk = UINT32_MAX;
static uint64_t shown;
static void registry(void *d, struct wl_registry *r, uint32_t n, const char *i, uint32_t v)
{
    if (!strcmp(i, "wl_compositor"))
        compositor = wl_registry_bind(r, n, &wl_compositor_interface, 4);
    if (!strcmp(i, "wl_shm"))
        shm = wl_registry_bind(r, n, &wl_shm_interface, 1);
    if (!strcmp(i, "zwlr_layer_shell_v1"))
        shell = wl_registry_bind(r, n, &zwlr_layer_shell_v1_interface, 1);
    if (!strcmp(i, "wp_presentation"))
        presentation = wl_registry_bind(r, n, &wp_presentation_interface, 1);
}
static void ignored(void *u, struct wl_registry *r, uint32_t n)
{
}
static const struct wl_registry_listener registry_listener = {registry, ignored};
static void clockid(void *d, struct wp_presentation *p, uint32_t id)
{
    clk = id;
}
static const struct wp_presentation_listener pl = {clockid};
static void configure(void *d, struct zwlr_layer_surface_v1 *s, uint32_t serial, uint32_t width,
                      uint32_t height)
{
    zwlr_layer_surface_v1_ack_configure(s, serial);
    w = width;
    h = height;
}
static void closed(void *d, struct zwlr_layer_surface_v1 *s)
{
    exit(8);
}
static const struct zwlr_layer_surface_v1_listener ll = {.configure = configure, .closed = closed};
static void out(void *d, struct wp_presentation_feedback *f, struct wl_output *o)
{
}
static void pres(void *d, struct wp_presentation_feedback *f, uint32_t hi, uint32_t lo, uint32_t ns,
                 uint32_t refresh, uint32_t sh, uint32_t sl, uint32_t flags)
{
    shown = ((((uint64_t)hi << 32) | lo) * 1000000000u) + ns;
    wp_presentation_feedback_destroy(f);
}
static void discard(void *d, struct wp_presentation_feedback *f)
{
    shown = UINT64_MAX;
    wp_presentation_feedback_destroy(f);
}
static const struct wp_presentation_feedback_listener feedback = {out, pres, discard};
static uint64_t ns(void)
{
    struct timespec t;
    REQUIRE(clock_gettime(CLOCK_MONOTONIC, &t) == 0);
    return (uint64_t)t.tv_sec * 1000000000u + t.tv_nsec;
}
int main(void)
{
    struct wl_display *d = wl_display_connect(NULL);
    REQUIRE(d);
    struct wl_registry *r = wl_display_get_registry(d);
    wl_registry_add_listener(r, &registry_listener, NULL);
    REQUIRE(wl_display_roundtrip(d) >= 0 && presentation && compositor && shell && shm);
    wp_presentation_add_listener(presentation, &pl, NULL);
    surface = wl_compositor_create_surface(compositor);
    struct zwlr_layer_surface_v1 *l = zwlr_layer_shell_v1_get_layer_surface(
        shell, surface, NULL, ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND, "benchmark-pulsed-backdrop");
    zwlr_layer_surface_v1_add_listener(l, &ll, NULL);
    zwlr_layer_surface_v1_set_size(l, 0, 96);
    zwlr_layer_surface_v1_set_anchor(l, ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
                                            ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT |
                                            ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP);
    wl_surface_commit(surface);
    while (!w)
        REQUIRE(wl_display_dispatch(d) >= 0);
    REQUIRE(h == 96 && clk == CLOCK_MONOTONIC);
    int fd = memfd_create("benchmark-wall", MFD_CLOEXEC);
    size_t bytes = (size_t)w * h * 4;
    REQUIRE(fd >= 0 && !ftruncate(fd, 2 * bytes));
    uint32_t *data = mmap(NULL, 2 * bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    REQUIRE(data != MAP_FAILED);
    for (unsigned k = 0; k < 2; k++)
        for (unsigned y = 0; y < h; y++)
            for (unsigned x = 0; x < w; x++)
                data[(size_t)k * w * h + (size_t)y * w + x] =
                    ((x / 8 + k) % 2) ? 0xff202020u : 0xffd0d0d0u;
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, 2 * bytes);
    for (unsigned k = 0; k < 2; k++)
        buffers[k] =
            wl_shm_pool_create_buffer(pool, k * bytes, w, h, 4 * w, WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool);
    munmap(data, 2 * bytes);
    close(fd);
    for (unsigned seq = 0;; seq++) {
        char ch;
        if (seq && read(STDIN_FILENO, &ch, 1) != 1)
            break;
        struct wp_presentation_feedback *f = wp_presentation_feedback(presentation, surface);
        wp_presentation_feedback_add_listener(f, &feedback, NULL);
        shown = 0;
        uint64_t submit = ns();
        wl_surface_attach(surface, buffers[seq % 2], 0, 0);
        wl_surface_damage_buffer(surface, 0, 0, w, h);
        wl_surface_commit(surface);
        while (!shown)
            REQUIRE(wl_display_dispatch(d) >= 0);
        printf("%llu %llu\n", (unsigned long long)submit, (unsigned long long)shown);
        fflush(stdout);
    }
}
