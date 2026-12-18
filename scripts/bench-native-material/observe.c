#define _GNU_SOURCE
#include "presentation-time-client.h"
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>

/* The proxy retains the original callback table as its dispatcher
 * implementation and the original application context as its user data. */
static int event_fd = -1;
static bool hide_blur, monitor_feedback;
static pthread_once_t event_once = PTHREAD_ONCE_INIT;
static int (*add_listener)(struct wl_proxy *, void (**)(void), void *);
static void (*destroy_proxy)(struct wl_proxy *);
static void (*disconnect_display)(struct wl_display *);
struct hidden_global {
    struct wl_proxy *registry;
    struct wl_display *display;
    uint32_t name;
    struct hidden_global *next;
};
static pthread_mutex_t hidden_lock = PTHREAD_MUTEX_INITIALIZER;
static struct hidden_global *hidden_globals;

static void record(uint64_t kind, struct wl_proxy *proxy, uint64_t timestamp)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now))
        abort();
    uint64_t entry[] = {kind, wl_proxy_get_id(proxy),
                        (uint64_t)now.tv_sec * 1000000000u + now.tv_nsec, timestamp};
    ssize_t result;
    do {
        result = write(event_fd, entry, sizeof entry);
    } while (result < 0 && errno == EINTR);
    if (result != sizeof entry)
        abort();
}

static int dispatch_feedback(const void *implementation, void *target, uint32_t opcode,
                             const struct wl_message *message, union wl_argument *args)
{
    (void)message;
    const struct wp_presentation_feedback_listener *original = implementation;
    struct wp_presentation_feedback *feedback = target;
    void *owner = wl_proxy_get_user_data(target);
    switch (opcode) {
    case 0: /* sync_output */
        if (original->sync_output)
            original->sync_output(owner, feedback, (struct wl_output *)args[0].o);
        break;
    case 1: /* presented */
        record(2, target, (((uint64_t)args[0].u << 32) | args[1].u) * 1000000000u + args[2].u);
        if (original->presented)
            original->presented(owner, feedback, args[0].u, args[1].u, args[2].u, args[3].u,
                                args[4].u, args[5].u, args[6].u);
        break;
    case 2: /* discarded */
        record(3, target, 0);
        if (original->discarded)
            original->discarded(owner, feedback);
        break;
    default:
        abort();
    }
    return 0;
}

static void remember(struct wl_proxy *registry, uint32_t name)
{
    struct hidden_global *entry = malloc(sizeof *entry);
    if (!entry)
        abort();
    entry->registry = registry;
    entry->display = wl_proxy_get_display(registry);
    entry->name = name;
    pthread_mutex_lock(&hidden_lock);
    entry->next = hidden_globals;
    hidden_globals = entry;
    pthread_mutex_unlock(&hidden_lock);
}

static bool forget(struct wl_proxy *registry, struct wl_display *display, uint32_t name)
{
    bool found = false;
    pthread_mutex_lock(&hidden_lock);
    struct hidden_global **link = &hidden_globals;
    while (*link) {
        struct hidden_global *entry = *link;
        if ((display && entry->display == display) ||
            (registry == entry->registry && (!name || name == entry->name))) {
            *link = entry->next;
            free(entry);
            found = true;
            if (name)
                break;
        } else {
            link = &entry->next;
        }
    }
    pthread_mutex_unlock(&hidden_lock);
    return found;
}

static int dispatch_registry(const void *implementation, void *target, uint32_t opcode,
                             const struct wl_message *message, union wl_argument *args)
{
    (void)message;
    const struct wl_registry_listener *original = implementation;
    void *owner = wl_proxy_get_user_data(target);
    switch (opcode) {
    case 0: /* global */
        if (!strcmp(args[1].s, "ext_background_effect_manager_v1")) {
            remember(target, args[0].u);
        } else if (original->global) {
            original->global(owner, target, args[0].u, args[1].s, args[2].u);
        }
        break;
    case 1: /* global_remove */
        if (!forget(target, NULL, args[0].u) && original->global_remove)
            original->global_remove(owner, target, args[0].u);
        break;
    default:
        abort();
    }
    return 0;
}

static void open_events(void)
{
    event_fd = open(getenv("GB_BENCH_EVENTS"), O_WRONLY | O_APPEND | O_CLOEXEC);
    if (event_fd < 0)
        abort();
}

__attribute__((constructor)) static void initialize(void)
{
    add_listener = dlsym(RTLD_NEXT, "wl_proxy_add_listener");
    destroy_proxy = dlsym(RTLD_NEXT, "wl_proxy_destroy");
    disconnect_display = dlsym(RTLD_NEXT, "wl_display_disconnect");
    monitor_feedback = getenv("GB_BENCH_EVENTS") != NULL;
    if ((monitor_feedback || getenv("GB_BENCH_NO_BLUR")) &&
        (!add_listener || !destroy_proxy || !disconnect_display))
        abort();
    hide_blur = getenv("GB_BENCH_NO_BLUR") != NULL;
}

int wl_proxy_add_listener(struct wl_proxy *proxy, void (**listener)(void), void *owner)
{
    if (monitor_feedback && !strcmp(wl_proxy_get_class(proxy), "wp_presentation_feedback")) {
        pthread_once(&event_once, open_events);
        int result = wl_proxy_add_dispatcher(proxy, dispatch_feedback, listener, owner);
        if (!result)
            record(1, proxy, 0);
        return result;
    }
    if (hide_blur && !strcmp(wl_proxy_get_class(proxy), "wl_registry"))
        return wl_proxy_add_dispatcher(proxy, dispatch_registry, listener, owner);
    return add_listener(proxy, listener, owner);
}
void wl_proxy_destroy(struct wl_proxy *proxy)
{
    if (hide_blur && !strcmp(wl_proxy_get_class(proxy), "wl_registry"))
        (void)forget(proxy, NULL, 0);
    destroy_proxy(proxy);
}

void wl_display_disconnect(struct wl_display *display)
{
    if (hide_blur)
        (void)forget(NULL, display, 0);
    disconnect_display(display);
}
