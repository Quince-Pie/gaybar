/* Consolidated Wayland transport, shell, surface, pointer, composition,
 * keyboard, output, reload-equivalence, configure-wait, and Wave 2-6 suite.
 * Zero direct src .c recompilations: fault and mock hooks use `--wrap`. */
#include "app/dashboard.h"
#include "app/encoder.h"
#include "app/glass_backdrop.h"
#include "app/glass_feedback.h"
#include "app/input.h"
#include "app/output.h"
#include "broker/pacing.h"
#include "config/prepared.h"
#include "config/schema.h"
#include "cursor-shape-v1-client.h"
#include "cursor-shape-v1-server.h"
#include "ext-background-effect-v1-server.h"
#include "fractional-scale-v1-server.h"
#include "gaybar-live-glass-v2-server.h"
#include "gpu/protocol.h"
#include "helpers/keyboard_layout.h"
#include "image/pixels.h"
#include "keyboard/composition.h"
#include "keyboard/map.h"
#include "keyboard/seat.h"
#include "linux-dmabuf-v1-server.h"
#include "linux-drm-syncobj-v1-server.h"
#include "material/material_math.h"
#include "model/model.h"
#include "module/model_writer.h"
#include "presentation-time-server.h"
#include "protocol/action.h"
#include "protocol/key.h"
#include "reactor/dispatch.h"
#include "render/protocol.h"
#include "render/text.h"
#include "scene/box_tree.h"
#include "scene/geometry.h"
#include "scene/hit.h"
#include "scene/image.h"
#include "scene/paint.h"
#include "scene/presentation.h"
#include "scene/styles.h"
#include "scene/view.h"
#include "support.h"
#include "system/address_space.h"
#include "tablet-unstable-v2-server.h"
#include "text-input-unstable-v3-server.h"
#include "viewporter-server.h"
#include "wayland/connection.h"
#include "wayland/dmabuf.h"
#include "wayland/pointer.h"
#include "wayland/shell.h"
#include "wlr-layer-shell-unstable-v1-server.h"
#include "xdg-output-unstable-v1-server.h"
#include "xdg-shell-server.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/pidfd.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wayland-client-protocol.h>
#include <wayland-client.h>
#include <wayland-server-core.h>
#include <wayland-server.h>

/* ---- Linker `--wrap` fault-injection & mock dispatch hooks ---------------- */
static bool wl_reject_allocation, wl_reject_source, wl_reject_watch, wl_reject_cancel;
static bool cwait_deny_storage;
static bool ptr_fault_tracking;
static size_t ptr_live_allocations, ptr_fault_after, ptr_faults;
static bool ptr_fail_pointer_proxy, ptr_fail_cursor_proxy;
static bool w2_mock_actions_enabled;

void *__real_malloc(size_t bytes);
void *__wrap_malloc(size_t bytes);
void *__real_calloc(size_t count, size_t size);
void *__wrap_calloc(size_t count, size_t size);
void *__real_realloc(void *prior, size_t bytes);
void *__wrap_realloc(void *prior, size_t bytes);
char *__real_strdup(const char *text);
char *__wrap_strdup(const char *text);
void __real_free(void *allocation);
void __wrap_free(void *allocation);
void __real_free_sized(void *allocation, size_t bytes);
void __wrap_free_sized(void *allocation, size_t bytes);

static bool ptr_reject_alloc(void)
{
    if (!ptr_fault_after || --ptr_fault_after)
        return false;
    ++ptr_faults;
    errno = ENOMEM;
    return true;
}

void *__wrap_malloc(size_t bytes)
{
    if (cwait_deny_storage) {
        errno = ENOMEM;
        return nullptr;
    }
    if (ptr_fault_tracking) {
        if (ptr_reject_alloc())
            return nullptr;
        void *r = __real_malloc(bytes);
        if (r)
            ++ptr_live_allocations;
        return r;
    }
    return __real_malloc(bytes);
}

void *__wrap_calloc(size_t count, size_t size)
{
    if (cwait_deny_storage) {
        errno = ENOMEM;
        return nullptr;
    }
    if (wl_reject_allocation) {
        wl_reject_allocation = false;
        errno = ENOMEM;
        return nullptr;
    }
    if (ptr_fault_tracking) {
        if (ptr_reject_alloc())
            return nullptr;
        void *r = __real_calloc(count, size);
        if (r)
            ++ptr_live_allocations;
        return r;
    }
    return __real_calloc(count, size);
}

void *__wrap_realloc(void *prior, size_t bytes)
{
    if (cwait_deny_storage) {
        errno = ENOMEM;
        return nullptr;
    }
    if (ptr_fault_tracking) {
        CHECK(bytes);
        if (ptr_reject_alloc())
            return nullptr;
        bool fresh = !prior;
        void *r = __real_realloc(prior, bytes);
        if (r && fresh)
            ++ptr_live_allocations;
        return r;
    }
    return __real_realloc(prior, bytes);
}

char *__wrap_strdup(const char *text)
{
    if (ptr_fault_tracking) {
        size_t bytes = strlen(text) + 1;
        char *r = __wrap_malloc(bytes);
        if (r)
            memcpy(r, text, bytes);
        return r;
    }
    return __real_strdup(text);
}

void __wrap_free(void *allocation)
{
    if (ptr_fault_tracking && allocation) {
        CHECK(ptr_live_allocations > 0);
        --ptr_live_allocations;
    }
    __real_free(allocation);
}

void __wrap_free_sized(void *allocation, size_t bytes)
{
    if (ptr_fault_tracking && allocation) {
        CHECK(ptr_live_allocations > 0);
        --ptr_live_allocations;
    }
    __real_free_sized(allocation, bytes);
}

int __real_gb_reactor_source_duplicate(struct gb_reactor *r, uint64_t owner, int fd,
                                       gb_source *source);
int __wrap_gb_reactor_source_duplicate(struct gb_reactor *r, uint64_t owner, int fd,
                                       gb_source *source);
int __wrap_gb_reactor_source_duplicate(struct gb_reactor *r, uint64_t owner, int fd,
                                       gb_source *source)
{
    if (wl_reject_source) {
        wl_reject_source = false;
        return -ENOMEM;
    }
    return __real_gb_reactor_source_duplicate(r, owner, fd, source);
}

int __real_gb_reactor_watch(struct gb_reactor *r, uint64_t owner, gb_source source, uint32_t events,
                            bool multi, void *context, gb_ticket *ticket);
int __wrap_gb_reactor_watch(struct gb_reactor *r, uint64_t owner, gb_source source, uint32_t events,
                            bool multi, void *context, gb_ticket *ticket);
int __wrap_gb_reactor_watch(struct gb_reactor *r, uint64_t owner, gb_source source, uint32_t events,
                            bool multi, void *context, gb_ticket *ticket)
{
    if (wl_reject_watch) {
        wl_reject_watch = false;
        return -ENOMEM;
    }
    return __real_gb_reactor_watch(r, owner, source, events, multi, context, ticket);
}

int __real_gb_reactor_cancel(struct gb_reactor *r, uint64_t owner, gb_ticket target, void *context,
                             gb_ticket *ticket);
int __wrap_gb_reactor_cancel(struct gb_reactor *r, uint64_t owner, gb_ticket target, void *context,
                             gb_ticket *ticket);
int __wrap_gb_reactor_cancel(struct gb_reactor *r, uint64_t owner, gb_ticket target, void *context,
                             gb_ticket *ticket)
{
    if (wl_reject_cancel) {
        wl_reject_cancel = false;
        return -ENOMEM;
    }
    return __real_gb_reactor_cancel(r, owner, target, context, ticket);
}

struct wl_proxy *__wrap_wl_proxy_marshal_flags(struct wl_proxy *proxy, uint32_t opcode,
                                               const struct wl_interface *interface,
                                               uint32_t version, uint32_t flags, ...);
struct wl_proxy *__wrap_wl_proxy_marshal_flags(struct wl_proxy *proxy, uint32_t opcode,
                                               const struct wl_interface *interface,
                                               uint32_t version, uint32_t flags, ...)
{
    if (interface == &wl_pointer_interface && ptr_fail_pointer_proxy) {
        ptr_fail_pointer_proxy = false;
        errno = ENOMEM;
        return nullptr;
    }
    if (interface == &wp_cursor_shape_device_v1_interface && ptr_fail_cursor_proxy) {
        ptr_fail_cursor_proxy = false;
        errno = ENOMEM;
        return nullptr;
    }
    const struct wl_interface *owner = wl_proxy_get_interface(proxy);
    CHECK(owner && opcode < (uint32_t)owner->method_count);
    const char *sig = owner->methods[opcode].signature;
    union wl_argument args[20] = {};
    unsigned idx = 0;
    va_list ap;
    va_start(ap, flags);
    for (const char *p = sig; *p; ++p) {
        if ((*p >= '0' && *p <= '9') || *p == '?')
            continue;
        CHECK(idx < 20);
        switch (*p) {
        case 'i':
            args[idx++].i = va_arg(ap, int32_t);
            break;
        case 'u':
            args[idx++].u = va_arg(ap, uint32_t);
            break;
        case 'f':
            args[idx++].f = va_arg(ap, wl_fixed_t);
            break;
        case 's':
            args[idx++].s = va_arg(ap, const char *);
            break;
        case 'o':
        case 'n':
            args[idx++].o = va_arg(ap, struct wl_object *);
            break;
        case 'a':
            args[idx++].a = va_arg(ap, struct wl_array *);
            break;
        case 'h':
            args[idx++].h = va_arg(ap, int32_t);
            break;
        default:
            abort();
        }
    }
    va_end(ap);
    return wl_proxy_marshal_array_flags(proxy, opcode, interface, version, flags, args);
}

static void wave2_schema_checks(void)
{
    const struct gb_bytes valid = GB_BYTES_LITERAL(
        "schema 1\n"
        "runtime share_worker_group=#true { restart max_attempts=5 initial_backoff=\"500ms\" "
        "max_backoff=\"4s\" window=\"30s\" restart_uninitialized=#true }\n"
        "provider tray module=bundle:tray.wasm scope=seat {\n"
        "    restart enabled=#true max_attempts=2\n"
        "    grants {\n"
        "        dbus kind=bus { config bus=session service=org.kde.StatusNotifierWatcher "
        "menus=#true connect_timeout=\"5s\" connections=2 receive_bytes=\"32KiB\" "
        "send_bytes=\"32KiB\" allocation_bytes=\"256KiB\" }\n"
        "        icons kind=image-decode { config theme=Adwaita { (array)theme_dirs "
        "\"/usr/share/icons\" } }\n"
        "        clk kind=clock { config timezone=#true locale=#true }\n"
        "    }\n"
        "}\n"
        "view pop type=provider provider=tray {\n"
        "    config table=widget\n"
        "    actions {\n"
        "        resize provider=tray action=resized {\n"
        "            args {\n"
        "                cols @event=columns\n"
        "                rows @event=rows\n"
        "            }\n"
        "        }\n"
        "    }\n"
        "}\n"
        "view main layout=row {\n"
        "    image cursor=pointer {\n"
        "        config name=audio-volume-high size=24 theme=Adwaita\n"
        "        actions { click popup=pop resizable=#true { size 320 240 } }\n"
        "    }\n"
        "    provider tray cursor=crosshair\n"
        "}\n"
        "output view=main edge=bottom exclusive_zone=height exclusive_edge=bottom "
        "input_region=interactive { autohide enabled=#true reveal_delay=\"50ms\" "
        "hide_delay=\"300ms\" }\n");
    struct gb_schema_error err = {};
    int fd = -1;
    CHECK(gb_declarations_prepare_file(&fd, valid, 1 << 22, &err) == 0);
    struct gb_declarations *d = nullptr;
    CHECK(gb_declarations_map_trusted(&d, fd, 1 << 22) == 0 && close(fd) == 0);
    const struct gb_decl_runtime *rt = gb_declarations_runtime(d);
    CHECK(rt->share_worker_group && rt->restart.max_attempts == 5 &&
          rt->restart.restart_uninitialized && rt->restart.initial_backoff_ns == 500'000'000ULL &&
          rt->restart.max_backoff_ns == 4'000'000'000ULL &&
          rt->restart.window_ns == 30'000'000'000ULL);
    const struct gb_decl_view *vmain = gb_declarations_view(d, 0);
    const struct gb_decl_view *vpop = gb_declarations_view(d, 1);
    CHECK((vpop->pointer_actions & GB_VIEW_RESIZE_ACTIONS) != 0);
    CHECK((vmain->pointer_actions & (GB_VIEW_POPUP_ACTIONS | GB_VIEW_CURSOR_HINTS)) ==
          (GB_VIEW_POPUP_ACTIONS | GB_VIEW_CURSOR_HINTS));
    struct gb_output_identity id = {.name = GB_BYTES_LITERAL("DP-1")};
    struct gb_glob_workspace *ws = nullptr;
    struct gb_output_effective eff = {};
    CHECK(gb_declarations_resolve(d, GB_BYTES_LITERAL("main"), &id, &ws, 1 << 20, &eff) == 0);
    CHECK(eff.exclusive_mode == 1 && eff.exclusive_edge == 3 &&
          eff.input_region == GB_INPUT_REGION_INTERACTIVE && eff.autohide_enabled &&
          eff.reveal_ns == 50'000'000ULL && eff.hide_ns == 300'000'000ULL);
    struct gb_surface_config sc = {};
    CHECK(gb_output_surface_config(&eff, &sc) == 0 && sc.exclusive_zone == 32 &&
          sc.exclusive_edge == 2 && sc.input_region_mode == GB_INPUT_REGION_INTERACTIVE &&
          sc.autohide);
    gb_output_effective_destroy(&eff);
    gb_glob_workspace_destroy(&ws);
    gb_declarations_destroy(&d);

    /* Negative Wave-2 schema checks */
    const char *bad_cases[] = {
        "schema 1\n"
        "view m type=text text=x cursor=bogus-cursor\n"
        "output view=m\n",
        "schema 1\n"
        "view m type=text text=x\n"
        "output view=m input_region=bogus\n",
        "schema 1\n"
        "view m type=text text=x\n"
        "output view=m exclusive_edge=diagonal\n",
        ("schema 1\n"
         "provider p module=p.wasm { grants { b kind=bus { config bus=invalid } } }\n"
         "view m type=text text=x\n"
         "output view=m\n"),
    };
    for (unsigned i = 0; i < sizeof(bad_cases) / sizeof(*bad_cases); ++i) {
        int bfd = -1;
        struct gb_bytes src = {(const uint8_t *)bad_cases[i], (uint32_t)strlen(bad_cases[i])};
        CHECK(gb_declarations_prepare_file(&bfd, src, 1 << 20, &err) < 0 && bfd < 0);
    }
}

static void wave3_schema_checks(void)
{
    struct gb_schema_error err = {};
    const struct gb_bytes wave3 = GB_BYTES_LITERAL(
        "schema 1\n"
        "runtime renderer=auto module_failure_domain=group arena_bytes=\"64MiB\" "
        "cache_bytes=\"32MiB\" gpu_bytes=\"128MiB\" view_bytes=\"8MiB\" text_bytes=\"8MiB\" "
        "registry_bytes=\"4MiB\" service_bytes=\"16MiB\" wasm_bytes=\"64MiB\" buffers=3 "
        "max_instances=16 starting_limit=4\n"
        "alias external description=\"*DELL*\" make=Dell*\n"
        "alias dock DP-2\n"
        "provider mpd module=bundle:mpd.wasm {\n"
        "    limits address_space_bytes=\"512MiB\"\n"
        "    restart enabled=#true max_attempts=4 initial_backoff=\"250ms\"\n"
        "    grants {\n"
        "        conn kind=stream { config path=auto }\n"
        "        art kind=image-decode { config theme=Papirus { theme_dirs \"/usr/share/icons\" "
        "\"/run/current-system/sw/share/icons\" } }\n"
        "    }\n"
        "}\n"
        "view main type=text text=ok\n"
        "output view=main edge=top height=28 exclusive_zone=auto color_policy=auto migration=none\n"
        "output alias=external edge=left width=44 exclusive_zone=auto migration=fallback\n"
        "output height=36 migration=external { match alias=dock }\n");
    int w3fd = -1;
    CHECK(gb_declarations_prepare_file(&w3fd, wave3, 1 << 22, &err) == 0);
    struct gb_declarations *w3 = nullptr;
    CHECK(gb_declarations_map_trusted(&w3, w3fd, 1 << 22) == 0 && close(w3fd) == 0);
    const struct gb_decl_runtime *w3rt = gb_declarations_runtime(w3);
    CHECK(w3rt->renderer == GB_RENDERER_AUTO && w3rt->explicit_renderer &&
          w3rt->share_worker_group && w3rt->arena_bytes == (64ULL << 20) &&
          w3rt->gpu_bytes == (128ULL << 20) && w3rt->buffers == 3 && w3rt->max_instances == 16 &&
          w3rt->starting_limit == 4);
    const struct gb_decl_provider_plan *mpd_plan = gb_declarations_provider_plan(w3, 0);
    CHECK(mpd_plan->restart.max_attempts == 4 &&
          mpd_plan->restart.initial_backoff_ns == 250'000'000ULL &&
          mpd_plan->limits.address_bytes == (512ULL << 20));
    const struct gb_decl_stream *mpd_stream = gb_declarations_stream(w3, 0, 1);
    CHECK(mpd_stream && mpd_stream->kind == GB_DECL_STREAM_AUTO &&
          !strcmp(gb_declarations_stream_name(w3, 0, 1), ""));
    CHECK(!strcmp(gb_declarations_image_theme(w3, 0, 0), "Papirus") &&
          !strcmp(gb_declarations_image_theme_dirs(w3, 0, 0),
                  "/usr/share/icons:/run/current-system/sw/share/icons"));
    CHECK(gb_declarations_alias_count(w3) == 2);

    struct gb_glob_workspace *w3ws = nullptr;
    struct gb_output_effective w3eff = {};
    struct gb_surface_config w3sc = {};
    struct gb_output_identity id_edp = {.name = GB_BYTES_LITERAL("eDP-1")};
    CHECK(gb_declarations_resolve(w3, GB_BYTES_LITERAL("main"), &id_edp, &w3ws, 1 << 20, &w3eff) ==
          0);
    CHECK(w3eff.exclusive_mode == 3 && w3eff.color_policy == GB_COLOR_AUTO &&
          w3eff.migration_mode == GB_MIGRATE_NONE);
    CHECK(gb_output_surface_config(&w3eff, &w3sc) == 0 && w3sc.exclusive_zone == 28 &&
          w3sc.color_policy == GB_COLOR_AUTO);

    struct gb_output_identity id_dell = {.name = GB_BYTES_LITERAL("HDMI-A-1"),
                                         .layout_description =
                                             GB_BYTES_LITERAL("Studio DELL U2723QE"),
                                         .make = GB_BYTES_LITERAL("Dell Inc.")};
    struct gb_bytes resolved_alias = {};
    CHECK(gb_declarations_output_alias(w3, &id_dell, &w3ws, 1 << 20, &resolved_alias) == 0 &&
          resolved_alias.length == 8 && !memcmp(resolved_alias.data, "external", 8));
    CHECK(gb_declarations_resolve(w3, GB_BYTES_LITERAL("main"), &id_dell, &w3ws, 1 << 20, &w3eff) ==
          0);
    CHECK(w3eff.edge == GB_EDGE_LEFT && w3eff.exclusive_mode == 3 &&
          w3eff.migration_mode == GB_MIGRATE_FALLBACK && w3eff.winners[GB_WIN_MIGRATION] == 1);
    CHECK(gb_output_surface_config(&w3eff, &w3sc) == 0 && w3sc.exclusive_zone == 44);

    struct gb_output_identity id_dock = {.name = GB_BYTES_LITERAL("HEADLESS-1"),
                                         .layout_name = GB_BYTES_LITERAL("DP-2")};
    CHECK(gb_declarations_resolve(w3, GB_BYTES_LITERAL("main"), &id_dock, &w3ws, 1 << 20, &w3eff) ==
          0);
    CHECK(w3eff.height == 36 && w3eff.migration_mode == GB_MIGRATE_TARGET &&
          w3eff.migration_target.length == 8 &&
          !memcmp(w3eff.migration_target.data, "external", 8));

    gb_output_effective_destroy(&w3eff);
    gb_glob_workspace_destroy(&w3ws);
    gb_declarations_destroy(&w3);
}

static void run_output_test(void)
{
    struct gb_output_effective e = {.visible = true, .layer = 2};
    struct gb_surface_config c;
    CHECK(gb_output_surface_config(&e, &c) == 0 && c.width == 0 && c.height == 32 &&
          c.anchors == 13);
    e.edge = GB_EDGE_RIGHT;
    CHECK(gb_output_surface_config(&e, &c) == 0 && c.width == 32 && c.height == 0 &&
          c.anchors == 11);
    e.present = GB_OUTPUT_WIDTH | GB_OUTPUT_HEIGHT | GB_OUTPUT_EXCLUSIVE | GB_OUTPUT_MARGIN;
    e.width = 40.5;
    e.height = 400.4;
    e.exclusive_mode = 2;
    e.margin[0] = -2.5;
    e.margin[1] = 4.5;
    CHECK(gb_output_surface_config(&e, &c) == 0 && c.width == 41 && c.height == 400 &&
          c.anchors == 8 && c.exclusive_zone == 41 && c.margin_top == -3 && c.margin_right == 5 &&
          !c.exclusive_edge);
    e.edge = GB_EDGE_BOTTOM;
    e.width = 0;
    e.height = 31.5;
    e.exclusive_mode = 1;
    CHECK(gb_output_surface_config(&e, &c) == 0 && c.width == 0 && c.height == 32 &&
          c.anchors == 14 && c.exclusive_zone == 32);
    struct gb_surface_config previous = c;
    e.height = 0.4;
    CHECK(gb_output_surface_config(&e, &c) == -EINVAL && c.height == previous.height);
    e.height = (double)INT32_MAX + 0.5;
    CHECK(gb_output_surface_config(&e, &c) == -ERANGE);
    e.height = (double)NAN;
    CHECK(gb_output_surface_config(&e, &c) == -ERANGE);
    e.height = 31;
    e.exclusive_mode = 2;
    CHECK(gb_output_surface_config(&e, &c) == 0 && c.auto_exclusive_mode == 2 &&
          c.exclusive_zone == 0);
    e.exclusive_mode = 0;
    e.exclusive_edge = 3; /* bottom, anchored */
    CHECK(gb_output_surface_config(&e, &c) == 0 && c.exclusive_edge == 2);
    e.exclusive_edge = 1; /* top, not anchored on bottom bar */
    CHECK(gb_output_surface_config(&e, &c) == -EINVAL);
    e.exclusive_edge = 0;
    e.input_region = GB_INPUT_REGION_NONE;
    CHECK(gb_output_surface_config(&e, &c) == 0 && !c.accepts_input &&
          c.input_region_mode == GB_INPUT_REGION_NONE);
    e.input_region = GB_INPUT_REGION_INTERACTIVE;
    CHECK(gb_output_surface_config(&e, &c) == 0 && c.accepts_input &&
          c.input_region_mode == GB_INPUT_REGION_INTERACTIVE);
    e.input_region = GB_INPUT_REGION_AUTO;
    e.keyboard = 2;
    CHECK(gb_output_surface_config(&e, &c) == 0 && c.keyboard_mode == 2);
    e.keyboard = 0;
    e.color_policy = GB_COLOR_HDR_MANAGED;
    CHECK(!gb_output_surface_config(&e, &c) && c.color_policy == GB_COLOR_HDR_MANAGED);
    e.color_policy = GB_COLOR_COMPOSITOR_DEFAULT;
    CHECK(!gb_output_surface_config(&e, &c) && c.color_policy == GB_COLOR_COMPOSITOR_DEFAULT);
    e.color_policy = GB_COLOR_AUTO;
    CHECK(!gb_output_surface_config(&e, &c) && c.color_policy == GB_COLOR_AUTO);
    e.color_policy = 7;
    CHECK(gb_output_surface_config(&e, &c) == -EINVAL);
    e.color_policy = 0;
    e.scale = gb_scale_from_factor(1.234567);
    CHECK(!gb_output_surface_config(&e, &c) && c.raster_scale == e.scale && c.height == 31);
    e.scale = UINT64_MAX;
    CHECK(gb_output_surface_config(&e, &c) == -EINVAL);
    e.scale = 0;
    CHECK(gb_output_surface_config(&e, &c) == 0 && c.auto_ui_scale && c.ui_scale == 0);
    e.ui_scale = gb_scale_from_factor(2.0);
    CHECK(gb_output_surface_config(&e, &c) == 0 && !c.auto_ui_scale && c.ui_scale == 240);
    e.ui_scale = UINT64_MAX;
    CHECK(gb_output_surface_config(&e, &c) == -EINVAL);
    e.ui_scale = 0;
    /* Physical-PPI ui_scale resolution across 1080p, 1440p, SDQHD, 4K, 5K, compositor-scaled 5K,
     * fractional xdg_output 5K, bogus 160x90mm EDID, and virtual 0x0mm outputs. */
    struct gb_output_info uio = {.mode_width = 1920,
                                 .mode_height = 1080,
                                 .physical_width = 600,
                                 .physical_height = 340,
                                 .scale = 1};
    CHECK(gb_output_resolve_ui_scale(&uio, 0, false) == 120);
    CHECK(gb_output_resolve_ui_scale(&uio, 0, true) == 120);
    uio.mode_width = 2560;
    uio.mode_height = 1440;
    CHECK(gb_output_resolve_ui_scale(&uio, 0, true) == 120);
    uio.mode_width = 2560;
    uio.mode_height = 2880;
    uio.physical_width = 470;
    uio.physical_height = 520;
    CHECK(gb_output_resolve_ui_scale(&uio, 0, true) == 150); /* LG SDQHD -> 1.25x */
    uio.mode_width = 3840;
    uio.mode_height = 2160;
    uio.physical_width = 600;
    uio.physical_height = 340;
    CHECK(gb_output_resolve_ui_scale(&uio, 0, true) == 180); /* 27" 4K @ scale 1 -> 1.5x */
    uio.mode_width = 5120;
    uio.mode_height = 2880;
    CHECK(gb_output_resolve_ui_scale(&uio, 0, true) == 240); /* 27" 5K @ scale 1 -> 2.0x */
    CHECK(gb_output_resolve_ui_scale(&uio, 180, false) == 180);
    uio.scale = 2;
    CHECK(gb_output_resolve_ui_scale(&uio, 0, true) == 120); /* compositor 2x -> no double scale */
    uio.scale = 1;
    uio.logical_size = true;
    uio.logical_width = 2560;
    uio.logical_height = 1440;
    CHECK(gb_output_resolve_ui_scale(&uio, 0, true) == 120); /* xdg_output 2x -> no double scale */
    uio.transform = WL_OUTPUT_TRANSFORM_90;
    uio.logical_width = 1440;
    uio.logical_height = 2560;
    CHECK(gb_output_resolve_ui_scale(&uio, 0, true) == 120); /* 90-deg rotated xdg_output 2x */
    uio.logical_width = 2880;
    uio.logical_height = 5120;
    CHECK(gb_output_resolve_ui_scale(&uio, 0, true) == 240); /* 90-deg rotated unscaled 5K -> 2x */
    uio.transform = WL_OUTPUT_TRANSFORM_NORMAL;
    uio.logical_size = false;
    uio.physical_width = 160;
    uio.physical_height = 90;
    CHECK(gb_output_resolve_ui_scale(&uio, 0, true) == 120); /* bogus aspect-ratio EDID guard */
    uio.physical_width = 0;
    uio.physical_height = 0;
    CHECK(gb_output_resolve_ui_scale(&uio, 0, true) == 120); /* virtual output */
    e.autohide_enabled = true;
    e.reveal_ns = 80'000'000;
    e.hide_ns = 400'000'000;
    CHECK(gb_output_surface_config(&e, &c) == 0 && c.autohide && c.accepts_input &&
          c.requires_cursor && c.reveal_ns == 80'000'000 && c.hide_ns == 400'000'000);
    e.autohide_enabled = false;
    e.reveal_ns = 0;
    e.hide_ns = 0;
    struct gb_output_effective copy = e;
    CHECK(gb_output_compare(&e, &copy) == GB_OUTPUT_UNCHANGED);
    copy.present |= GB_OUTPUT_SCALE | GB_OUTPUT_UI_SCALE;
    copy.present |= GB_OUTPUT_CONFIGURE_TIMEOUT;
    copy.configure_timeout_ns = 350000000;
    CHECK(gb_output_compare(&e, &copy) == GB_OUTPUT_UNCHANGED);
    copy.ui_scale = 240;
    CHECK(gb_output_compare(&e, &copy) == GB_OUTPUT_RECREATE);
    copy.ui_scale = 0;
    copy.node_paths[0] = GB_BYTES_LITERAL("/dev/dri/renderD128");
    CHECK(gb_output_compare(&e, &copy) == GB_OUTPUT_UPDATE);
    e.node_paths[0] = copy.node_paths[0];
    CHECK(gb_output_compare(&e, &copy) == GB_OUTPUT_UNCHANGED);
    copy.node_paths[1] = GB_BYTES_LITERAL("/dev/dri/card1");
    CHECK(gb_output_compare(&e, &copy) == GB_OUTPUT_UPDATE);
    copy.node_paths[1] = (struct gb_bytes){};
    copy.migration_mode = GB_MIGRATE_FALLBACK;
    CHECK(gb_output_compare(&e, &copy) == GB_OUTPUT_UPDATE);
    copy.migration_mode = GB_MIGRATE_NONE;
    copy.scale = 150;
    CHECK(gb_output_compare(&e, &copy) == GB_OUTPUT_UPDATE);
    copy.height += 1;
    CHECK(gb_output_compare(&e, &copy) == GB_OUTPUT_RECREATE);
    wave2_schema_checks();
    wave3_schema_checks();
    puts("output policy: edge geometry, explicit quantization, exclusive zone, margins and "
         "unsupported mode rejection passed");
}

static struct gb_declarations *rv_document(const char *policy, const char *option,
                                           const char *parts, const char *selectors)
{
    char *text;
    int size =
        asprintf(&text,
                 "schema 1\n"
                 "provider p module=memory.wasm { config { nested { - configure_timeout=%s } } }\n"
                 "view v type=text { parts %s }\n"
                 "output view=v %s\n"
                 "output view=v { match name=\"%s\" }\n",
                 option, parts, policy, selectors);
    CHECK(size > 0);
    int fd;
    struct gb_schema_error error;
    struct gb_declarations *d;
    CHECK(!gb_declarations_prepare_file(
              &fd, (struct gb_bytes){(const uint8_t *)text, (uint32_t)size}, 1 << 21, &error) &&
          !gb_declarations_map_trusted(&d, fd, 1 << 21) && !close(fd));
    free(text);
    return d;
}
static void run_reload_values_test(void)
{
    const char *parts = "{\n"
                        "    - text=A\n"
                        "    - text=B\n"
                        "}";
    struct gb_declarations *base = rv_document("", "11", parts, "*");
    struct gb_declarations *policy = rv_document("configure_timeout=\"0.5s\"", "11", parts, "*");
    CHECK(!gb_declarations_same_values(base, policy) &&
          gb_declarations_same_live_values(base, policy) &&
          gb_declarations_same_live_values(policy, base));
    struct gb_declarations *others[] = {
        rv_document("configure_timeout=0", "12", parts, "*"),
        rv_document("configure_timeout=0", "\"11\"", parts, "*"),
        rv_document("configure_timeout=0", "11",
                    "{\n"
                    "    - text=B\n"
                    "    - text=A\n"
                    "}",
                    "*"),
        rv_document("configure_timeout=0", "11", parts, "DP-*"),
        rv_document("configure_timeout=0 { style configure_timeout=100 }", "11", parts, "*")};
    for (size_t i = 0; i < sizeof(others) / sizeof(*others); ++i) {
        CHECK(!gb_declarations_same_live_values(policy, others[i]) &&
              !gb_declarations_same_live_values(others[i], policy));
        gb_declarations_destroy(&others[i]);
    }
    gb_declarations_destroy(&base);
    gb_declarations_destroy(&policy);
    puts("reload equivalence preserves nested provider options, typed values, child order, styling "
         "and selector identity");
}

/* ---- configure_wait_test -------------------------------------------------- */
struct view {
    struct view *configure_before, *configure_after;
    union {
        size_t configure_position;
        uint64_t configure_until;
    };
};
#include "app/configure_wait.h"

enum { cwait_count = 127 };
static void cwait_inspect(struct configure_queue *q, const struct view *views,
                          const uint64_t *expected)
{
    uint64_t earliest = UINT64_MAX;
    size_t pending = 0;
    for (size_t i = 0; i < cwait_count; ++i) {
        size_t pos = views[i].configure_position;
        CHECK((pos != 0) == (expected[i] != 0));
        if (pos) {
            ++pending;
            if (q->entries)
                CHECK(pos <= q->count && q->entries[pos - 1].view == &views[i] &&
                      q->entries[pos - 1].deadline == expected[i] && !views[i].configure_before &&
                      !views[i].configure_after);
            else
                CHECK(views[i].configure_until == expected[i]);
            if (earliest > expected[i])
                earliest = expected[i];
        }
    }
    CHECK(pending == q->count && configure_deadline(q) == earliest);
    CHECK((!configure_first(q)) == (!pending));
    if (pending)
        CHECK(expected[configure_first(q) - views] == earliest);
    if (q->heap) {
        for (size_t i = 1; i < q->count; ++i)
            CHECK(q->entries[(i - 1) / 2].deadline <= q->entries[i].deadline);
    } else if (!q->entries) {
        const struct view *prev = nullptr;
        size_t n = 0;
        for (const struct view *v = q->first; v; v = v->configure_after) {
            CHECK(++n <= pending && v->configure_before == prev &&
                  (!prev || prev->configure_until <= v->configure_until));
            prev = v;
        }
        CHECK(n == pending && q->last == prev);
    }
}
static void run_configure_wait_test(void)
{
    struct configure_queue q = {};
    struct view views[cwait_count] = {};
    uint64_t expected[cwait_count] = {};
    CHECK(!configure_reserve(&q, 0) && !q.entries && configure_reserve(&q, SIZE_MAX) == -EOVERFLOW);
    uint32_t rng = 17;
    for (unsigned round = 0; round < 8; ++round) {
        for (size_t i = 0; i < cwait_count; ++i) {
            CHECK(!configure_reserve(&q, i + 1));
            rng = rng * 1664525u + 1013904223u;
            uint64_t duration = round % 3 == 0   ? 10
                                : round % 3 == 1 ? cwait_count - i
                                                 : (rng >> 24) + 1;
            CHECK(!configure_insert(&q, &views[i], 100, duration));
            expected[i] = 100 + duration;
            cwait_inspect(&q, views, expected);
        }
        for (size_t i = 0; i < cwait_count; ++i) {
            size_t removed = (i * 53 + round) % cwait_count;
            configure_remove(&q, &views[removed]);
            expected[removed] = 0;
            cwait_inspect(&q, views, expected);
        }
        if (round % 3 < 2)
            CHECK(!q.entries);
        configure_clear(&q);
    }
    CHECK(!configure_reserve(&q, cwait_count));
    size_t crossing = 0;
    for (; crossing < 64; ++crossing) {
        expected[crossing] = 100 + 2 * crossing + 2;
        CHECK(!configure_insert(&q, &views[crossing], 100, expected[crossing] - 100));
    }
    cwait_deny_storage = true;
    int result = 0;
    for (; crossing < cwait_count; ++crossing) {
        result = configure_insert(&q, &views[crossing], 100, 65);
        if (result)
            break;
        expected[crossing] = 165;
    }
    CHECK(crossing < cwait_count && result == -ENOMEM && !q.entries);
    cwait_inspect(&q, views, expected);
    cwait_deny_storage = false;
    CHECK(!configure_insert(&q, &views[crossing], 100, 65) && q.entries);
    expected[crossing] = 165;
    cwait_inspect(&q, views, expected);
    cwait_deny_storage = true;
    CHECK(configure_reserve(&q, 1) == -EINVAL &&
          configure_reserve(&q, cwait_count + 1) == -ENOMEM && q.planned == cwait_count &&
          q.capacity == cwait_count);
    cwait_deny_storage = false;
    cwait_inspect(&q, views, expected);
    configure_clear(&q);
    memset(expected, 0, sizeof(expected));
    CHECK(!configure_reserve(&q, 2) &&
          !configure_insert(&q, &views[0], UINT64_MAX - 50, UINT64_MAX) &&
          !configure_insert(&q, &views[1], UINT64_MAX - 50, 50));
    expected[0] = expected[1] = UINT64_MAX - 1;
    cwait_inspect(&q, views, expected);
    configure_clear(&q);
    expected[0] = expected[1] = 0;
    cwait_inspect(&q, views, expected);
    configure_clear(&q);
    CHECK(!configure_reserve(&q, cwait_count));
    for (size_t i = 0; i < cwait_count; ++i) {
        uint64_t duration = (i * 31) % cwait_count + 1;
        CHECK(!configure_insert(&q, &views[i], 100, duration));
        expected[i] = 100 + duration;
    }
    bool promoted = false;
    while (q.count) {
        struct view *first = configure_first(&q);
        promoted |= q.heap;
        expected[first - views] = 0;
        configure_remove(&q, first);
        cwait_inspect(&q, views, expected);
    }
    CHECK(promoted);
    configure_clear(&q);
    puts("configure waits: equal and mixed deadlines, insertion, interior removal, growth, "
         "saturation and bulk withdrawal passed");
}

static uint32_t comp_random_word(uint32_t *seed)
{
    *seed = *seed * 1664525u + 1013904223u;
    return *seed;
}
static void comp_normalized(struct gb_composition *c)
{
    const struct gb_bytes text = GB_BYTES_LITERAL("Aé🌙בx");
    const uint32_t pos[] = {0, 1, 3, 7, 9, 10}, units[] = {0, 1, 2, 4, 5, 6};
    uint32_t seed = 814092;
    for (unsigned turn = 0; turn < 400; ++turn) {
        uint32_t a = comp_random_word(&seed) % 6, b = comp_random_word(&seed) % 6, masks[5] = {};
        gb_composition_preedit(c, text, (int32_t)pos[a], (int32_t)pos[b]);
        uint32_t hints = comp_random_word(&seed) % 96;
        for (uint32_t j = 0; j < hints; ++j) {
            uint32_t from = comp_random_word(&seed) % 6, to = comp_random_word(&seed) % 6,
                     tag = comp_random_word(&seed) % 7 + 1;
            if (from > to) {
                uint32_t tmp = from;
                from = to;
                to = tmp;
            }
            gb_composition_hint(c, pos[from], pos[to], tag);
            for (uint32_t k = from; k < to; ++k)
                masks[k] |= 1u << (tag - 1);
        }
        for (uint32_t k = a < b ? a : b; k < (a > b ? a : b); ++k)
            masks[k] |= GB_PREEDIT_CURSOR_RANGE;
        struct gb_composition_edit e = gb_composition_done(c);
        struct gb_preedit_view v;
        CHECK(!e.commit_error && !e.preedit_error && e.preedit &&
              !gb_preedit_open(gb_preedit_bytes(e.preedit), &v));
        CHECK(v.text.length == 10 && !memcmp(v.text.data, text.data, 10) &&
              v.begin16 == (int32_t)units[a] && v.end16 == (int32_t)units[b]);
        uint32_t run = 0;
        for (uint32_t k = 0; k < 5; ++k) {
            CHECK(run < v.count && gb_get_u32(v.runs + run * 12 + 8) == masks[k]);
            if (k == 4 || masks[k] != masks[k + 1]) {
                CHECK(gb_get_u32(v.runs + run * 12) == pos[k + 1] &&
                      gb_get_u32(v.runs + run * 12 + 4) == units[k + 1]);
                ++run;
            }
        }
        CHECK(run == v.count);
        gb_preedit_release(e.preedit);
    }
}
static void comp_widths_and_pressure(void)
{
    const uint32_t lengths[] = {255, 256, 65535, 65536};
    for (unsigned w = 0; w < 4; ++w) {
        struct gb_composition_pool *p;
        struct gb_composition *c;
        CHECK(!gb_composition_pool_create(&p, 32u << 20) && !gb_composition_create(&c, p));
        uint32_t len = lengths[w];
        uint8_t *text = malloc(len);
        CHECK(text);
        memset(text, 'a', len);
        gb_composition_preedit(c, (struct gb_bytes){text, len}, -1, -1);
        for (uint32_t i = 1; i <= 7; ++i)
            gb_composition_hint(c, 0, len, i);
        for (uint32_t i = 0; i < 4 * len; ++i)
            gb_composition_hint(c, i % len, len, i % 7 + 1);
        struct gb_composition_edit e = gb_composition_done(c);
        struct gb_preedit_view v;
        CHECK(!e.preedit_error && !gb_preedit_open(gb_preedit_bytes(e.preedit), &v) &&
              v.count == 1 && gb_get_u32(v.runs) == len && gb_get_u32(v.runs + 8) == 127);
        gb_preedit_release(e.preedit);
        gb_composition_destroy(&c);
        gb_composition_pool_release(p);
        free(text);
    }
    struct gb_composition_pool *p;
    struct gb_composition *a, *b;
    CHECK(!gb_composition_pool_create(&p, 5200) && !gb_composition_create(&a, p) &&
          !gb_composition_create(&b, p));
    uint8_t text[4096];
    memset(text, 'q', sizeof(text));
    gb_composition_commit(a, (struct gb_bytes){text, sizeof(text)});
    struct gb_composition_edit e = gb_composition_done(a);
    CHECK(!e.commit_error && e.commit.length == sizeof(text));
    gb_composition_commit(b, (struct gb_bytes){text, sizeof(text)});
    CHECK(gb_composition_done(b).commit_error == -ENOSPC &&
          !memcmp(e.commit.data, text, sizeof(text)));
    gb_composition_reset(a);
    gb_composition_commit(b, (struct gb_bytes){text, sizeof(text)});
    CHECK(!gb_composition_done(b).commit_error && gb_composition_peak(p) <= 5200);
    gb_composition_destroy(&a);
    gb_composition_destroy(&b);
    gb_composition_pool_release(p);
}
static void run_composition_test(void)
{
    struct gb_composition_pool *p = nullptr;
    struct gb_composition *c = nullptr;
    CHECK(!gb_composition_pool_create(&p, 65536) && !gb_composition_create(&c, p));
    comp_normalized(c);
    comp_widths_and_pressure();
    gb_composition_hint(c, 0, 4, 1);
    gb_composition_preedit(c, GB_BYTES_LITERAL("🌙"), -1, -1);
    gb_composition_commit(c, GB_BYTES_LITERAL("old"));
    gb_composition_commit(c, GB_BYTES_LITERAL("字"));
    struct gb_composition_edit edit = gb_composition_done(c);
    struct gb_preedit_view v;
    CHECK(!edit.preedit_error && !edit.commit_error && edit.commit.length == 3 &&
          !memcmp(edit.commit.data, "字", 3) &&
          !gb_preedit_open(gb_preedit_bytes(edit.preedit), &v) && v.begin == -1);
    struct gb_preedit *held = edit.preedit;
    edit = gb_composition_done(c);
    CHECK(!edit.preedit && !edit.commit.length);
    gb_composition_preedit(c, GB_BYTES_LITERAL("🌙"), 2, 2);
    gb_composition_commit(c, GB_BYTES_LITERAL("yes"));
    edit = gb_composition_done(c);
    CHECK(edit.preedit_error == -EINVAL && !edit.preedit && !edit.commit_error &&
          edit.commit.length == 3);
    gb_composition_preedit(c, GB_BYTES_LITERAL("éa"), 0, 0);
    gb_composition_hint(c, 1, 2, 7);
    edit = gb_composition_done(c);
    CHECK(edit.preedit_error == -EINVAL && !edit.preedit);
    gb_composition_commit(c, GB_BYTES_LITERAL("x"));
    gb_composition_delete(c, 1, 0);
    edit = gb_composition_done(c);
    CHECK(edit.commit_error == -ENOTSUP && !edit.commit.length);
    gb_composition_commit(c, GB_BYTES_LITERAL("\xff"));
    edit = gb_composition_done(c);
    CHECK(edit.commit_error == -EILSEQ && !edit.commit.length);
    gb_composition_preedit(c, GB_BYTES_LITERAL("x"), 0, 1);
    gb_composition_hint(c, 0, 2, 6);
    gb_composition_preedit(c, GB_BYTES_LITERAL("y"), 0, 1);
    edit = gb_composition_done(c);
    CHECK(!edit.preedit_error && edit.preedit);
    gb_preedit_release(edit.preedit);
    gb_composition_destroy(&c);
    gb_composition_pool_release(p);
    CHECK(!gb_preedit_open(gb_preedit_bytes(held), &v));
    gb_preedit_release(held);
    struct gb_ime_serial serial = {};
    CHECK(!gb_ime_done(&serial, 0) && !gb_ime_sent(&serial, GB_IME_ENABLE) &&
          serial.activation == 1);
    CHECK(!gb_ime_sent(&serial, GB_IME_UPDATE) && gb_ime_done(&serial, 1) && !serial.feedback);
    CHECK(gb_ime_sent(&serial, GB_IME_UPDATE) == -EINVAL && gb_ime_done(&serial, 2) &&
          serial.feedback);
    CHECK(!gb_ime_sent(&serial, GB_IME_DISABLE) && !gb_ime_done(&serial, 2));
    CHECK(!gb_ime_sent(&serial, GB_IME_ENABLE) && !gb_ime_done(&serial, 2) &&
          gb_ime_done(&serial, 4));
    gb_ime_left(&serial);
    CHECK(!gb_ime_done(&serial, 4));
    serial.commits = UINT32_MAX;
    CHECK(gb_ime_sent(&serial, GB_IME_ENABLE) == -EOVERFLOW && !serial.activation);
    puts("composition transactions, overlapping UTF-8/UTF-16 ranges, retained images and "
         "activation serials passed");
}

struct wlt_fixture {
    struct wl_display *server;
    struct wl_client *client;
    struct gb_reactor *reactor;
    struct gb_wayland *connection;
    uint32_t callbacks, globals, wlt_removed;
    bool reentry, stop_in_callback;
};
static void wlt_sync_done(void *data, struct wl_callback *callback, uint32_t serial)
{
    (void)serial;
    struct wlt_fixture *f = data;
    ++f->callbacks;
    if (f->reentry) {
        CHECK(gb_wayland_begin(f->connection, 1) == -EBUSY);
        CHECK(gb_wayland_dispatch_pending(f->connection, 1) == -EBUSY);
        CHECK(gb_wayland_prepare(f->connection) == -EBUSY);
        CHECK(gb_wayland_finish(f->connection) == -EBUSY);
    }
    if (f->stop_in_callback) {
        CHECK(gb_wayland_stop(f->connection) == 0);
        CHECK(gb_wayland_destroy(&f->connection) == -EBUSY);
    }
    wl_callback_destroy(callback);
}
static const struct wl_callback_listener wlt_sync_listener = {wlt_sync_done};
static void wlt_request_sync(struct wlt_fixture *f)
{
    struct wl_callback *callback = wl_display_sync(gb_wayland_display(f->connection));
    CHECK(callback && wl_callback_add_listener(callback, &wlt_sync_listener, f) == 0);
}
static void wlt_create(struct wlt_fixture *f)
{
    *f = (struct wlt_fixture){};
    f->server = wl_display_create();
    CHECK(f->server);
    int pair[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) == 0);
    int buffer = 4096;
    CHECK(setsockopt(pair[0], SOL_SOCKET, SO_SNDBUF, &buffer, sizeof(buffer)) == 0);
    f->client = wl_client_create(f->server, pair[1]);
    CHECK(f->client);
    struct wl_display *display = wl_display_connect_to_fd(pair[0]);
    CHECK(display);
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(gb_reactor_create(&f->reactor, &config, &diagnostic) == 0);
    CHECK(gb_wayland_attach(&f->connection, f->reactor, 9, display, 65536) == 0);
}
static void wlt_server_progress(struct wlt_fixture *f)
{
    CHECK(wl_event_loop_dispatch(wl_display_get_event_loop(f->server), 0) == 0);
    wl_display_flush_clients(f->server);
}
static void wlt_route(struct wlt_fixture *f, uint64_t deadline)
{
    struct gb_io_event events[32];
    size_t count;
    CHECK(gb_reactor_poll(f->reactor, events, 32, deadline, &count) == 0);
    for (size_t i = 0; i < count; ++i) {
        if (events[i].owner == 17) {
            CHECK(gb_reactor_retire(f->reactor, 17, events[i].ticket) == 0);
            continue;
        }
        struct gb_io_event wrong = events[i];
        ++wrong.owner;
        CHECK(gb_event_dispatch(&wrong) == -EPROTO);
        CHECK(gb_event_dispatch(&events[i]) == 0);
        CHECK(gb_event_dispatch(&events[i]) == -ESTALE);
    }
}
static int wlt_turn(struct wlt_fixture *f, uint32_t budget, bool server)
{
    uint32_t before = f->callbacks + f->globals + f->wlt_removed;
    int result = gb_wayland_begin(f->connection, budget);
    CHECK(f->callbacks + f->globals + f->wlt_removed - before <= budget);
    if (result < 0)
        return result;
    if (server)
        wlt_server_progress(f);
    /* A real compositor runs independently. The wlt_fixture is driven on this
     * thread, so the wait stays finite and cannot starve its server side. */
    wlt_route(f, result ? 0 : test_now() + 1'000'000);
    return gb_wayland_finish(f->connection);
}
static void wlt_await_callbacks(struct wlt_fixture *f, uint32_t count)
{
    uint64_t end = test_deadline();
    while (f->callbacks < count) {
        CHECK(test_now() < end);
        CHECK(wlt_turn(f, 7, true) == 0);
    }
}
static void wlt_destroy(struct wlt_fixture *f)
{
    CHECK(gb_wayland_stop(f->connection) == 0);
    uint64_t end = test_deadline();
    for (;;) {
        struct gb_wayland_stats stats;
        CHECK(gb_wayland_get_stats(f->connection, &stats) == 0);
        CHECK(stats.prepared == stats.read + stats.cancelled && !stats.reading);
        int result = gb_wayland_destroy(&f->connection);
        if (!result)
            break;
        CHECK(result == -EBUSY && test_now() < end);
        wlt_route(f, test_now() + 1'000'000);
        CHECK(gb_wayland_stop(f->connection) == 0);
    }
    CHECK(gb_reactor_destroy(&f->reactor) == 0);
    wl_display_destroy_clients(f->server);
    wl_display_destroy(f->server);
}
static void wlt_global(void *data, struct wl_registry *registry, uint32_t name,
                       const char *interface, uint32_t version)
{
    (void)registry;
    (void)name;
    struct wlt_fixture *f = data;
    CHECK(!strcmp(interface, "wl_compositor") && version == 6);
    ++f->globals;
}
static void wlt_removed(void *data, struct wl_registry *registry, uint32_t name)
{
    (void)registry;
    (void)name;
    ++((struct wlt_fixture *)data)->wlt_removed;
}
static const struct wl_registry_listener wlt_registry_listener = {wlt_global, wlt_removed};
static void wlt_unused_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    (void)client;
    (void)data;
    (void)version;
    (void)id;
    CHECK(false);
}
static void run_wayland_test(void)
{
    struct wlt_fixture f;
    /* Application work scheduled after callbacks can produce the only request
     * that wakes the compositor. Its reply must resolve the very next wait. */
    wlt_create(&f);
    CHECK(gb_wayland_dispatch_pending(f.connection, 1) == 0);
    wlt_request_sync(&f);
    CHECK(gb_wayland_prepare(f.connection) == 0);
    CHECK(gb_wayland_dispatch_pending(f.connection, 1) == -EBUSY);
    wlt_server_progress(&f);
    wlt_route(&f, test_deadline());
    CHECK(gb_wayland_finish(f.connection) == 0);
    CHECK(gb_wayland_dispatch_pending(f.connection, 1) == 0 && f.callbacks == 1);
    wlt_destroy(&f);

    wlt_create(&f);
    /* An unrelated completion and an empty poll must both cancel preparation. */
    CHECK(gb_wayland_begin(f.connection, 1) == 0);
    CHECK(gb_wayland_begin(f.connection, 1) == -EBUSY);
    gb_ticket timer;
    CHECK(gb_reactor_at(f.reactor, 17, test_now(), nullptr, &timer) == 0);
    wlt_route(&f, test_deadline());
    CHECK(gb_wayland_finish(f.connection) == 0);
    CHECK(gb_wayland_begin(f.connection, 1) == 0);
    wlt_route(&f, test_now() + 1'000'000);
    CHECK(gb_wayland_finish(f.connection) == 0);
    struct gb_wayland_stats stats;
    CHECK(gb_wayland_get_stats(f.connection, &stats) == 0 && stats.prepared == 2 &&
          stats.cancelled == 2 && !stats.read);
    /* A request burst fills the small socket send buffer while the peer stalls.
     * The adapter must preserve read interest while also waiting to flush. */
    for (unsigned i = 0; i < 3000; ++i)
        wlt_request_sync(&f);
    CHECK(wlt_turn(&f, 7, false) == 0);
    CHECK(gb_wayland_get_stats(f.connection, &stats) == 0 && stats.write_waits);
    f.reentry = true;
    wlt_await_callbacks(&f, 3000);
    CHECK(gb_wayland_get_stats(f.connection, &stats) == 0 && stats.read &&
          stats.dispatched == 3000);
    struct wl_registry *registry = wl_display_get_registry(gb_wayland_display(f.connection));
    CHECK(registry && wl_registry_add_listener(registry, &wlt_registry_listener, &f) == 0);
    enum { GLOBALS = 257 };
    struct wl_global *globals[GLOBALS];
    for (unsigned i = 0; i < GLOBALS; ++i) {
        globals[i] =
            wl_global_create(f.server, &wl_compositor_interface, 6, nullptr, wlt_unused_bind);
        CHECK(globals[i]);
    }
    wlt_request_sync(&f);
    wlt_await_callbacks(&f, 3001);
    CHECK(f.globals == GLOBALS);
    for (unsigned i = 0; i < GLOBALS; ++i)
        wl_global_destroy(globals[i]);
    wlt_request_sync(&f);
    wlt_await_callbacks(&f, 3002);
    CHECK(f.wlt_removed == GLOBALS);
    wl_registry_destroy(registry);
    f.stop_in_callback = true;
    wlt_request_sync(&f);
    uint64_t end = test_deadline();
    while (f.callbacks != 3003) {
        CHECK(test_now() < end);
        int result = wlt_turn(&f, 1, true);
        CHECK(result == 0 || result == -ESHUTDOWN);
    }
    wlt_destroy(&f);

    wlt_create(&f);
    wl_client_post_implementation_error(f.client, "deliberate fixture error");
    wlt_server_progress(&f);
    f.client = nullptr;
    end = test_deadline();
    int result;
    do {
        CHECK(test_now() < end);
        result = wlt_turn(&f, 1, false);
    } while (!result);
    CHECK(result == -EPROTO);
    struct gb_wayland_error error;
    CHECK(gb_wayland_get_error(f.connection, &error) == 0 && error.error == -EPROTO &&
          error.interface && !strcmp(error.interface, "wl_display"));
    wlt_destroy(&f);
    wlt_create(&f);
    CHECK(gb_wayland_begin(f.connection, 1) == 0);
    wl_client_destroy(f.client);
    f.client = nullptr;
    wlt_route(&f, test_deadline());
    CHECK(gb_wayland_finish(f.connection) == -EPIPE);
    wlt_destroy(&f);
    puts("Wayland transport: bounded callbacks, prepare/read/cancel, flush pressure, reentry, "
         "errors and retirement passed");
}

/* A deterministic queued-event regression. Both arguments own a reference to
 * the same proxy. Destroying it after read but before wla_dispatch must supply NULL
 * to the listener AND retire both references, including a discarded wla_receiver.
 * LeakSanitizer detects the missing unrefs in unpatched libwayland 1.26.0. */
static const struct wl_interface *wla_object_types[] = {&wl_output_interface, &wl_output_interface};
static const struct wl_message wla_messages[] = {{"objects", "?o?o", wla_object_types}};
static const struct wl_interface wla_interface = {"gb_test_refs", 1, 0, nullptr, 1, wla_messages};
static struct wl_resource *wla_receiver_resource, *wla_output_resource;
static struct wl_proxy *wla_receiver;
static struct wl_output *wla_output;
static unsigned wla_callbacks;
static bool wla_destroyed_argument;
static void wla_release_output(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    wl_resource_destroy(resource);
}
static const struct wl_output_interface wla_output_implementation = {wla_release_output};
static void wla_bind_output(struct wl_client *client, void *owner, uint32_t version, uint32_t id)
{
    (void)owner;
    wla_output_resource = wl_resource_create(client, &wl_output_interface, (int)version, id);
    CHECK(wla_output_resource);
    wl_resource_set_implementation(wla_output_resource, &wla_output_implementation, nullptr,
                                   nullptr);
}
static void wla_bind_receiver(struct wl_client *client, void *owner, uint32_t version, uint32_t id)
{
    (void)owner;
    wla_receiver_resource = wl_resource_create(client, &wla_interface, (int)version, id);
    CHECK(wla_receiver_resource);
    wl_resource_set_implementation(wla_receiver_resource, nullptr, nullptr, nullptr);
}
static int wla_dispatch(const void *implementation, void *target, uint32_t opcode,
                        const struct wl_message *message, union wl_argument *arguments)
{
    (void)implementation;
    CHECK(target == wla_receiver && !opcode && message == &wla_messages[0]);
    struct wl_object *expected = wla_destroyed_argument ? nullptr : (struct wl_object *)wla_output;
    CHECK(arguments[0].o == expected && arguments[1].o == expected);
    ++wla_callbacks;
    return 0;
}
static void wla_global(void *owner, struct wl_registry *registry, uint32_t name, const char *kind,
                       uint32_t version)
{
    (void)owner;
    if (!strcmp(kind, wla_interface.name)) {
        wla_receiver = wl_registry_bind(registry, name, &wla_interface, version);
        CHECK(wla_receiver &&
              wl_proxy_add_dispatcher(wla_receiver, wla_dispatch, nullptr, nullptr) == 0);
    } else if (!strcmp(kind, "wl_output")) {
        wla_output = wl_registry_bind(registry, name, &wl_output_interface, version);
        CHECK(wla_output);
    } else
        CHECK(false);
}
static void wla_removed(void *owner, struct wl_registry *registry, uint32_t name)
{
    (void)owner;
    (void)registry;
    (void)name;
}
static const struct wl_registry_listener wla_registry_listener = {wla_global, wla_removed};
static void wla_read_events(struct wl_display *client, struct wl_display *server)
{
    CHECK(wl_display_flush(client) >= 0);
    CHECK(wl_event_loop_dispatch(wl_display_get_event_loop(server), 0) == 0);
    wl_display_flush_clients(server);
    CHECK(wl_display_prepare_read(client) == 0 && wl_display_read_events(client) == 0);
}
static void wla_scenario(bool destroy_argument, bool destroy_receiver)
{
    wla_receiver_resource = wla_output_resource = nullptr;
    wla_callbacks = 0;
    wla_destroyed_argument = destroy_argument;
    struct wl_display *server = wl_display_create();
    CHECK(server && wl_global_create(server, &wl_output_interface, 4, nullptr, wla_bind_output) &&
          wl_global_create(server, &wla_interface, 1, nullptr, wla_bind_receiver));
    int sockets[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) == 0 &&
          wl_client_create(server, sockets[0]));
    struct wl_display *client = wl_display_connect_to_fd(sockets[1]);
    CHECK(client);
    struct wl_registry *registry = wl_display_get_registry(client);
    CHECK(registry && wl_registry_add_listener(registry, &wla_registry_listener, nullptr) == 0);
    wla_read_events(client, server);
    CHECK(wl_display_dispatch_pending(client) >= 0 && wla_receiver && wla_output);
    wla_read_events(client, server);
    CHECK(wla_receiver_resource && wla_output_resource);
    wl_resource_post_event(wla_receiver_resource, 0, wla_output_resource, wla_output_resource);
    wla_read_events(client, server); /* Queue, without dispatching the object arguments. */
    if (destroy_argument) {
        wl_output_release(wla_output);
        wla_output = nullptr;
    }
    if (destroy_receiver) {
        wl_proxy_destroy(wla_receiver);
        wla_receiver = nullptr;
    }
    CHECK(wl_display_dispatch_pending(client) >= 0 &&
          wla_callbacks == (destroy_receiver ? 0u : 1u));
    if (wla_receiver) {
        wl_proxy_destroy(wla_receiver);
        wla_receiver = nullptr;
    }
    if (wla_output) {
        wl_output_release(wla_output);
        wla_output = nullptr;
    }
    wl_registry_destroy(registry);
    wl_display_disconnect(client);
    wl_display_destroy_clients(server);
    wl_display_destroy(server);
    wla_receiver_resource = wla_output_resource = nullptr;
}
static void run_wayland_argument_test(void)
{
    for (unsigned i = 0; i < 4; ++i)
        wla_scenario((i & 1) != 0, (i & 2) != 0);
    puts("Wayland queued arguments: valid/destroyed duplicate objects and live/discarded receivers "
         "retire references");
}

static void wlf_done(void *data, struct wl_callback *callback, uint32_t serial)
{
    (void)serial;
    *(bool *)data = true;
    wl_callback_destroy(callback);
}
static const struct wl_callback_listener wlf_listener = {wlf_done};
static void *wlf_foreign(void *data)
{
    struct gb_wayland *c = data;
    CHECK(gb_wayland_begin(c, 1) == -EXDEV);
    CHECK(gb_wayland_finish(c) == -EXDEV);
    CHECK(gb_wayland_stop(c) == -EXDEV);
    CHECK(gb_wayland_destroy(&c) == -EXDEV && c == data);
    return nullptr;
}
static void wlf_poll_events(struct gb_reactor *reactor, uint64_t end)
{
    struct gb_io_event events[16];
    size_t count;
    CHECK(gb_reactor_poll(reactor, events, 16, end, &count) == 0);
    for (size_t i = 0; i < count; ++i)
        CHECK(gb_event_dispatch(&events[i]) == 0);
}
static void run_wayland_fault_test(void)
{
    /* A missing cancel_read can block inside libwayland itself. The process
     * alarm bounds that fault independently of the reactor's own deadlines. */
    alarm(10);
    int pair[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) == 0);
    struct wl_display *server = wl_display_create();
    CHECK(server);
    CHECK(wl_client_create(server, pair[1]));
    struct wl_display *display = wl_display_connect_to_fd(pair[0]);
    CHECK(display);
    struct gb_reactor *reactor;
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(gb_reactor_create(&reactor, &config, &diagnostic) == 0);
    struct gb_wayland *c;
    wl_reject_allocation = true;
    CHECK(gb_wayland_attach(&c, reactor, 1, display, 65536) == -ENOMEM && !c);
    CHECK(fcntl(wl_display_get_fd(display), F_GETFD) >= 0);
    wl_reject_source = true;
    CHECK(gb_wayland_attach(&c, reactor, 1, display, 65536) == -ENOMEM && !c);
    CHECK(fcntl(wl_display_get_fd(display), F_GETFD) >= 0);
    CHECK(gb_wayland_attach(&c, reactor, 1, display, 65536) == 0);
    pthread_t thread;
    CHECK(pthread_create(&thread, nullptr, wlf_foreign, c) == 0 &&
          pthread_join(thread, nullptr) == 0);
    bool complete = false;
    struct wl_callback *callback = wl_display_sync(display);
    CHECK(callback && wl_callback_add_listener(callback, &wlf_listener, &complete) == 0);
    wl_reject_watch = true;
    CHECK(gb_wayland_begin(c, 1) == -ENOMEM);
    struct gb_wayland_stats stats;
    CHECK(gb_wayland_get_stats(c, &stats) == 0 && stats.prepared == 1 && stats.cancelled == 1 &&
          !stats.reading);
    uint64_t end = test_deadline();
    while (!complete) {
        CHECK(test_now() < end);
        int result = gb_wayland_begin(c, 1);
        CHECK(result >= 0);
        CHECK(wl_event_loop_dispatch(wl_display_get_event_loop(server), 0) == 0);
        wl_display_flush_clients(server);
        wlf_poll_events(reactor, result ? 0 : test_now() + 1'000'000);
        CHECK(gb_wayland_finish(c) == 0);
    }
    CHECK(gb_wayland_begin(c, 1) == 0);
    wl_reject_cancel = true;
    CHECK(gb_wayland_stop(c) == -ENOMEM);
    CHECK(gb_wayland_destroy(&c) == -EBUSY);
    CHECK(gb_wayland_get_stats(c, &stats) == 0 && stats.prepared == stats.read + stats.cancelled);
    CHECK(gb_wayland_stop(c) == 0);
    while (gb_wayland_destroy(&c) == -EBUSY) {
        CHECK(test_now() < end);
        wlf_poll_events(reactor, end);
    }
    CHECK(!c && gb_reactor_destroy(&reactor) == 0);
    wl_display_destroy_clients(server);
    wl_display_destroy(server);
    alarm(0);
    puts("Wayland failures: attach ownership, failed watch preparation, retryable cancellation and "
         "thread ownership passed");
}

struct origin {
    unsigned refs, binding;
};
struct observed {
    struct origin *origin;
    uint64_t seat, surface;
    uint32_t code, state, sym, mods, consumed, base, flags, bytes;
    bool synthetic;
    char text[92];
};
struct session {
    struct gb_reactor *reactor;
    struct gb_keyboards *keys;
    struct gb_epoch_allocator epochs;
    struct gb_keyboard_limits limits;
    struct origin *current;
    struct observed last;
    uint64_t events, digest;
};
static void take(void *owner)
{
    ++((struct origin *)owner)->refs;
}
static void drop(void *owner)
{
    struct origin *o = owner;
    CHECK(o->refs);
    --o->refs;
}
static struct gb_pointer_snapshot snapshot(struct origin *origin)
{
    return (struct gb_pointer_snapshot){origin, take, drop};
}
static int refresh(void *owner, const struct gb_key_event *original,
                   struct gb_pointer_snapshot *out)
{
    struct session *s = owner;
    if (!s->current || ((struct origin *)original->snapshot.owner)->binding != s->current->binding)
        return 0;
    *out = snapshot(s->current);
    return 1;
}
static int record(void *owner, const struct gb_key_event *e, const struct gb_key_result *r)
{
    struct session *s = owner;
    s->last = (struct observed){e->snapshot.owner, e->seat,      e->surface,  e->code, e->state,
                                r->keysym,         r->modifiers, r->consumed, r->base, r->flags,
                                r->text.length,    e->synthetic, {}};
    CHECK(r->status == 0 && r->text.length <= sizeof(s->last.text));
    if (r->text.length)
        memcpy(s->last.text, r->text.data, r->text.length);
    s->digest = (s->digest * 31 + e->code) * 31 + r->keysym;
    s->digest = ((s->digest * 31 + e->state) * 31 + r->modifiers) * 31 + r->consumed;
    s->digest = (s->digest * 31 + r->base) * 31 + r->flags;
    for (uint32_t i = 0; i < r->text.length; ++i)
        s->digest = s->digest * 31 + r->text.data[i];
    ++s->events;
    return 1;
}
static void open_session(struct session *s, const char *program, uint32_t batch, uint32_t output,
                         size_t metadata)
{
    struct gb_ring_config ring = gb_ring_default_config();
    struct gb_ring_diagnostic why;
    CHECK(!gb_reactor_create(&s->reactor, &ring, &why));
    gb_epoch_init(&s->epochs, 10);
    struct gb_keyboard_limits limits = {metadata,   128u << 20, 512u << 20,
                                        5000000000, output,     batch};
    uint64_t footprint;
    CHECK(!gb_address_space_current(&footprint));
    if (footprint > limits.address_bytes) {
        /* Instrumented workers reserve shadow memory before entering main. */
        limits.address_bytes = footprint + (UINT64_C(512) << 20);
        limits.total_address_bytes = 4 * limits.address_bytes;
    }
    s->limits = limits;
    CHECK(!gb_keyboards_create(&s->keys, s->reactor, &s->epochs, program, &limits, record, s));
}
static struct gb_key_device *device(struct session *s, unsigned seat,
                                    const struct keyboard_layout *layout)
{
    struct gb_key_device *d;
    CHECK(!gb_key_device_create(s->keys, seat, refresh, s, &d));
    int fd = fcntl(layout->fd, F_DUPFD_CLOEXEC, 0);
    CHECK(fd >= 0);
    gb_key_device_map(d, fd, layout->extent);
    gb_key_device_focus(d, 100 + seat);
    return d;
}
static void key(struct gb_key_device *d, struct origin *o, uint32_t code, uint32_t state)
{
    static uint32_t serial;
    struct gb_pointer_snapshot snap = snapshot(o);
    CHECK(!gb_key_device_event(d, &snap, code, state, serial, serial, test_now()));
    ++serial;
}
static void drive(struct session *s, uint64_t events, bool closing)
{
    uint64_t end = test_deadline();
    for (;;) {
        CHECK(test_now() < end);
        int work = gb_keyboards_progress(s->keys, 64);
        CHECK(work >= 0);
        if (closing ? gb_keyboards_empty(s->keys) : s->events == events)
            return;
        CHECK(closing || s->events < events);
        struct gb_io_event cqe[32];
        size_t n;
        CHECK(!gb_reactor_poll(s->reactor, cqe, 32, work ? 0 : gb_keyboards_deadline(s->keys, end),
                               &n));
        for (size_t i = 0; i < n; ++i)
            CHECK(!gb_event_dispatch(&cqe[i]));
    }
}
static void close_session(struct session *s)
{
    drive(s, 0, true);
    CHECK(!gb_keyboards_destroy(&s->keys) && !gb_reactor_destroy(&s->reactor));
}
static void check_event(struct session *s, unsigned seat, struct origin *o, const char *text)
{
    CHECK(s->last.seat == seat && s->last.origin == o && s->last.bytes == strlen(text) &&
          !memcmp(s->last.text, text, s->last.bytes));
}
static void translation(const struct keyboard_layout *layout)
{
    struct gb_keymap *m;
    CHECK(!gb_keymap_create(&m, "en_US.UTF-8", 92) && gb_keymap_has_compose(m));
    CHECK(!gb_keymap_install(m, layout->fd, layout->extent));
    struct gb_key_input in = {
        .focus = 1, .state = GB_KEY_PRESS, .code = KEY_A, .depressed = layout->shift};
    struct gb_key_result r;
    CHECK(!gb_keymap_translate(m, &in, &r) && r.keysym == 'A' && r.base == 'a' &&
          r.modifiers == GB_KEY_SHIFT && r.consumed == GB_KEY_SHIFT &&
          (r.flags & GB_KEY_REPEATABLE));
    CHECK(gb_keymap_install(m, layout->fd, layout->extent + 1) == -EINVAL);
    in.depressed = layout->ctrl;
    CHECK(!gb_keymap_translate(m, &in, &r) && r.modifiers == GB_KEY_CTRL && !r.consumed);
    in.depressed = 0;
    in.code = KEY_APOSTROPHE;
    CHECK(!gb_keymap_translate(m, &in, &r) && (r.flags & GB_KEY_COMPOSING) && !r.text.length);
    in.state = GB_KEY_RELEASE;
    CHECK(!gb_keymap_translate(m, &in, &r) && (r.flags & GB_KEY_COMPOSING));
    in.state = GB_KEY_PRESS;
    in.code = KEY_E;
    CHECK(!gb_keymap_translate(m, &in, &r) && r.text.length == 2 && !memcmp(r.text.data, "é", 2));
    in.code = KEY_APOSTROPHE;
    CHECK(!gb_keymap_translate(m, &in, &r));
    in.focus = 2;
    in.code = KEY_E;
    CHECK(!gb_keymap_translate(m, &in, &r) && r.text.length == 1 && *r.text.data == 'e');
    in.code = UINT32_MAX;
    CHECK(gb_keymap_translate(m, &in, &r) == -ERANGE);
    struct keyboard_layout groups = keyboard_layout_create("us,de", nullptr);
    CHECK(!gb_keymap_install(m, groups.fd, groups.extent));
    in = (struct gb_key_input){.focus = 3, .code = KEY_Y, .group = 1, .state = GB_KEY_PRESS};
    CHECK(!gb_keymap_translate(m, &in, &r) && r.base == 'z' && r.keysym == 'z');
    in.code = KEY_Q;
    xkb_mod_index_t level3 = xkb_keymap_mod_get_index(groups.keymap, "Mod5");
    CHECK(level3 < 32);
    in.depressed = 1u << level3;
    CHECK(!gb_keymap_translate(m, &in, &r) && r.text.length == 1 && r.text.data[0] == '@');
    keyboard_layout_close(&groups);
    gb_keymap_destroy(&m);
}
static void exercise(const char *program, const struct keyboard_layout *us,
                     const struct keyboard_layout *intl)
{
    struct session s = {};
    open_session(&s, program, 64, 148, 4u << 20);
    struct gb_key_device *a = device(&s, 1, intl), *b = device(&s, 2, us);
    struct origin original = {.binding = 1}, newer = {.binding = 1}, other = {.binding = 2};
    s.current = &original;
    key(a, &original, KEY_APOSTROPHE, GB_KEY_PRESS);
    drive(&s, 1, false);
    CHECK(s.last.flags & GB_KEY_COMPOSING);
    key(b, &other, KEY_E, GB_KEY_PRESS);
    drive(&s, 2, false);
    check_event(&s, 2, &other, "e");
    key(a, &original, KEY_E, GB_KEY_PRESS);
    drive(&s, 3, false);
    check_event(&s, 1, &original, "é");
    key(a, &original, KEY_APOSTROPHE, GB_KEY_PRESS);
    key(a, &original, KEY_A, GB_KEY_PRESS);
    key(a, &original, KEY_B, GB_KEY_PRESS);
    drive(&s, 6, false);
    uint64_t start = s.events;
    key(a, &original, KEY_APOSTROPHE, GB_KEY_PRESS);
    key(a, &original, KEY_A, GB_KEY_PRESS);
    drive(&s, start + 2, false);
    CHECK(s.last.bytes == 80);
    for (unsigned i = 0; i < 80; ++i)
        CHECK(s.last.text[i] == 'x');
    key(a, &original, KEY_APOSTROPHE, GB_KEY_PRESS);
    key(a, &original, KEY_C, GB_KEY_PRESS); /* Per-key text budget exceeded. */
    key(a, &original, KEY_D, GB_KEY_PRESS);
    drive(&s, start + 4, false);
    check_event(&s, 1, &original, "d");
    key(a, &original, KEY_E, GB_KEY_PRESS);
    CHECK(gb_keyboards_progress(s.keys, 16) > 0); /* Commits the mapper request. */
    gb_key_device_focus(a, 300);
    key(a, &newer, KEY_F, GB_KEY_PRESS);
    drive(&s, start + 5, false);
    check_event(&s, 1, &newer, "f");
    CHECK(s.last.surface == 300);
    key(a, &newer, KEY_G, GB_KEY_PRESS);
    CHECK(gb_keyboards_progress(s.keys, 16) > 0);
    gb_key_device_map(a, dup(us->fd), us->extent);
    key(a, &newer, KEY_APOSTROPHE, GB_KEY_PRESS);
    drive(&s, start + 6, false);
    check_event(&s, 1, &newer, "'");
    /* A rejected map invalidates its old epoch. Another seat stays available. */
    gb_key_device_map(a, dup(us->fd), us->extent + 1);
    key(a, &newer, KEY_E, GB_KEY_PRESS);
    key(b, &other, KEY_APOSTROPHE, GB_KEY_PRESS);
    drive(&s, start + 7, false);
    check_event(&s, 2, &other, "'");
    gb_key_device_map(a, dup(intl->fd), intl->extent);
    key(a, &newer, KEY_S, GB_KEY_PRESS);
    key(a, &newer, KEY_S, GB_KEY_REPEAT);
    key(a, &newer, KEY_S, GB_KEY_RELEASE);
    drive(&s, start + 10, false);
    CHECK(!s.last.synthetic && s.last.state == GB_KEY_RELEASE);
    s.current = &newer;
    gb_key_device_repeat(a, 20, 20);
    key(a, &original, KEY_S, GB_KEY_PRESS);
    drive(&s, start + 11, false);
    gb_key_device_modifiers(a, intl->shift, 0, 0, 0);
    drive(&s, start + 12, false);
    check_event(&s, 1, &newer, "S");
    CHECK(s.last.synthetic && s.last.state == GB_KEY_REPEAT && s.last.mods == GB_KEY_SHIFT);
    key(a, &original, KEY_S, GB_KEY_RELEASE);
    drive(&s, start + 13, false);
    CHECK(gb_keyboards_deadline(s.keys, UINT64_MAX) == UINT64_MAX);
    gb_key_device_repeat(a, 100, 0);
    s.current = &other;
    key(a, &original, KEY_N, GB_KEY_PRESS);
    drive(&s, start + 14, false);
    CHECK(gb_keyboards_progress(s.keys, 16) >= 0 &&
          gb_keyboards_deadline(s.keys, UINT64_MAX) == UINT64_MAX);
    key(a, &original, KEY_E, GB_KEY_PRESS);
    CHECK(gb_keyboards_progress(s.keys, 16) > 0);
    gb_key_device_remove(&a);
    gb_key_device_remove(&b);
    close_session(&s);
    CHECK(!original.refs && !newer.refs && !other.refs && s.events == start + 14);
}
#include "keyboard_cost.h"
/* Capture the actual pidfd from this seat's first successful mapper spawn.
 * The supervisor retains its own reference for waiting and reaping. */
static thread_local const char *mapper_to_pin;
static thread_local int pinned_mapper = -1;
int __real_pidfd_spawn(int *fd, const char *path, const posix_spawn_file_actions_t *actions,
                       const posix_spawnattr_t *attrs, char *const argv[], char *const envp[]);
int __wrap_pidfd_spawn(int *fd, const char *path, const posix_spawn_file_actions_t *actions,
                       const posix_spawnattr_t *attrs, char *const argv[], char *const envp[]);
int __wrap_pidfd_spawn(int *fd, const char *path, const posix_spawn_file_actions_t *actions,
                       const posix_spawnattr_t *attrs, char *const argv[], char *const envp[])
{
    int r = __real_pidfd_spawn(fd, path, actions, attrs, argv, envp);
    if (!r && mapper_to_pin && !strcmp(mapper_to_pin, path)) {
        CHECK(pinned_mapper < 0);
        pinned_mapper = fcntl(*fd, F_DUPFD_CLOEXEC, 0);
        CHECK(pinned_mapper >= 0);
        mapper_to_pin = nullptr;
    }
    return r;
}
static void stopped_seat(const char *program, const struct keyboard_layout *layout)
{
    struct session s = {};
    mapper_to_pin = program;
    open_session(&s, program, 16, 256, 4u << 20);
    struct origin left = {.binding = 1}, right = {.binding = 2};
    struct gb_key_device *a = device(&s, 1, layout);
    key(a, &left, KEY_A, GB_KEY_PRESS);
    drive(&s, 1, false);
    int pidfd = pinned_mapper;
    pinned_mapper = -1;
    CHECK(pidfd >= 0 && !pidfd_send_signal(pidfd, SIGSTOP, nullptr, 0));
    siginfo_t info;
    CHECK(!waitid(P_PIDFD, (id_t)pidfd, &info, WSTOPPED | WNOWAIT) && info.si_code == CLD_STOPPED);
    key(a, &left, KEY_C, GB_KEY_PRESS);
    CHECK(gb_keyboards_progress(s.keys, 16) > 0);
    struct gb_key_device *b = device(&s, 2, layout);
    key(b, &right, KEY_Z, GB_KEY_PRESS);
    drive(&s, 2, false);
    check_event(&s, 2, &right, "z");
    gb_key_device_remove(&a);
    key(b, &right, KEY_Y, GB_KEY_PRESS);
    drive(&s, 3, false);
    check_event(&s, 2, &right, "y");
    gb_key_device_remove(&b);
    close_session(&s);
    CHECK(!left.refs && !right.refs && !close(pidfd));
}
static void reload_limits(const char *program, const struct keyboard_layout *intl)
{
    struct session s = {};
    open_session(&s, program, 16, 256, 4u << 20);
    struct origin old = {.binding = 1}, next = {.binding = 2};
    s.current = &old;
    struct gb_key_device *d = device(&s, 1, intl);
    key(d, &old, KEY_APOSTROPHE, GB_KEY_PRESS);
    drive(&s, 1, false);
    CHECK(s.last.flags & GB_KEY_COMPOSING);
    struct gb_keyboard_change plan;
    struct gb_keyboard_limits limits = s.limits;
    limits.metadata_bytes = 64;
    CHECK(gb_keyboards_prepare_limits(s.keys, &limits, &plan) == -ENOSPC);
    limits = s.limits;
    limits.batch_keys = 8;
    limits.output_bytes = 512;
    CHECK(!gb_keyboards_prepare_limits(s.keys, &limits, &plan) && plan.new_worker_policy);
    gb_keyboards_commit_limits(s.keys, &plan);
    key(d, &old, KEY_E, GB_KEY_PRESS);
    drive(&s, 2, false);
    check_event(&s, 1, &old, "é");
    gb_key_device_focus(d, 101);
    s.current = &next;
    key(d, &next, KEY_Z, GB_KEY_PRESS);
    drive(&s, 3, false);
    check_event(&s, 1, &next, "z");
    gb_key_device_remove(&d);
    close_session(&s);
    CHECK(!old.refs && !next.refs);
}
static void queue_pressure(const char *program, const struct keyboard_layout *intl)
{
    struct session s = {};
    open_session(&s, program, 16, 256, 16384);
    struct origin o = {.binding = 1};
    s.current = &o;
    struct gb_key_device *d = device(&s, 1, intl);
    key(d, &o, KEY_A, GB_KEY_PRESS);
    drive(&s, 1, false);
    gb_key_device_repeat(d, 2, 10000);
    struct gb_pointer_snapshot snap = snapshot(&o);
    uint32_t accepted = 0;
    int r;
    while (
        !(r = gb_key_device_event(d, &snap, KEY_B, GB_KEY_PRESS, accepted, accepted, test_now())))
        CHECK(++accepted < 512);
    CHECK(accepted > 8 && r == -ENOSPC);
    drive(&s, 1u + accepted, false);
    check_event(&s, 1, &o, "b");
    CHECK(gb_keyboards_deadline(s.keys, UINT64_MAX) == UINT64_MAX);
    gb_key_device_repeat(d, 0, 0);
    key(d, &o, KEY_APOSTROPHE, GB_KEY_PRESS);
    drive(&s, 2u + accepted, false);
    CHECK(s.last.flags & GB_KEY_COMPOSING);
    CHECK(!gb_key_device_event(d, nullptr, KEY_A, GB_KEY_PRESS, 0, 0, test_now()));
    key(d, &o, KEY_E, GB_KEY_PRESS);
    drive(&s, 3u + accepted, false);
    check_event(&s, 1, &o, "e");
    gb_key_device_remove(&d);
    close_session(&s);
    CHECK(!o.refs);
}
static void run_keyboard_service_test(void)
{
    char kb_prog[PATH_MAX];
    gb_test_build_path(kb_prog, sizeof(kb_prog), "libexec/gaybar-keyboard");
    char file[] = "/tmp/gaybar-test-compose.XXXXXX";
    int fd = mkstemp(file);
    CHECK(fd >= 0);
    FILE *f = fdopen(fd, "w");
    CHECK(f && fputs("<dead_acute> <e> : \"é\"\n<dead_acute> <a> : \"", f) >= 0);
    for (unsigned i = 0; i < 80; ++i)
        CHECK(fputc('x', f) == 'x');
    CHECK(fputs("\"\n<dead_acute> <c> : \"", f) >= 0);
    for (unsigned i = 0; i < 100; ++i)
        CHECK(fputc('y', f) == 'y');
    CHECK(fputs("\"\n", f) >= 0 && !fclose(f) && !setenv("XCOMPOSEFILE", file, 1));
    struct keyboard_layout us = keyboard_layout_create("us", nullptr),
                           intl = keyboard_layout_create("us", "intl");
    translation(&intl);
    exercise(kb_prog, &us, &intl);
    stopped_seat(kb_prog, &us);
    reload_limits(kb_prog, &intl);
    queue_pressure(kb_prog, &intl);
    keyboard_layout_close(&us);
    keyboard_layout_close(&intl);
    CHECK(!unlink(file));
    puts("keyboard: independent seats, owned focus and map replacement, paged compose, per-key "
         "quota recovery, repeat scheduling and teardown passed");
}

/* Mock dashboard action hooks so app/input.c runs fast in-process while real
 * app/dashboard.o remains linked for seat-scope and GWP1 verification below. */
struct captured_action {
    char name[32];
    double x, y, nx, ny, width, height;
    uint64_t columns, rows, serial;
    char text[64];
    bool has_x, has_y, has_nx, has_ny, has_w, has_h, has_cols, has_rows, has_text, has_serial;
};
static struct captured_action captured_actions[32];

static struct gb_declarations *style_compile(const char *text)
{
    int fd;
    struct gb_schema_error error;
    int r = gb_declarations_prepare_file(
        &fd, (struct gb_bytes){(const uint8_t *)text, (uint32_t)strlen(text)}, 1 << 28, &error);
    if (r)
        fprintf(stderr, "%d at %u: %s\n%.350s\n", r, error.start, error.message, text);
    CHECK(!r);
    struct gb_declarations *d;
    CHECK(gb_declarations_map_trusted(&d, fd, 1 << 28) == 0 && close(fd) == 0);
    return d;
}
static uint32_t captured_action_count;
static void (*mock_action_notify)(void *, uint64_t);
static void *mock_action_owner;
static uint64_t mock_next_op;

static int mock_observe_actions(struct gb_dashboard *d, void (*cb)(void *, uint64_t), void *owner)
{
    (void)d;
    mock_action_notify = cb;
    mock_action_owner = owner;
    return 0;
}
static void extract_arg_f64(const struct gb_config *cfg, const char *key, double *out, bool *has)
{
    uint32_t child;
    struct gb_config_value v;
    if (!gb_config_find(cfg, 0, (struct gb_bytes){(const uint8_t *)key, (uint32_t)strlen(key)},
                        &child) &&
        !gb_config_get(cfg, child, &v) && v.kind == GB_CONFIG_F64) {
        memcpy(out, &v.bits, sizeof(*out));
        *has = true;
    }
}
static void extract_arg_u64(const struct gb_config *cfg, const char *key, uint64_t *out, bool *has)
{
    uint32_t child;
    struct gb_config_value v;
    if (!gb_config_find(cfg, 0, (struct gb_bytes){(const uint8_t *)key, (uint32_t)strlen(key)},
                        &child) &&
        !gb_config_get(cfg, child, &v) && v.kind == GB_CONFIG_U64) {
        *out = v.bits;
        *has = true;
    }
}
static void extract_arg_str(const struct gb_config *cfg, const char *key, char *buf, size_t cap,
                            bool *has)
{
    uint32_t child;
    struct gb_config_value v;
    if (!gb_config_find(cfg, 0, (struct gb_bytes){(const uint8_t *)key, (uint32_t)strlen(key)},
                        &child) &&
        !gb_config_get(cfg, child, &v) && v.kind == GB_CONFIG_STRING && v.text.length < cap) {
        memcpy(buf, v.text.data, v.text.length);
        buf[v.text.length] = '\0';
        *has = true;
    }
}
static int mock_action_submit(struct gb_dashboard *d, const struct gb_view_snapshot *s,
                              uint64_t node, uint32_t action, const struct gb_action *image,
                              struct gb_scope_action *out)
{
    (void)d;
    (void)s;
    (void)node;
    (void)action;
    CHECK(image && captured_action_count < 32);
    struct captured_action *ca = &captured_actions[captured_action_count++];
    memset(ca, 0, sizeof(*ca));
    size_t nlen =
        image->name.length < sizeof(ca->name) - 1 ? image->name.length : sizeof(ca->name) - 1;
    memcpy(ca->name, image->name.data, nlen);
    ca->name[nlen] = '\0';
    extract_arg_f64(&image->arguments, "x", &ca->x, &ca->has_x);
    extract_arg_f64(&image->arguments, "y", &ca->y, &ca->has_y);
    extract_arg_f64(&image->arguments, "nx", &ca->nx, &ca->has_nx);
    extract_arg_f64(&image->arguments, "ny", &ca->ny, &ca->has_ny);
    extract_arg_f64(&image->arguments, "w", &ca->width, &ca->has_w);
    extract_arg_f64(&image->arguments, "h", &ca->height, &ca->has_h);
    extract_arg_u64(&image->arguments, "cols", &ca->columns, &ca->has_cols);
    extract_arg_u64(&image->arguments, "rows", &ca->rows, &ca->has_rows);
    extract_arg_u64(&image->arguments, "serial", &ca->serial, &ca->has_serial);
    extract_arg_str(&image->arguments, "text", ca->text, sizeof(ca->text), &ca->has_text);
    *out = (struct gb_scope_action){.handle = {.epoch = 77, .operation = ++mock_next_op}};
    return 0;
}
static uint64_t mock_retired_up_to;
static int mock_action_next(struct gb_dashboard *d, uint64_t instance, struct gb_action_handle *h,
                            struct gb_action_result *res)
{
    (void)d;
    (void)instance;
    if (mock_retired_up_to >= mock_next_op)
        return 0;
    *h = (struct gb_action_handle){.epoch = 77, .operation = ++mock_retired_up_to};
    *res = (struct gb_action_result){.outcome = GB_ACTION_SUCCEEDED, .status = 0};
    return 1;
}
static int mock_action_release(struct gb_scope_action *lease)
{
    *lease = (struct gb_scope_action){};
    return 0;
}

int __real_gb_dashboard_observe_actions(struct gb_dashboard *d, void (*cb)(void *, uint64_t),
                                        void *owner);
int __wrap_gb_dashboard_observe_actions(struct gb_dashboard *d, void (*cb)(void *, uint64_t),
                                        void *owner);
int __wrap_gb_dashboard_observe_actions(struct gb_dashboard *d, void (*cb)(void *, uint64_t),
                                        void *owner)
{
    if (w2_mock_actions_enabled)
        return mock_observe_actions(d, cb, owner);
    return __real_gb_dashboard_observe_actions(d, cb, owner);
}
int __real_gb_dashboard_action_submit(struct gb_dashboard *d, const struct gb_view_snapshot *s,
                                      uint64_t node, uint32_t action, const struct gb_action *image,
                                      struct gb_scope_action *out);
int __wrap_gb_dashboard_action_submit(struct gb_dashboard *d, const struct gb_view_snapshot *s,
                                      uint64_t node, uint32_t action, const struct gb_action *image,
                                      struct gb_scope_action *out);
int __wrap_gb_dashboard_action_submit(struct gb_dashboard *d, const struct gb_view_snapshot *s,
                                      uint64_t node, uint32_t action, const struct gb_action *image,
                                      struct gb_scope_action *out)
{
    if (w2_mock_actions_enabled)
        return mock_action_submit(d, s, node, action, image, out);
    return __real_gb_dashboard_action_submit(d, s, node, action, image, out);
}
int __real_gb_dashboard_action_next(struct gb_dashboard *d, uint64_t instance,
                                    struct gb_action_handle *h, struct gb_action_result *res);
int __wrap_gb_dashboard_action_next(struct gb_dashboard *d, uint64_t instance,
                                    struct gb_action_handle *h, struct gb_action_result *res);
int __wrap_gb_dashboard_action_next(struct gb_dashboard *d, uint64_t instance,
                                    struct gb_action_handle *h, struct gb_action_result *res)
{
    if (w2_mock_actions_enabled)
        return mock_action_next(d, instance, h, res);
    return __real_gb_dashboard_action_next(d, instance, h, res);
}
int __real_gb_scopes_action_release(struct gb_scope_action *lease);
int __wrap_gb_scopes_action_release(struct gb_scope_action *lease);
int __wrap_gb_scopes_action_release(struct gb_scope_action *lease)
{
    if (w2_mock_actions_enabled)
        return mock_action_release(lease);
    return __real_gb_scopes_action_release(lease);
}

static int pump_input(struct gb_input *inp)
{
    if (mock_retired_up_to < mock_next_op && mock_action_notify)
        mock_action_notify(mock_action_owner, 76);
    int r = gb_input_progress(inp, 64);
    if (r >= 0 && mock_retired_up_to < mock_next_op && mock_action_notify) {
        mock_action_notify(mock_action_owner, 76);
        r = gb_input_progress(inp, 64);
    }
    return r;
}

/* ---- Subpixel transform bijection check ----------------------------------- */
static void test_subpixel_transforms(void)
{
    struct gb_output_info o = {.subpixel = WL_OUTPUT_SUBPIXEL_UNKNOWN,
                               .transform = WL_OUTPUT_TRANSFORM_90};
    CHECK(gb_output_effective_subpixel(&o) == GB_SUBPIXEL_UNKNOWN);
    o.subpixel = WL_OUTPUT_SUBPIXEL_NONE;
    CHECK(gb_output_effective_subpixel(&o) == GB_SUBPIXEL_NONE);

    o.subpixel = WL_OUTPUT_SUBPIXEL_HORIZONTAL_RGB;
    o.transform = WL_OUTPUT_TRANSFORM_NORMAL;
    CHECK(gb_output_effective_subpixel(&o) == GB_SUBPIXEL_HORIZONTAL_RGB);
    o.transform = WL_OUTPUT_TRANSFORM_90;
    CHECK(gb_output_effective_subpixel(&o) == GB_SUBPIXEL_VERTICAL_BGR);
    o.transform = WL_OUTPUT_TRANSFORM_180;
    CHECK(gb_output_effective_subpixel(&o) == GB_SUBPIXEL_HORIZONTAL_BGR);
    o.transform = WL_OUTPUT_TRANSFORM_270;
    CHECK(gb_output_effective_subpixel(&o) == GB_SUBPIXEL_VERTICAL_RGB);
    o.transform = WL_OUTPUT_TRANSFORM_FLIPPED;
    CHECK(gb_output_effective_subpixel(&o) == GB_SUBPIXEL_HORIZONTAL_BGR);
    o.transform = WL_OUTPUT_TRANSFORM_FLIPPED_90;
    CHECK(gb_output_effective_subpixel(&o) == GB_SUBPIXEL_VERTICAL_RGB);
    o.transform = WL_OUTPUT_TRANSFORM_FLIPPED_180;
    CHECK(gb_output_effective_subpixel(&o) == GB_SUBPIXEL_HORIZONTAL_RGB);
    o.transform = WL_OUTPUT_TRANSFORM_FLIPPED_270;
    CHECK(gb_output_effective_subpixel(&o) == GB_SUBPIXEL_VERTICAL_BGR);
}

/* ---- In-process Wayland compositor fixture for Wave-2 shell/input --------- */
struct srv_rect {
    int32_t x, y, width, height;
};
struct srv_region {
    struct srv_rect rects[128];
    uint32_t count;
};
struct srv_surface {
    struct wl_resource *res, *layer, *viewport, *fractional, *frame, *pres_fb;
    struct wl_resource *xdg_surface, *xdg_popup, *buffer, *bg_effect;
    int32_t width, height, exclusive_zone, margins[4];
    int32_t vp_dst_w, vp_dst_h, anchor_x, anchor_y, anchor_w, anchor_h;
    wl_fixed_t vp_src_w, vp_src_h;
    uint32_t anchors, exclusive_edge, serial, ack, commits, grab_serial;
    uint32_t pending_kb_mode, committed_kb_mode, root_kb_at_grab;
    struct srv_surface *layer_parent;
    uint32_t repos_count, repos_token;
    uint32_t opaque_region_requests, input_region_requests, blur_region_requests;
    struct srv_region committed_region, pending_region;
    struct srv_region committed_opaque, pending_opaque;
    struct srv_region committed_blur, pending_blur;
    bool has_committed_region, has_pending_region, has_committed_opaque, has_pending_opaque;
    bool has_committed_blur, has_pending_blur, bg_effect_destroy_pending;
    uint32_t pending_lenses, committed_lenses, live_updates, live_hover, live_flags;
    bool configured_sent, is_popup;
};
struct srv_state {
    struct wl_display *display;
    struct wl_client *client;
    struct wl_resource *output, *xdg_output, *seat, *pointer, *keyboard, *touch, *ime;
    struct wl_resource *pointer_cursor, *tool_cursor;
    struct wl_resource *tablet_seat, *tablet_dev, *tablet_tool, *tablet_pad;
    struct wl_resource *pad_group, *pad_ring, *pad_strip;
    struct wl_resource *data_device, *selection_source, *active_offer;
    uint32_t pointer_shape, tool_shape, pointer_shape_count, tool_shape_count;
    int offer_receive_fd;
    char offer_receive_mime[64];
    struct srv_surface surfaces[8];
    uint32_t live_adds;
    uint32_t surface_count;
    int32_t subpixel, transform;
    uint32_t configure_w, configure_h;
};
static struct srv_state W;

static void srv_destroy_res(struct wl_client *c, struct wl_resource *r)
{
    (void)c;
    wl_resource_destroy(r);
}
static void srv_region_add(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y,
                           int32_t w, int32_t h)
{
    (void)c;
    struct srv_region *reg = wl_resource_get_user_data(r);
    CHECK(reg && reg->count < 128);
    reg->rects[reg->count++] = (struct srv_rect){x, y, w, h};
}
static void srv_region_sub(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y,
                           int32_t w, int32_t h)
{
    (void)c;
    (void)r;
    (void)x;
    (void)y;
    (void)w;
    (void)h;
}
static void srv_region_free(struct wl_resource *r)
{
    free(wl_resource_get_user_data(r));
}
static const struct wl_region_interface srv_region_impl = {srv_destroy_res, srv_region_add,
                                                           srv_region_sub};
static void srv_create_region(struct wl_client *c, struct wl_resource *r, uint32_t id)
{
    (void)r;
    struct srv_region *reg = calloc(1, sizeof(*reg));
    CHECK(reg);
    struct wl_resource *res = wl_resource_create(c, &wl_region_interface, 1, id);
    CHECK(res);
    wl_resource_set_implementation(res, &srv_region_impl, reg, srv_region_free);
}
static void srv_surf_attach(struct wl_client *c, struct wl_resource *r, struct wl_resource *buf,
                            int32_t x, int32_t y)
{
    (void)c;
    (void)x;
    (void)y;
    struct srv_surface *s = wl_resource_get_user_data(r);
    s->buffer = buf;
}
static void srv_surf_damage(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y,
                            int32_t w, int32_t h)
{
    (void)c;
    (void)r;
    (void)x;
    (void)y;
    (void)w;
    (void)h;
}
static void srv_surf_frame(struct wl_client *c, struct wl_resource *r, uint32_t id)
{
    struct srv_surface *s = wl_resource_get_user_data(r);
    s->frame = wl_resource_create(c, &wl_callback_interface, 1, id);
    CHECK(s->frame);
}
static void srv_surf_opaque(struct wl_client *c, struct wl_resource *r, struct wl_resource *reg)
{
    (void)c;
    struct srv_surface *s = wl_resource_get_user_data(r);
    ++s->opaque_region_requests;
    if (!reg) {
        s->has_pending_opaque = false;
        memset(&s->pending_opaque, 0, sizeof(s->pending_opaque));
    } else {
        struct srv_region *sr = wl_resource_get_user_data(reg);
        CHECK(sr);
        s->pending_opaque = *sr;
        s->has_pending_opaque = true;
    }
}
static void srv_surf_input_reg(struct wl_client *c, struct wl_resource *r, struct wl_resource *reg)
{
    (void)c;
    struct srv_surface *s = wl_resource_get_user_data(r);
    ++s->input_region_requests;
    if (!reg) {
        s->has_pending_region = false;
        memset(&s->pending_region, 0, sizeof(s->pending_region));
    } else {
        struct srv_region *sr = wl_resource_get_user_data(reg);
        CHECK(sr);
        s->pending_region = *sr;
        s->has_pending_region = true;
    }
}
static void srv_surf_transform(struct wl_client *c, struct wl_resource *r, int32_t t)
{
    (void)c;
    (void)r;
    (void)t;
}
static void srv_surf_scale(struct wl_client *c, struct wl_resource *r, int32_t sc)
{
    (void)c;
    (void)r;
    (void)sc;
}
static void srv_surf_offset(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y)
{
    (void)c;
    (void)r;
    (void)x;
    (void)y;
}
static void srv_surf_commit(struct wl_client *c, struct wl_resource *r)
{
    (void)c;
    struct srv_surface *s = wl_resource_get_user_data(r);
    s->committed_region = s->pending_region;
    s->has_committed_region = s->has_pending_region;
    s->committed_opaque = s->pending_opaque;
    s->has_committed_opaque = s->has_pending_opaque;
    if (s->bg_effect_destroy_pending) {
        s->bg_effect_destroy_pending = false;
        s->has_pending_blur = false;
        s->has_committed_blur = false;
        memset(&s->pending_blur, 0, sizeof(s->pending_blur));
        memset(&s->committed_blur, 0, sizeof(s->committed_blur));
    } else {
        s->committed_blur = s->pending_blur;
        s->has_committed_blur = s->has_pending_blur;
    }
    s->committed_lenses = s->pending_lenses;
    s->committed_kb_mode = s->pending_kb_mode;
    ++s->commits;
    if (!s->configured_sent) {
        s->configured_sent = true;
        s->serial = 10 + (uint32_t)(s - W.surfaces);
        wp_fractional_scale_v1_send_preferred_scale(s->fractional, 120);
        if (s->is_popup) {
            xdg_popup_send_configure(s->xdg_popup, 100, 34, s->width ? s->width : 200,
                                     s->height ? s->height : 120);
            xdg_surface_send_configure(s->xdg_surface, s->serial);
        } else {
            zwlr_layer_surface_v1_send_configure(s->layer, s->serial, W.configure_w, W.configure_h);
        }
        return;
    }
    if (s->buffer) {
        if (s->frame) {
            wl_callback_send_done(s->frame, 16);
            wl_resource_destroy(s->frame);
            s->frame = nullptr;
        }
        if (s->pres_fb) {
            wp_presentation_feedback_send_presented(
                s->pres_fb, 0, 123456789u, 500000000u, 16666667u, 0, 42u,
                WP_PRESENTATION_FEEDBACK_KIND_VSYNC | WP_PRESENTATION_FEEDBACK_KIND_HW_CLOCK);
            wl_resource_destroy(s->pres_fb);
            s->pres_fb = nullptr;
        }
        wl_buffer_send_release(s->buffer);
        s->buffer = nullptr;
    }
}
static void srv_surf_destroyed(struct wl_resource *r)
{
    struct srv_surface *s = wl_resource_get_user_data(r);
    s->res = nullptr;
}
static const struct wl_surface_interface srv_surf_impl = {.destroy = srv_destroy_res,
                                                          .attach = srv_surf_attach,
                                                          .damage = srv_surf_damage,
                                                          .frame = srv_surf_frame,
                                                          .set_opaque_region = srv_surf_opaque,
                                                          .set_input_region = srv_surf_input_reg,
                                                          .commit = srv_surf_commit,
                                                          .set_buffer_transform =
                                                              srv_surf_transform,
                                                          .set_buffer_scale = srv_surf_scale,
                                                          .damage_buffer = srv_surf_damage,
                                                          .offset = srv_surf_offset};
static void srv_create_surface(struct wl_client *c, struct wl_resource *r, uint32_t id)
{
    CHECK(W.surface_count < 8);
    struct srv_surface *s = &W.surfaces[W.surface_count++];
    memset(s, 0, sizeof(*s));
    s->res = wl_resource_create(c, &wl_surface_interface, wl_resource_get_version(r), id);
    CHECK(s->res);
    wl_resource_set_implementation(s->res, &srv_surf_impl, s, srv_surf_destroyed);
}
static const struct wl_compositor_interface srv_comp_impl = {.create_surface = srv_create_surface,
                                                             .create_region = srv_create_region,
                                                             .release = srv_destroy_res};
static void bind_comp(struct wl_client *c, void *d, uint32_t v, uint32_t id)
{
    (void)d;
    struct wl_resource *r = wl_resource_create(c, &wl_compositor_interface, (int)v, id);
    wl_resource_set_implementation(r, &srv_comp_impl, nullptr, nullptr);
}
static void srv_vp_src(struct wl_client *c, struct wl_resource *r, wl_fixed_t x, wl_fixed_t y,
                       wl_fixed_t w, wl_fixed_t h)
{
    (void)c;
    (void)x;
    (void)y;
    struct srv_surface *s = wl_resource_get_user_data(r);
    if (s) {
        s->vp_src_w = w;
        s->vp_src_h = h;
    }
}
static void srv_vp_dst(struct wl_client *c, struct wl_resource *r, int32_t w, int32_t h)
{
    (void)c;
    struct srv_surface *s = wl_resource_get_user_data(r);
    if (s) {
        s->vp_dst_w = w;
        s->vp_dst_h = h;
    }
}
static const struct wp_viewport_interface srv_vp_impl = {srv_destroy_res, srv_vp_src, srv_vp_dst};
static void srv_get_vp(struct wl_client *c, struct wl_resource *r, uint32_t id,
                       struct wl_resource *surf)
{
    (void)r;
    struct srv_surface *s = wl_resource_get_user_data(surf);
    s->viewport = wl_resource_create(c, &wp_viewport_interface, 1, id);
    wl_resource_set_implementation(s->viewport, &srv_vp_impl, s, nullptr);
}
static const struct wp_viewporter_interface srv_vpm_impl = {srv_destroy_res, srv_get_vp};
static void bind_vp(struct wl_client *c, void *d, uint32_t v, uint32_t id)
{
    (void)d;
    struct wl_resource *r = wl_resource_create(c, &wp_viewporter_interface, (int)v, id);
    wl_resource_set_implementation(r, &srv_vpm_impl, nullptr, nullptr);
}
static const struct wp_fractional_scale_v1_interface srv_fs_impl = {srv_destroy_res};
static void srv_get_fs(struct wl_client *c, struct wl_resource *r, uint32_t id,
                       struct wl_resource *surf)
{
    (void)r;
    struct srv_surface *s = wl_resource_get_user_data(surf);
    s->fractional = wl_resource_create(c, &wp_fractional_scale_v1_interface, 1, id);
    wl_resource_set_implementation(s->fractional, &srv_fs_impl, s, nullptr);
}
static const struct wp_fractional_scale_manager_v1_interface srv_fsm_impl = {srv_destroy_res,
                                                                             srv_get_fs};
static void bind_fs(struct wl_client *c, void *d, uint32_t v, uint32_t id)
{
    (void)d;
    struct wl_resource *r =
        wl_resource_create(c, &wp_fractional_scale_manager_v1_interface, (int)v, id);
    wl_resource_set_implementation(r, &srv_fsm_impl, nullptr, nullptr);
}
static void srv_layer_size(struct wl_client *c, struct wl_resource *r, uint32_t w, uint32_t h)
{
    (void)c;
    struct srv_surface *s = wl_resource_get_user_data(r);
    s->width = (int32_t)w;
    s->height = (int32_t)h;
}
static void srv_layer_anchor(struct wl_client *c, struct wl_resource *r, uint32_t a)
{
    (void)c;
    struct srv_surface *s = wl_resource_get_user_data(r);
    s->anchors = a;
}
static void srv_layer_ez(struct wl_client *c, struct wl_resource *r, int32_t z)
{
    (void)c;
    struct srv_surface *s = wl_resource_get_user_data(r);
    s->exclusive_zone = z;
}
static void srv_layer_margin(struct wl_client *c, struct wl_resource *r, int32_t t, int32_t ri,
                             int32_t b, int32_t l)
{
    (void)c;
    struct srv_surface *s = wl_resource_get_user_data(r);
    s->margins[0] = t;
    s->margins[1] = ri;
    s->margins[2] = b;
    s->margins[3] = l;
}
static void srv_layer_kb(struct wl_client *c, struct wl_resource *r, uint32_t k)
{
    (void)c;
    struct srv_surface *s = wl_resource_get_user_data(r);
    if (s)
        s->pending_kb_mode = k;
}
static void srv_layer_popup(struct wl_client *c, struct wl_resource *r, struct wl_resource *p)
{
    (void)c;
    struct srv_surface *ls = wl_resource_get_user_data(r);
    struct srv_surface *ps = p ? wl_resource_get_user_data(p) : nullptr;
    if (ps)
        ps->layer_parent = ls;
}
static void srv_layer_ack(struct wl_client *c, struct wl_resource *r, uint32_t ser)
{
    (void)c;
    struct srv_surface *s = wl_resource_get_user_data(r);
    s->ack = ser;
}
static void srv_layer_lvl(struct wl_client *c, struct wl_resource *r, uint32_t l)
{
    (void)c;
    (void)r;
    (void)l;
}
static void srv_layer_edge(struct wl_client *c, struct wl_resource *r, uint32_t e)
{
    (void)c;
    struct srv_surface *s = wl_resource_get_user_data(r);
    s->exclusive_edge = e;
}
static const struct zwlr_layer_surface_v1_interface srv_layer_impl = {
    .set_size = srv_layer_size,
    .set_anchor = srv_layer_anchor,
    .set_exclusive_zone = srv_layer_ez,
    .set_margin = srv_layer_margin,
    .set_keyboard_interactivity = srv_layer_kb,
    .get_popup = srv_layer_popup,
    .ack_configure = srv_layer_ack,
    .destroy = srv_destroy_res,
    .set_layer = srv_layer_lvl,
    .set_exclusive_edge = srv_layer_edge};
static void srv_get_layer(struct wl_client *c, struct wl_resource *r, uint32_t id,
                          struct wl_resource *surf, struct wl_resource *out, uint32_t layer,
                          const char *ns)
{
    (void)out;
    (void)layer;
    (void)ns;
    struct srv_surface *s = wl_resource_get_user_data(surf);
    s->layer =
        wl_resource_create(c, &zwlr_layer_surface_v1_interface, wl_resource_get_version(r), id);
    wl_resource_set_implementation(s->layer, &srv_layer_impl, s, nullptr);
}
static const struct zwlr_layer_shell_v1_interface srv_lshell_impl = {srv_get_layer,
                                                                     srv_destroy_res};
static void bind_lshell(struct wl_client *c, void *d, uint32_t v, uint32_t id)
{
    (void)d;
    struct wl_resource *r = wl_resource_create(c, &zwlr_layer_shell_v1_interface, (int)v, id);
    wl_resource_set_implementation(r, &srv_lshell_impl, nullptr, nullptr);
}

/* xdg_wm_base for popup hold-open and reposition-resize checks */
struct srv_pos {
    int32_t w, h, ax, ay, aw, ah;
};
static void srv_pos_free(struct wl_resource *r)
{
    free(wl_resource_get_user_data(r));
}
static void srv_pos_size(struct wl_client *c, struct wl_resource *r, int32_t w, int32_t h)
{
    (void)c;
    struct srv_pos *sp = wl_resource_get_user_data(r);
    if (sp) {
        sp->w = w;
        sp->h = h;
    }
}
static void srv_pos_2i(struct wl_client *c, struct wl_resource *r, int32_t a, int32_t b)
{
    (void)c;
    (void)r;
    (void)a;
    (void)b;
}
static void srv_pos_4i(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w,
                       int32_t h)
{
    (void)c;
    struct srv_pos *sp = wl_resource_get_user_data(r);
    if (sp) {
        sp->ax = x;
        sp->ay = y;
        sp->aw = w;
        sp->ah = h;
    }
}
static void srv_pos_1u(struct wl_client *c, struct wl_resource *r, uint32_t a)
{
    (void)c;
    (void)r;
    (void)a;
}
static void srv_pos_0(struct wl_client *c, struct wl_resource *r)
{
    (void)c;
    (void)r;
}
static const struct xdg_positioner_interface srv_pos_impl = {
    srv_destroy_res, srv_pos_size, srv_pos_4i, srv_pos_1u, srv_pos_1u,
    srv_pos_1u,      srv_pos_2i,   srv_pos_0,  srv_pos_2i, srv_pos_1u};
static void srv_popup_grab(struct wl_client *c, struct wl_resource *r, struct wl_resource *seat,
                           uint32_t ser)
{
    (void)c;
    (void)seat;
    struct srv_surface *s = wl_resource_get_user_data(r);
    if (s) {
        s->grab_serial = ser;
        s->root_kb_at_grab = s->layer_parent ? s->layer_parent->committed_kb_mode : 0u;
    }
}
static void srv_popup_repos(struct wl_client *c, struct wl_resource *r, struct wl_resource *pos,
                            uint32_t tok)
{
    (void)c;
    struct srv_surface *s = wl_resource_get_user_data(r);
    struct srv_pos *sp = pos ? wl_resource_get_user_data(pos) : nullptr;
    if (!s)
        return;
    ++s->repos_count;
    s->repos_token = tok;
    if (sp && sp->w > 0 && sp->h > 0) {
        s->width = sp->w;
        s->height = sp->h;
        s->anchor_x = sp->ax;
        s->anchor_y = sp->ay;
        s->anchor_w = sp->aw;
        s->anchor_h = sp->ah;
    }
    xdg_popup_send_repositioned(s->xdg_popup, tok);
    xdg_popup_send_configure(s->xdg_popup, 100, 34, s->width ? s->width : 200,
                             s->height ? s->height : 120);
    xdg_surface_send_configure(s->xdg_surface, ++s->serial);
}
static const struct xdg_popup_interface srv_popup_impl = {srv_destroy_res, srv_popup_grab,
                                                          srv_popup_repos};
static void srv_xdg_get_popup(struct wl_client *c, struct wl_resource *r, uint32_t id,
                              struct wl_resource *parent, struct wl_resource *pos)
{
    (void)parent;
    struct srv_surface *s = wl_resource_get_user_data(r);
    struct srv_pos *sp = pos ? wl_resource_get_user_data(pos) : nullptr;
    s->is_popup = true;
    if (sp && sp->w > 0 && sp->h > 0) {
        s->width = sp->w;
        s->height = sp->h;
        s->anchor_x = sp->ax;
        s->anchor_y = sp->ay;
        s->anchor_w = sp->aw;
        s->anchor_h = sp->ah;
    }
    s->xdg_popup = wl_resource_create(c, &xdg_popup_interface, wl_resource_get_version(r), id);
    wl_resource_set_implementation(s->xdg_popup, &srv_popup_impl, s, nullptr);
}
static void srv_xdg_ack(struct wl_client *c, struct wl_resource *r, uint32_t ser)
{
    (void)c;
    struct srv_surface *s = wl_resource_get_user_data(r);
    s->ack = ser;
}
static const struct xdg_surface_interface srv_xdgs_impl = {
    .destroy = srv_destroy_res, .get_popup = srv_xdg_get_popup, .ack_configure = srv_xdg_ack};
static void srv_wm_pos(struct wl_client *c, struct wl_resource *r, uint32_t id)
{
    struct srv_pos *sp = calloc(1, sizeof(*sp));
    CHECK(sp);
    struct wl_resource *p =
        wl_resource_create(c, &xdg_positioner_interface, wl_resource_get_version(r), id);
    wl_resource_set_implementation(p, &srv_pos_impl, sp, srv_pos_free);
}
static void srv_wm_xdgs(struct wl_client *c, struct wl_resource *r, uint32_t id,
                        struct wl_resource *surf)
{
    struct srv_surface *s = wl_resource_get_user_data(surf);
    s->xdg_surface = wl_resource_create(c, &xdg_surface_interface, wl_resource_get_version(r), id);
    wl_resource_set_implementation(s->xdg_surface, &srv_xdgs_impl, s, nullptr);
}
static void srv_wm_pong(struct wl_client *c, struct wl_resource *r, uint32_t ser)
{
    (void)c;
    (void)r;
    (void)ser;
}
static const struct xdg_wm_base_interface srv_wm_impl = {srv_destroy_res, srv_wm_pos, srv_wm_xdgs,
                                                         srv_wm_pong};
static void bind_wm(struct wl_client *c, void *d, uint32_t v, uint32_t id)
{
    (void)d;
    struct wl_resource *r = wl_resource_create(c, &xdg_wm_base_interface, (int)v, id);
    wl_resource_set_implementation(r, &srv_wm_impl, nullptr, nullptr);
}

/* wp_presentation */
static void srv_pres_feedback(struct wl_client *c, struct wl_resource *r, struct wl_resource *surf,
                              uint32_t id)
{
    struct srv_surface *s = wl_resource_get_user_data(surf);
    s->pres_fb =
        wl_resource_create(c, &wp_presentation_feedback_interface, wl_resource_get_version(r), id);
}
static const struct wp_presentation_interface srv_pres_impl = {srv_destroy_res, srv_pres_feedback};
static void bind_pres(struct wl_client *c, void *d, uint32_t v, uint32_t id)
{
    (void)d;
    struct wl_resource *r = wl_resource_create(c, &wp_presentation_interface, (int)v, id);
    wl_resource_set_implementation(r, &srv_pres_impl, nullptr, nullptr);
    wp_presentation_send_clock_id(r, CLOCK_MONOTONIC);
}

/* zxdg_output_manager_v1 */
static const struct zxdg_output_v1_interface srv_xdg_out_impl = {srv_destroy_res};
static void srv_get_xdg_output(struct wl_client *c, struct wl_resource *r, uint32_t id,
                               struct wl_resource *out)
{
    (void)out;
    struct wl_resource *xo =
        wl_resource_create(c, &zxdg_output_v1_interface, wl_resource_get_version(r), id);
    wl_resource_set_implementation(xo, &srv_xdg_out_impl, nullptr, nullptr);
    W.xdg_output = xo;
    zxdg_output_v1_send_logical_position(xo, 100, 200);
    zxdg_output_v1_send_logical_size(xo, 1920, 1080);
    zxdg_output_v1_send_name(xo, "XDG-DP-1");
    zxdg_output_v1_send_description(xo, "Studio DELL U2723QE");
    zxdg_output_v1_send_done(xo);
}
static const struct zxdg_output_manager_v1_interface srv_xdg_omgr_impl = {srv_destroy_res,
                                                                          srv_get_xdg_output};
static void bind_xdg_omgr(struct wl_client *c, void *d, uint32_t v, uint32_t id)
{
    (void)d;
    struct wl_resource *r = wl_resource_create(c, &zxdg_output_manager_v1_interface, (int)v, id);
    wl_resource_set_implementation(r, &srv_xdg_omgr_impl, nullptr, nullptr);
}

/* wl_output */
static const struct wl_output_interface srv_out_impl = {srv_destroy_res};
static void bind_out(struct wl_client *c, void *d, uint32_t v, uint32_t id)
{
    (void)d;
    W.output = wl_resource_create(c, &wl_output_interface, (int)v, id);
    wl_resource_set_implementation(W.output, &srv_out_impl, nullptr, nullptr);
    wl_output_send_geometry(W.output, 0, 0, 600, 340, W.subpixel, "test", "panel", W.transform);
    wl_output_send_mode(W.output, WL_OUTPUT_MODE_CURRENT, 1920, 1080, 60000);
    wl_output_send_name(W.output, "DP-1");
    wl_output_send_description(W.output, "Wave-2 Display");
    wl_output_send_scale(W.output, 1);
    wl_output_send_done(W.output);
}

/* wl_seat + pointer + keyboard + touch + cursor-shape + tablet + clipboard */
static void clear_res_ptr(struct wl_resource *r)
{
    struct wl_resource **slot = wl_resource_get_user_data(r);
    if (slot && *slot == r)
        *slot = nullptr;
}
static const struct wl_pointer_interface srv_ptr_impl = {.release = srv_destroy_res};
static const struct wl_keyboard_interface srv_kb_impl = {.release = srv_destroy_res};
static const struct wl_touch_interface srv_touch_impl = {.release = srv_destroy_res};
static void srv_get_ptr(struct wl_client *c, struct wl_resource *r, uint32_t id)
{
    (void)r;
    W.pointer = wl_resource_create(c, &wl_pointer_interface, 11, id);
    wl_resource_set_implementation(W.pointer, &srv_ptr_impl, &W.pointer, clear_res_ptr);
}
static void srv_get_kb(struct wl_client *c, struct wl_resource *r, uint32_t id)
{
    (void)r;
    W.keyboard = wl_resource_create(c, &wl_keyboard_interface, 11, id);
    wl_resource_set_implementation(W.keyboard, &srv_kb_impl, &W.keyboard, clear_res_ptr);
}
static void srv_get_touch(struct wl_client *c, struct wl_resource *r, uint32_t id)
{
    (void)r;
    W.touch = wl_resource_create(c, &wl_touch_interface, 11, id);
    wl_resource_set_implementation(W.touch, &srv_touch_impl, &W.touch, clear_res_ptr);
}
static const struct wl_seat_interface srv_seat_impl = {srv_get_ptr, srv_get_kb, srv_get_touch,
                                                       srv_destroy_res};
static void w2_bind_seat(struct wl_client *c, void *d, uint32_t v, uint32_t id)
{
    (void)d;
    W.seat = wl_resource_create(c, &wl_seat_interface, (int)v, id);
    wl_resource_set_implementation(W.seat, &srv_seat_impl, &W.seat, clear_res_ptr);
    wl_seat_send_capabilities(W.seat, WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD |
                                          WL_SEAT_CAPABILITY_TOUCH);
    wl_seat_send_name(W.seat, "seat0");
}

static void srv_cshape_set(struct wl_client *c, struct wl_resource *r, uint32_t ser, uint32_t shape)
{
    (void)c;
    (void)ser;
    if (r == W.pointer_cursor) {
        W.pointer_shape = shape;
        ++W.pointer_shape_count;
    } else if (r == W.tool_cursor) {
        W.tool_shape = shape;
        ++W.tool_shape_count;
    }
}
static const struct wp_cursor_shape_device_v1_interface srv_cdev_impl = {srv_destroy_res,
                                                                         srv_cshape_set};
static void srv_get_ptr_cursor(struct wl_client *c, struct wl_resource *r, uint32_t id,
                               struct wl_resource *ptr)
{
    (void)r;
    (void)ptr;
    W.pointer_cursor = wl_resource_create(c, &wp_cursor_shape_device_v1_interface, 2, id);
    wl_resource_set_implementation(W.pointer_cursor, &srv_cdev_impl, &W.pointer_cursor,
                                   clear_res_ptr);
}
static void srv_get_tool_cursor(struct wl_client *c, struct wl_resource *r, uint32_t id,
                                struct wl_resource *tool)
{
    (void)r;
    (void)tool;
    W.tool_cursor = wl_resource_create(c, &wp_cursor_shape_device_v1_interface, 2, id);
    wl_resource_set_implementation(W.tool_cursor, &srv_cdev_impl, &W.tool_cursor, clear_res_ptr);
}
static const struct wp_cursor_shape_manager_v1_interface srv_cmgr_impl = {
    srv_destroy_res, srv_get_ptr_cursor, srv_get_tool_cursor};
static void bind_cmgr(struct wl_client *c, void *d, uint32_t v, uint32_t id)
{
    (void)d;
    struct wl_resource *r =
        wl_resource_create(c, &wp_cursor_shape_manager_v1_interface, (int)v, id);
    wl_resource_set_implementation(r, &srv_cmgr_impl, nullptr, nullptr);
}

/* zwp_tablet_manager_v2 */
static void srv_tool_set_cursor(struct wl_client *c, struct wl_resource *r, uint32_t ser,
                                struct wl_resource *surf, int32_t hx, int32_t hy)
{
    (void)c;
    (void)r;
    (void)ser;
    (void)surf;
    (void)hx;
    (void)hy;
}
static const struct zwp_tablet_tool_v2_interface srv_ttool_impl = {srv_tool_set_cursor,
                                                                   srv_destroy_res};
static const struct zwp_tablet_v2_interface srv_tdev_impl = {srv_destroy_res};
static void srv_pad_fb(struct wl_client *c, struct wl_resource *r, uint32_t btn, const char *desc,
                       uint32_t ser)
{
    (void)c;
    (void)r;
    (void)btn;
    (void)desc;
    (void)ser;
}
static const struct zwp_tablet_pad_v2_interface srv_tpad_impl = {srv_pad_fb, srv_destroy_res};
static const struct zwp_tablet_pad_group_v2_interface srv_tgrp_impl = {srv_destroy_res};
static void srv_ring_fb(struct wl_client *c, struct wl_resource *r, const char *desc, uint32_t ser)
{
    (void)c;
    (void)r;
    (void)desc;
    (void)ser;
}
static const struct zwp_tablet_pad_ring_v2_interface srv_tring_impl = {srv_ring_fb,
                                                                       srv_destroy_res};
static const struct zwp_tablet_pad_strip_v2_interface srv_tstrip_impl = {srv_ring_fb,
                                                                         srv_destroy_res};
static const struct zwp_tablet_seat_v2_interface srv_tseat_impl = {srv_destroy_res};
static void srv_get_tseat(struct wl_client *c, struct wl_resource *r, uint32_t id,
                          struct wl_resource *seat)
{
    (void)r;
    (void)seat;
    W.tablet_seat = wl_resource_create(c, &zwp_tablet_seat_v2_interface, 1, id);
    wl_resource_set_implementation(W.tablet_seat, &srv_tseat_impl, &W.tablet_seat, clear_res_ptr);
}
static const struct zwp_tablet_manager_v2_interface srv_tmgr_impl = {srv_get_tseat,
                                                                     srv_destroy_res};
static void bind_tmgr(struct wl_client *c, void *d, uint32_t v, uint32_t id)
{
    (void)d;
    struct wl_resource *r = wl_resource_create(c, &zwp_tablet_manager_v2_interface, (int)v, id);
    wl_resource_set_implementation(r, &srv_tmgr_impl, nullptr, nullptr);
}

/* zwp_text_input_manager_v3 */
static void srv_ime_nop(struct wl_client *c, struct wl_resource *r)
{
    (void)c;
    (void)r;
}
static void srv_ime_str(struct wl_client *c, struct wl_resource *r, const char *t, int32_t a,
                        int32_t b)
{
    (void)c;
    (void)r;
    (void)t;
    (void)a;
    (void)b;
}
static void srv_ime_1u(struct wl_client *c, struct wl_resource *r, uint32_t a)
{
    (void)c;
    (void)r;
    (void)a;
}
static void srv_ime_2u(struct wl_client *c, struct wl_resource *r, uint32_t a, uint32_t b)
{
    (void)c;
    (void)r;
    (void)a;
    (void)b;
}
static void srv_ime_rect(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y,
                         int32_t w, int32_t h)
{
    (void)c;
    (void)r;
    (void)x;
    (void)y;
    (void)w;
    (void)h;
}
static void srv_ime_arr(struct wl_client *c, struct wl_resource *r, struct wl_array *a)
{
    (void)c;
    (void)r;
    (void)a;
}
static const struct zwp_text_input_v3_interface srv_ime_impl = {
    .destroy = srv_destroy_res,
    .enable = srv_ime_nop,
    .disable = srv_ime_nop,
    .set_surrounding_text = srv_ime_str,
    .set_text_change_cause = srv_ime_1u,
    .set_content_type = srv_ime_2u,
    .set_cursor_rectangle = srv_ime_rect,
    .commit = srv_ime_nop,
    .set_available_actions = srv_ime_arr};
static void srv_get_ime(struct wl_client *c, struct wl_resource *r, uint32_t id,
                        struct wl_resource *seat)
{
    (void)r;
    (void)seat;
    W.ime = wl_resource_create(c, &zwp_text_input_v3_interface, 2, id);
    wl_resource_set_implementation(W.ime, &srv_ime_impl, &W.ime, clear_res_ptr);
}
static const struct zwp_text_input_manager_v3_interface srv_imemgr_impl = {srv_destroy_res,
                                                                           srv_get_ime};
static void bind_imemgr(struct wl_client *c, void *d, uint32_t v, uint32_t id)
{
    (void)d;
    struct wl_resource *r = wl_resource_create(c, &zwp_text_input_manager_v3_interface, (int)v, id);
    wl_resource_set_implementation(r, &srv_imemgr_impl, nullptr, nullptr);
}

/* wl_data_device_manager v3 */
static void srv_dsrc_offer(struct wl_client *c, struct wl_resource *r, const char *mime)
{
    (void)c;
    (void)r;
    (void)mime;
}
static void srv_dsrc_actions(struct wl_client *c, struct wl_resource *r, uint32_t a)
{
    (void)c;
    (void)r;
    (void)a;
}
static const struct wl_data_source_interface srv_dsrc_impl = {srv_dsrc_offer, srv_destroy_res,
                                                              srv_dsrc_actions};
static void srv_doffer_accept(struct wl_client *c, struct wl_resource *r, uint32_t ser,
                              const char *mime)
{
    (void)c;
    (void)r;
    (void)ser;
    (void)mime;
}
static void srv_doffer_receive(struct wl_client *c, struct wl_resource *r, const char *mime,
                               int32_t fd)
{
    (void)c;
    (void)r;
    if (W.offer_receive_fd >= 0)
        close(W.offer_receive_fd);
    W.offer_receive_fd = fd;
    snprintf(W.offer_receive_mime, sizeof(W.offer_receive_mime), "%s", mime ? mime : "");
}
static void srv_doffer_finish(struct wl_client *c, struct wl_resource *r)
{
    (void)c;
    (void)r;
}
static void srv_doffer_actions(struct wl_client *c, struct wl_resource *r, uint32_t a, uint32_t p)
{
    (void)c;
    (void)r;
    (void)a;
    (void)p;
}
static const struct wl_data_offer_interface srv_doffer_impl = {
    srv_doffer_accept, srv_doffer_receive, srv_destroy_res, srv_doffer_finish, srv_doffer_actions};
static void srv_ddev_drag(struct wl_client *c, struct wl_resource *r, struct wl_resource *src,
                          struct wl_resource *orig, struct wl_resource *icon, uint32_t ser)
{
    (void)c;
    (void)r;
    (void)src;
    (void)orig;
    (void)icon;
    (void)ser;
}
static void srv_ddev_sel(struct wl_client *c, struct wl_resource *r, struct wl_resource *src,
                         uint32_t ser)
{
    (void)c;
    (void)r;
    (void)ser;
    W.selection_source = src;
}
static const struct wl_data_device_interface srv_ddev_impl = {srv_ddev_drag, srv_ddev_sel,
                                                              srv_destroy_res};
static void srv_dmgr_src(struct wl_client *c, struct wl_resource *r, uint32_t id)
{
    (void)r;
    struct wl_resource *s = wl_resource_create(c, &wl_data_source_interface, 3, id);
    wl_resource_set_implementation(s, &srv_dsrc_impl, &W.selection_source, clear_res_ptr);
}
static void srv_dmgr_dev(struct wl_client *c, struct wl_resource *r, uint32_t id,
                         struct wl_resource *seat)
{
    (void)r;
    (void)seat;
    W.data_device = wl_resource_create(c, &wl_data_device_interface, 3, id);
    wl_resource_set_implementation(W.data_device, &srv_ddev_impl, &W.data_device, clear_res_ptr);
}
static const struct wl_data_device_manager_interface srv_dmgr_impl = {
    .create_data_source = srv_dmgr_src,
    .get_data_device = srv_dmgr_dev,
    .release = srv_destroy_res};
static void bind_dmgr(struct wl_client *c, void *d, uint32_t v, uint32_t id)
{
    (void)d;
    struct wl_resource *r = wl_resource_create(c, &wl_data_device_manager_interface, (int)v, id);
    wl_resource_set_implementation(r, &srv_dmgr_impl, nullptr, nullptr);
}

static void srv_bge_surf_destroy(struct wl_client *c, struct wl_resource *r)
{
    (void)c;
    struct srv_surface *s = wl_resource_get_user_data(r);
    if (s) {
        s->bg_effect = nullptr;
        s->bg_effect_destroy_pending = true;
    }
    wl_resource_destroy(r);
}
static void srv_bge_set_blur(struct wl_client *c, struct wl_resource *r, struct wl_resource *reg)
{
    (void)c;
    struct srv_surface *s = wl_resource_get_user_data(r);
    CHECK(s);
    ++s->blur_region_requests;
    s->bg_effect_destroy_pending = false;
    if (!reg) {
        s->has_pending_blur = false;
        memset(&s->pending_blur, 0, sizeof(s->pending_blur));
    } else {
        struct srv_region *sr = wl_resource_get_user_data(reg);
        CHECK(sr);
        s->pending_blur = *sr;
        s->has_pending_blur = true;
    }
}
static void srv_bge_surf_gone(struct wl_resource *r)
{
    struct srv_surface *s = wl_resource_get_user_data(r);
    if (s && s->bg_effect == r)
        s->bg_effect = nullptr;
}
static const struct ext_background_effect_surface_v1_interface srv_bge_surf_impl = {
    .destroy = srv_bge_surf_destroy, .set_blur_region = srv_bge_set_blur};
static void srv_bge_get(struct wl_client *c, struct wl_resource *r, uint32_t id,
                        struct wl_resource *surf)
{
    struct srv_surface *s = wl_resource_get_user_data(surf);
    CHECK(s && !s->bg_effect);
    s->bg_effect = wl_resource_create(c, &ext_background_effect_surface_v1_interface,
                                      wl_resource_get_version(r), id);
    CHECK(s->bg_effect);
    wl_resource_set_implementation(s->bg_effect, &srv_bge_surf_impl, s, srv_bge_surf_gone);
}
static const struct ext_background_effect_manager_v1_interface srv_bge_mgr_impl = {
    .destroy = srv_destroy_res, .get_background_effect = srv_bge_get};
static void bind_bge_mgr(struct wl_client *c, void *d, uint32_t v, uint32_t id)
{
    (void)d;
    struct wl_resource *r =
        wl_resource_create(c, &ext_background_effect_manager_v1_interface, (int)v, id);
    CHECK(r);
    wl_resource_set_implementation(r, &srv_bge_mgr_impl, nullptr, nullptr);
    ext_background_effect_manager_v1_send_capabilities(
        r, EXT_BACKGROUND_EFFECT_MANAGER_V1_CAPABILITY_BLUR);
}

static void live_add(struct wl_client *c, struct wl_resource *r, wl_fixed_t x, wl_fixed_t y,
                     wl_fixed_t w, wl_fixed_t h, wl_fixed_t radius)
{
    (void)c;
    (void)r;
    CHECK(x == 320 && y == -128 && w == 25600 && h == 10240 && radius == 2560);
    ++W.live_adds;
}

static void live_apply(struct wl_client *c, struct wl_resource *r, struct wl_resource *surface,
                       uint32_t kind, uint32_t tint, wl_fixed_t spacing, uint32_t hover,
                       uint32_t press, uint32_t flags, wl_fixed_t x, wl_fixed_t y, int32_t lift,
                       uint32_t glow, uint32_t spread)
{
    (void)c;
    (void)r;
    struct srv_surface *s = wl_resource_get_user_data(surface);
    CHECK(s == &W.surfaces[1] && s->is_popup && kind == GB_MATERIAL_REGULAR_DARK && tint == 26214 &&
          spacing == 2048 && !press && !x && !y && !lift && !glow && !spread);
    ++s->live_updates;
    s->pending_lenses = 1;
    s->live_hover = hover;
    s->live_flags = flags;
}

static void live_clear(struct wl_client *c, struct wl_resource *r, struct wl_resource *surface)
{
    (void)c;
    (void)r;
    struct srv_surface *s = wl_resource_get_user_data(surface);
    ++s->live_updates;
    s->pending_lenses = 0;
}

static void live_create(struct wl_client *c, struct wl_resource *r, uint32_t id)
{
    (void)r;
    static const struct gaybar_live_glass_group_v2_interface impl = {
        .destroy = srv_destroy_res, .add = live_add, .apply = live_apply};
    struct wl_resource *g = wl_resource_create(c, &gaybar_live_glass_group_v2_interface, 1, id);
    CHECK(g);
    wl_resource_set_implementation(g, &impl, nullptr, nullptr);
}

static void bind_live_manager(struct wl_client *c, void *d, uint32_t v, uint32_t id)
{
    (void)d;
    static const struct gaybar_live_glass_manager_v2_interface impl = {
        .destroy = srv_destroy_res, .create_group = live_create, .clear = live_clear};
    struct wl_resource *r =
        wl_resource_create(c, &gaybar_live_glass_manager_v2_interface, (int)v, id);
    CHECK(r);
    wl_resource_set_implementation(r, &impl, nullptr, nullptr);
}

struct client_harness {
    struct gb_reactor *reactor;
    struct gb_wayland *conn;
    struct gb_shell *shell;
    struct gb_shm_pool *pool;
    struct gb_keyboards *keyboards;
    int shm_fd;
};

static void harness_pump(struct client_harness *h, uint64_t wait_ns)
{
    int prog = gb_shell_progress(h->shell, 64);
    CHECK(prog >= 0);
    if (h->keyboards)
        CHECK(gb_keyboards_progress(h->keyboards, 32) >= 0);
    int begun = gb_wayland_begin(h->conn, 64);
    CHECK(begun >= 0);
    CHECK(wl_event_loop_dispatch(wl_display_get_event_loop(W.display), 0) == 0);
    wl_display_flush_clients(W.display);
    struct gb_io_event events[32];
    size_t count = 0;
    uint64_t dl = !begun ? 0 : (test_now() + wait_ns);
    dl = gb_shell_deadline(h->shell, dl);
    CHECK(gb_reactor_poll(h->reactor, events, 32, dl, &count) == 0);
    for (size_t i = 0; i < count; ++i)
        CHECK(gb_event_dispatch(&events[i]) == 0);
    CHECK(gb_wayland_finish(h->conn) == 0);
}

static bool omit_xdg_wm_base;
static bool omit_xdg_output_mgr;
static void harness_start(struct client_harness *h)
{
    memset(&W, 0, sizeof(W));
    W.offer_receive_fd = -1;
    W.subpixel = WL_OUTPUT_SUBPIXEL_HORIZONTAL_RGB;
    W.transform = WL_OUTPUT_TRANSFORM_90;
    W.configure_w = 640;
    W.configure_h = 34;

    W.display = wl_display_create();
    CHECK(W.display);
    wl_display_init_shm(W.display);
    CHECK(wl_global_create(W.display, &wl_compositor_interface, 6, nullptr, bind_comp));
    CHECK(wl_global_create(W.display, &zwlr_layer_shell_v1_interface, 5, nullptr, bind_lshell));
    CHECK(wl_global_create(W.display, &wp_viewporter_interface, 1, nullptr, bind_vp));
    CHECK(wl_global_create(W.display, &wp_fractional_scale_manager_v1_interface, 1, nullptr,
                           bind_fs));
    CHECK(
        wl_global_create(W.display, &wp_cursor_shape_manager_v1_interface, 2, nullptr, bind_cmgr));
    if (!omit_xdg_wm_base)
        CHECK(wl_global_create(W.display, &xdg_wm_base_interface, 6, nullptr, bind_wm));
    CHECK(wl_global_create(W.display, &wp_presentation_interface, 2, nullptr, bind_pres));
    CHECK(wl_global_create(W.display, &zwp_tablet_manager_v2_interface, 1, nullptr, bind_tmgr));
    CHECK(
        wl_global_create(W.display, &zwp_text_input_manager_v3_interface, 2, nullptr, bind_imemgr));
    CHECK(wl_global_create(W.display, &wl_data_device_manager_interface, 3, nullptr, bind_dmgr));
    CHECK(wl_global_create(W.display, &ext_background_effect_manager_v1_interface, 1, nullptr,
                           bind_bge_mgr));
    if (!omit_xdg_output_mgr)
        CHECK(wl_global_create(W.display, &zxdg_output_manager_v1_interface, 3, nullptr,
                               bind_xdg_omgr));
    CHECK(wl_global_create(W.display, &wl_output_interface, 4, nullptr, bind_out));
    CHECK(wl_global_create(W.display, &wl_seat_interface, 11, nullptr, w2_bind_seat));

    int pair[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) == 0);
    W.client = wl_client_create(W.display, pair[0]);
    CHECK(W.client);
    struct wl_display *cdisp = wl_display_connect_to_fd(pair[1]);
    CHECK(cdisp);

    struct gb_ring_config rcfg = gb_ring_default_config();
    struct gb_ring_diagnostic rdiag;
    CHECK(gb_reactor_create(&h->reactor, &rcfg, &rdiag) == 0);
    CHECK(gb_wayland_attach(&h->conn, h->reactor, 2, cdisp, 65536) == 0);
    CHECK(gb_shell_create(&h->shell, h->conn) == 0);
    gb_shell_request_presentation(h->shell);

    h->shm_fd = memfd_create("wave2-shm", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    CHECK(h->shm_fd >= 0 && ftruncate(h->shm_fd, 4 << 20) == 0);
    CHECK(fcntl(h->shm_fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL) == 0);

    uint64_t end = test_deadline();
    while (gb_shell_require(h->shell, GB_SHELL_SOFTWARE | GB_SHELL_PRESENTATION) == -EAGAIN ||
           gb_shell_output_count(h->shell) == 0) {
        CHECK(test_now() < end);
        harness_pump(h, 1'000'000);
    }
    struct gb_output_info oi;
    while (gb_shell_output(h->shell, 0, &oi) != 0 || !oi.ready) {
        CHECK(test_now() < end);
        harness_pump(h, 1'000'000);
    }
    CHECK(gb_shm_pool_create(&h->pool, h->shell, h->shm_fd) == 0);
}

static void harness_stop(struct client_harness *h)
{
    CHECK(gb_shm_pool_destroy(&h->pool) == 0);
    CHECK(gb_shell_stop(h->shell) == 0);
    uint64_t end = test_deadline();
    while (gb_shell_destroy(&h->shell) == -EBUSY) {
        CHECK(test_now() < end);
        harness_pump(h, 1'000'000);
    }
    CHECK(!h->shell);
    CHECK(gb_wayland_stop(h->conn) == 0);
    while (gb_wayland_destroy(&h->conn) == -EBUSY) {
        CHECK(test_now() < end);
        struct gb_io_event events[32];
        size_t count = 0;
        CHECK(gb_reactor_poll(h->reactor, events, 32, test_now() + 1'000'000, &count) == 0);
        for (size_t i = 0; i < count; ++i)
            CHECK(gb_event_dispatch(&events[i]) == 0);
    }
    CHECK(gb_reactor_destroy(&h->reactor) == 0);
    close(h->shm_fd);
    if (W.offer_receive_fd >= 0)
        close(W.offer_receive_fd);
    wl_client_destroy(W.client);
    wl_display_destroy(W.display);
}

static struct gb_surface_buffer *commit_solid_frame(struct client_harness *h,
                                                    struct gb_surface *surf, uint32_t offset)
{
    uint64_t end = test_deadline();
    struct gb_surface_status st;
    for (;;) {
        CHECK(gb_surface_get_status(surf, &st) == 0);
        if (st.configured)
            break;
        CHECK(test_now() < end);
        harness_pump(h, 1'000'000);
    }
    struct gb_surface_buffer *buf = nullptr;
    CHECK(gb_surface_buffer_create(&buf, surf, h->pool, offset, st.geometry.pixel_width,
                                   st.geometry.pixel_height, st.geometry.pixel_width * 4u) == 0);
    struct gb_frame frame;
    CHECK(gb_surface_begin_frame(surf, buf, &frame) == 0);
    CHECK(gb_surface_finish_frame(surf, &frame, buf, 0) == 0);
    for (;;) {
        CHECK(gb_surface_get_status(surf, &st) == 0);
        if (!st.frame_pending && st.releases > 0)
            break;
        CHECK(test_now() < end);
        harness_pump(h, 1'000'000);
    }
    return buf;
}

/* ---- 1. Layer-shell exclusive_zone="height", exclusive_edge, autohide, wp_presentation ---- */
static void test_layer_autohide_and_presentation(void)
{
    struct client_harness h = {};
    harness_start(&h);
    CHECK(gb_shell_pointer_start(h.shell, 1 << 20) == 0);

    const char *kdl = "schema 1\n"
                      "view main layout=row { text bar }\n"
                      "output view=main edge=top height=0 exclusive_zone=height exclusive_edge=top "
                      "color_policy=compositor-default input_region=interactive { autohide "
                      "enabled=#true reveal_delay=\"25ms\" hide_delay=\"35ms\" }\n";
    struct gb_declarations *decl = style_compile(kdl);
    struct gb_output_identity oid = {.name = GB_BYTES_LITERAL("DP-1")};
    struct gb_glob_workspace *ws = nullptr;
    struct gb_output_effective eff = {};
    CHECK(gb_declarations_resolve(decl, GB_BYTES_LITERAL("main"), &oid, &ws, 1 << 20, &eff) == 0);
    struct gb_surface_config cfg;
    CHECK(gb_output_surface_config(&eff, &cfg) == 0);
    CHECK(cfg.auto_exclusive_mode == 1 && cfg.exclusive_edge == 1 && cfg.autohide &&
          cfg.reveal_ns == 25'000'000 && cfg.hide_ns == 35'000'000);

    struct gb_output_info oi;
    CHECK(gb_shell_output(h.shell, 0, &oi) == 0);
    struct gb_surface *surf = nullptr;
    CHECK(gb_surface_create(&surf, h.shell, oi.identity, &cfg) == 0);
    CHECK(gb_surface_subpixel(surf) == GB_SUBPIXEL_VERTICAL_BGR);

    struct gb_sp120_rect irec = {10 * 120, 2 * 120, 130 * 120, 32 * 120};
    CHECK(gb_surface_set_input_rects(surf, &irec, 1) == 0);

    uint64_t end = test_deadline();
    while (!W.pointer || !W.surfaces[0].configured_sent) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }
    CHECK(W.surfaces[0].exclusive_edge == ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP);

    struct gb_surface_buffer *buf = commit_solid_frame(&h, surf, 0);
    /* Configure-driven exclusive_zone="height" updated from 0 to configured height 34! */
    CHECK(W.surfaces[0].exclusive_zone == 34);
    CHECK(W.surfaces[0].has_committed_region && W.surfaces[0].committed_region.count == 1 &&
          W.surfaces[0].committed_region.rects[0].x == 10 &&
          W.surfaces[0].committed_region.rects[0].width == 120);

    /* Software wp_presentation_feedback receipt recorded! */
    struct gb_surface_presentation pres = {};
    CHECK(gb_surface_take_presentation(surf, &pres) == 1);
    CHECK(pres.status == 0 && pres.seconds == 123456789u && pres.nanoseconds == 500000000u &&
          pres.refresh_ns == 16666667u && pres.clock_id == CLOCK_MONOTONIC);

    /* Unhovered bar retracts to 1px sensor strip after hide_delay (35ms)! */
    while (W.surfaces[0].margins[0] != -33) {
        CHECK(test_now() < end);
        harness_pump(&h, 5'000'000);
    }
    CHECK(W.surfaces[0].exclusive_zone == 0 && !W.surfaces[0].has_committed_region);

    /* Transient hover shorter than reveal_delay (25ms) keeps bar hidden! */
    wl_pointer_send_enter(W.pointer, 1, W.surfaces[0].res, 20 * 256, 0);
    wl_pointer_send_leave(W.pointer, 2, W.surfaces[0].res);
    wl_pointer_send_frame(W.pointer);
    harness_pump(&h, 1'000'000);
    CHECK(W.surfaces[0].margins[0] == -33 && W.surfaces[0].exclusive_zone == 0);

    /* Sustained hover >= reveal_delay (25ms) reveals bar and restores exclusive_zone & region! */
    wl_pointer_send_enter(W.pointer, 3, W.surfaces[0].res, 20 * 256, 0);
    wl_pointer_send_frame(W.pointer);
    while (W.surfaces[0].margins[0] != 0) {
        CHECK(test_now() < end);
        harness_pump(&h, 5'000'000);
    }
    CHECK(W.surfaces[0].exclusive_zone == 34 && W.surfaces[0].has_committed_region);

    /* Drain queued pointer frames, then press button to open a child popup! */
    struct gb_pointer_frame *pf = nullptr;
    while (gb_shell_pointer_next(h.shell, &pf) == 1)
        gb_pointer_frame_release(pf);

    wl_pointer_send_button(W.pointer, 4, 100, 0x110, 1);
    wl_pointer_send_button(W.pointer, 5, 101, 0x110, 0);
    wl_pointer_send_frame(W.pointer);
    while (gb_shell_pointer_next(h.shell, &pf) == 0) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }
    struct gb_pointer_cursor cur;
    struct gb_pointer_item item;
    gb_pointer_frame_begin(&cur);
    CHECK(gb_pointer_frame_next(pf, &cur, &item) == 1 && item.event->kind == GB_POINTER_BUTTON);
    struct gb_popup_ticket *ticket = nullptr;
    CHECK(gb_shell_popup_ticket(h.shell, pf, item.origin_index, item.event_index, &ticket) == 0);
    gb_pointer_frame_release(pf);

    while (gb_shell_require(h.shell, GB_SHELL_POPUP) == -EAGAIN) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }
    struct gb_popup_policy ppol = {.width = 200,
                                   .height = 120,
                                   .rules = GB_POPUP_AUTO_EDGE | (GB_POPUP_AUTO_EDGE << 4) |
                                            GB_POPUP_GRAB | GB_POPUP_REACTIVE};
    struct gb_surface_config pcfg = cfg;
    pcfg.autohide = false;
    pcfg.auto_exclusive_mode = 0;
    pcfg.exclusive_edge = 0;
    pcfg.exclusive_zone = 0;
    pcfg.width = 200;
    pcfg.height = 120;
    pcfg.preferred_width = 200;
    pcfg.preferred_height = 120;
    struct gb_surface *popup = nullptr;
    CHECK(gb_surface_popup_create(&popup, h.shell, surf, ticket, &pcfg, ppol,
                                  (struct gb_sp120_rect){10 * 120, 2 * 120, 50 * 120, 32 * 120}) ==
          0);
    gb_popup_ticket_release(&ticket);

    /* Leave parent bar while child popup is open -> autohide MUST stay held open! */
    wl_pointer_send_leave(W.pointer, 6, W.surfaces[0].res);
    wl_pointer_send_frame(W.pointer);
    uint64_t hold_until = test_now() + 50'000'000;
    while (test_now() < hold_until)
        harness_pump(&h, 5'000'000);
    CHECK(W.surfaces[0].margins[0] == 0 && W.surfaces[0].exclusive_zone == 34);

    /* Close child popup -> parent bar retracts after hide_delay! */
    CHECK(gb_surface_close(popup) == 0);
    while (gb_surface_destroy(&popup) == -EBUSY) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }
    while (W.surfaces[0].margins[0] != -33) {
        CHECK(test_now() < end);
        harness_pump(&h, 5'000'000);
    }
    CHECK(W.surfaces[0].exclusive_zone == 0);

    CHECK(gb_surface_buffer_destroy(&buf) == 0);
    CHECK(gb_surface_close(surf) == 0);
    while (gb_surface_destroy(&surf) == -EBUSY) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }
    gb_output_effective_destroy(&eff);
    gb_glob_workspace_destroy(&ws);
    gb_declarations_destroy(&decl);
    harness_stop(&h);
}

/* ---- 2. Hover cursor shapes, interactive rects, drag capture, resize, touch, tablet, clipboard
 * ---- */
static void test_input_devices_drag_resize_and_clipboard(void)
{
    struct client_harness h = {};
    harness_start(&h);
    CHECK(gb_shell_pointer_start(h.shell, 1 << 20) == 0);
    CHECK(gb_shell_attach_clipboard(h.shell, h.reactor, 500) == 0);

    struct gb_epoch_allocator kb_epochs;
    gb_epoch_init(&kb_epochs, 100);
    struct gb_keyboard_limits kblim = gb_keyboard_default_limits();
    struct gb_keyboards *keyboards = nullptr;

    /* Build a real 4-box scene:
     * [0..100]: passive text -> cursor DEFAULT (1), excluded from interactive rects
     * [100..220]: drag slider (press, motion, release, click) -> cursor POINTER (4)
     * [220..340]: editable text-commit box -> cursor TEXT (9)
     * [340..460]: explicit cursor="grab" box -> cursor GRAB (16) */
    const char *kdl = "schema 1\n"
                      "provider p module=p.wasm\n"
                      "view main layout=row {\n"
                      "    actions {\n"
                      "        resize provider=p action=on_resize {\n"
                      "            args {\n"
                      "                w @event=width\n"
                      "                h @event=height\n"
                      "                cols @event=columns\n"
                      "                rows @event=rows\n"
                      "            }\n"
                      "        }\n"
                      "    }\n"
                      "    text passive { style width=100 height=34 }\n"
                      "    text slider {\n"
                      "        style width=120 height=34\n"
                      "        actions {\n"
                      "            press provider=p action=drag_press { args { x @event=x } }\n"
                      "            motion provider=p action=drag_move {\n"
                      "                args {\n"
                      "                    x @event=x\n"
                      "                    nx @event=normalized_x\n"
                      "                }\n"
                      "            }\n"
                      "            release provider=p action=drag_rel { args { x @event=x } }\n"
                      "            click provider=p action=drag_click { args { x @event=x } }\n"
                      "        }\n"
                      "    }\n"
                      "    text input ime_cursor=end {\n"
                      "        style width=120 height=34\n"
                      "        actions { text-commit provider=p action=commit_txt { args { text "
                      "@event=text } } }\n"
                      "    }\n"
                      "    text handle cursor=grab { style width=120 height=34 }\n"
                      "}\n"
                      "output view=main keyboard=on-demand color_policy=compositor-default "
                      "input_region=interactive\n";

    struct gb_declarations *decl = style_compile(kdl);
    struct gb_epoch_allocator scene_epochs;
    gb_epoch_init(&scene_epochs, 1);
    struct gb_view_program *vprog = nullptr;
    CHECK(gb_view_program_create(&vprog, decl, 1 << 24, nullptr) == 0);
    struct gb_view_input vinputs[4] = {{.owner = 77}, {.owner = 77}, {.owner = 77}, {.owner = 77}};
    uint32_t nsrc = gb_view_program_sources(vprog);
    struct gb_view_state *vstate = nullptr;
    CHECK(gb_view_state_create(&vstate, vprog, 0, &scene_epochs, 1 << 24) == 0);
    CHECK(gb_view_state_begin(vstate, nsrc ? vinputs : nullptr, nsrc) == 0);
    while (gb_view_state_progress(vstate, 1024) == 0) {
    }
    struct gb_view_snapshot *vsnap = gb_view_state_snapshot(vstate);

    struct gb_style_engine *seng = nullptr;
    struct gb_style_sheet *sheet = nullptr;
    struct gb_box_tree *btree = nullptr;
    struct gb_presentation_program *pprog = nullptr;
    struct gb_text_budget *tbud = nullptr;
    struct gb_presentation_state *pstate = nullptr;
    struct gb_style_error sterr = {};
    CHECK(gb_style_engine_create(&seng, decl, nullptr, 0, 1 << 22) == 0);
    CHECK(gb_style_sheet_prepare(seng, vsnap, &sheet, &sterr) == 0);
    CHECK(gb_box_tree_prepare(sheet, 1 << 20, &btree, &sterr) == 0);
    CHECK(gb_presentation_program_create(&pprog, btree, vsnap, 1 << 22, &sterr) == 0);
    CHECK(gb_text_budget_create(&tbud, 1 << 20) == 0);
    CHECK(gb_presentation_state_create(&pstate, pprog, &scene_epochs, tbud, 4096, 1 << 22) == 0);
    CHECK(gb_presentation_begin(pstate, vsnap) == 0);
    while (gb_presentation_progress(pstate, 256) == 0) {
    }
    struct gb_presentation_snapshot *psnap = gb_presentation_capture(pstate);
    CHECK(psnap != nullptr);

    struct gb_scene_image_source isrc = gb_presentation_image_source(psnap);
    int sfd = -1;
    CHECK(gb_scene_image_prepare(&sfd, &isrc, 1, 1, 1 << 20, nullptr) == 0);
    struct gb_scene_image *simg = nullptr;
    CHECK(gb_scene_image_map(&simg, sfd, 1 << 20, nullptr) == 0);
    close(sfd);

    struct gb_geometry_state *gstate = nullptr;
    CHECK(gb_geometry_state_create(&gstate, gb_scene_image_layout(simg), 1 << 22) == 0);
    CHECK(gb_geometry_begin(gstate, nullptr, 640.0, 34.0, GB_LAYOUT_SCALE_1X) == 0);
    for (;;) {
        struct gb_geometry_query q;
        int gr = gb_geometry_progress(gstate, 256, &q);
        CHECK(gr >= 0);
        if (gr == 2)
            break;
        if (gr == 1) {
            struct gb_geometry_measurement m = {.content = {{16.0, 40.0, 40.0}, {16.0, 16.0, 16.0}},
                                                .baseline = {0.0, 12.0}};
            CHECK(gb_geometry_answer(gstate, &q, &m) == 0);
        }
    }
    struct gb_geometry_frame *gf = gb_geometry_snapshot(gstate);
    gb_geometry_state_destroy(&gstate);

    struct gb_paint_source psrc = gb_scene_image_paint(simg);
    psrc.hit_test = true;
    struct gb_paint_frame *pf = nullptr;
    CHECK(gb_paint_prepare(gf, &psrc, 1, 1, 1 << 20, &pf, nullptr) == 0);
    int hfd = -1;
    CHECK(gb_hit_image_prepare(&hfd, pf, 1, GB_HIT_ORDERED, 1 << 22) == 0);
    struct gb_hit_context hctx = {.scene = 1,
                                  .geometry = 1,
                                  .sources = gb_presentation_source_count(psnap),
                                  .boxes = gb_presentation_box_count(psnap),
                                  .width = 640.0,
                                  .height = 34.0};
    struct gb_hit_image *hits = nullptr;
    CHECK(gb_hit_image_map(&hits, hfd, &hctx, 1 << 22) == 0);
    close(hfd);

    struct gb_input *inp = nullptr;
    struct gb_dashboard *dummy_dash = (struct gb_dashboard *)&h;
    CHECK(gb_input_create(&inp, h.shell, dummy_dash, 1 << 20, 1 << 22) == 0);
    CHECK(gb_keyboards_create(&keyboards, h.reactor, &kb_epochs, "/nonexistent/gaybar-keyboard",
                              &kblim, gb_input_key, inp) == 0);
    h.keyboards = keyboards;
    CHECK(gb_shell_attach_keyboards(h.shell, keyboards, 65536) == 0);

    struct gb_output_identity oid = {.name = GB_BYTES_LITERAL("DP-1")};
    struct gb_glob_workspace *ws = nullptr;
    struct gb_output_effective eff = {};
    CHECK(gb_declarations_resolve(decl, GB_BYTES_LITERAL("main"), &oid, &ws, 1 << 20, &eff) == 0);
    struct gb_surface_config cfg;
    CHECK(gb_output_surface_config(&eff, &cfg) == 0);
    struct gb_output_info oi;
    CHECK(gb_shell_output(h.shell, 0, &oi) == 0);
    struct gb_surface *surf = nullptr;
    CHECK(gb_surface_create(&surf, h.shell, oi.identity, &cfg) == 0);

    struct gb_surface_buffer *buf = commit_solid_frame(&h, surf, 0);
    struct gb_surface_status sst;
    CHECK(gb_surface_get_status(surf, &sst) == 0);

    struct gb_input_snapshot *isnap = nullptr;
    CHECK(gb_input_snapshot_create(inp, psnap, hits, sst.committed_content, sst.geometry.geometry,
                                   &isnap) == 0);
    struct gb_pointer_source ptr_src = {&isnap, gb_input_capture, gb_input_same_key_target,
                                        gb_input_text_target};
    CHECK(gb_surface_pointer_source(surf, &ptr_src) == 0);

    /* Interactive input_region rects: 3 interactive children ([100..220], [220..340], [340..460]),
     * plus root node (which has actions.resize); passive [0..100] has no own rect! */
    struct gb_sp120_rect *rects = nullptr;
    uint32_t rect_count = 0;
    CHECK(gb_input_snapshot_interactive_rects(isnap, &rects, &rect_count) == 0);
    CHECK(rect_count == 4);
    CHECK(gb_surface_set_input_rects(surf, rects, rect_count) == 0);
    free(rects);

    uint64_t end = test_deadline();
    while (!W.pointer || !W.touch || !W.tablet_seat || !W.data_device || !W.ime || !W.keyboard) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }

    /* Check GB_TRIGGER_RESIZE dispatch! */
    captured_action_count = 0;
    CHECK(gb_input_resize(inp, isnap, 720, 440) == 1);
    while (captured_action_count < 1) {
        CHECK(test_now() < end);
        CHECK(pump_input(inp) >= 0);
    }
    CHECK(!strcmp(captured_actions[0].name, "on_resize") && captured_actions[0].has_w &&
          fabs(captured_actions[0].width - 640.0) < 1e-6 && captured_actions[0].has_h &&
          fabs(captured_actions[0].height - 34.0) < 1e-6 && captured_actions[0].has_cols &&
          captured_actions[0].columns > 0 && captured_actions[0].has_rows &&
          captured_actions[0].rows > 0);

    /* Check hover cursor shapes across passive (1), slider (4), text-commit (9), grab (16)! */
    wl_pointer_send_enter(W.pointer, 10, W.surfaces[0].res, 50 * 256, 16 * 256);
    wl_pointer_send_frame(W.pointer);
    while (W.pointer_shape_count == 0) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
        CHECK(pump_input(inp) >= 0);
    }
    CHECK(W.pointer_shape == GB_CURSOR_SHAPE_DEFAULT);

    wl_pointer_send_motion(W.pointer, 11, 150 * 256, 16 * 256);
    wl_pointer_send_frame(W.pointer);
    while (W.pointer_shape != GB_CURSOR_SHAPE_POINTER) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
        CHECK(pump_input(inp) >= 0);
    }

    wl_pointer_send_motion(W.pointer, 12, 260 * 256, 16 * 256);
    wl_pointer_send_frame(W.pointer);
    while (W.pointer_shape != GB_CURSOR_SHAPE_TEXT) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
        CHECK(pump_input(inp) >= 0);
    }

    wl_pointer_send_motion(W.pointer, 13, 380 * 256, 16 * 256);
    wl_pointer_send_frame(W.pointer);
    while (W.pointer_shape != 16u) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
        CHECK(pump_input(inp) >= 0);
    }

    /* Check pointer drag capture outside slider [100..220] & off-target release cancelling click!
     */
    captured_action_count = 0;
    wl_pointer_send_motion(W.pointer, 14, 160 * 256, 16 * 256);
    wl_pointer_send_button(W.pointer, 15, 15, 0x110, 1);
    wl_pointer_send_frame(W.pointer);
    wl_pointer_send_motion(W.pointer, 16, 40 * 256, 16 * 256); /* x = -60 (< 0!) */
    wl_pointer_send_frame(W.pointer);
    wl_pointer_send_motion(W.pointer, 17, 520 * 256, 16 * 256); /* x = +420 (> 120!) */
    wl_pointer_send_button(W.pointer, 18, 18, 0x110, 0);        /* release off-target! */
    wl_pointer_send_frame(W.pointer);

    while (captured_action_count < 5) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
        CHECK(pump_input(inp) >= 0);
    }
    for (unsigned i = 0; i < 4; ++i) {
        harness_pump(&h, 500'000);
        CHECK(pump_input(inp) >= 0);
    }
    /* hover motion onto slider + press + 2 captured out-of-bounds motions + release; NO click! */
    CHECK(captured_action_count == 5);
    CHECK(!strcmp(captured_actions[0].name, "drag_move") &&
          fabs(captured_actions[0].x - 60.0) < 1e-6);
    CHECK(!strcmp(captured_actions[1].name, "drag_press") &&
          fabs(captured_actions[1].x - 60.0) < 1e-6);
    CHECK(!strcmp(captured_actions[2].name, "drag_move") &&
          fabs(captured_actions[2].x - (-60.0)) < 1e-6 && captured_actions[2].nx < 0.0);
    CHECK(!strcmp(captured_actions[3].name, "drag_move") &&
          fabs(captured_actions[3].x - 420.0) < 1e-6 && captured_actions[3].nx > 3.0);
    CHECK(!strcmp(captured_actions[4].name, "drag_rel") &&
          fabs(captured_actions[4].x - 420.0) < 1e-6);

    /* Check wl_touch multi-touch tap + motion + up! */
    captured_action_count = 0;
    wl_touch_send_down(W.touch, 20, 20, W.surfaces[0].res, 0, 130 * 256, 16 * 256);
    wl_touch_send_motion(W.touch, 21, 0, 190 * 256, 16 * 256);
    wl_touch_send_up(W.touch, 22, 22, 0);
    wl_touch_send_frame(W.touch);
    while (captured_action_count < 4) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
        CHECK(pump_input(inp) >= 0);
    }
    CHECK(!strcmp(captured_actions[0].name, "drag_press") &&
          !strcmp(captured_actions[1].name, "drag_move") &&
          !strcmp(captured_actions[2].name, "drag_rel") &&
          !strcmp(captured_actions[3].name, "drag_click"));

    /* Check zwp_tablet_manager_v2: tablet, pad+group+ring+strip, tool proximity, tip click &
     * cursor! */
    W.tablet_dev = wl_resource_create(W.client, &zwp_tablet_v2_interface, 1, 0);
    wl_resource_set_implementation(W.tablet_dev, &srv_tdev_impl, &W.tablet_dev, clear_res_ptr);
    zwp_tablet_seat_v2_send_tablet_added(W.tablet_seat, W.tablet_dev);
    zwp_tablet_v2_send_name(W.tablet_dev, "Wacom Wave2");
    zwp_tablet_v2_send_done(W.tablet_dev);

    W.tablet_pad = wl_resource_create(W.client, &zwp_tablet_pad_v2_interface, 1, 0);
    wl_resource_set_implementation(W.tablet_pad, &srv_tpad_impl, &W.tablet_pad, clear_res_ptr);
    zwp_tablet_seat_v2_send_pad_added(W.tablet_seat, W.tablet_pad);
    W.pad_group = wl_resource_create(W.client, &zwp_tablet_pad_group_v2_interface, 1, 0);
    wl_resource_set_implementation(W.pad_group, &srv_tgrp_impl, &W.pad_group, clear_res_ptr);
    zwp_tablet_pad_v2_send_group(W.tablet_pad, W.pad_group);
    W.pad_ring = wl_resource_create(W.client, &zwp_tablet_pad_ring_v2_interface, 1, 0);
    wl_resource_set_implementation(W.pad_ring, &srv_tring_impl, &W.pad_ring, clear_res_ptr);
    zwp_tablet_pad_group_v2_send_ring(W.pad_group, W.pad_ring);
    W.pad_strip = wl_resource_create(W.client, &zwp_tablet_pad_strip_v2_interface, 1, 0);
    wl_resource_set_implementation(W.pad_strip, &srv_tstrip_impl, &W.pad_strip, clear_res_ptr);
    zwp_tablet_pad_group_v2_send_strip(W.pad_group, W.pad_strip);
    zwp_tablet_pad_group_v2_send_done(W.pad_group);
    zwp_tablet_pad_v2_send_done(W.tablet_pad);

    W.tablet_tool = wl_resource_create(W.client, &zwp_tablet_tool_v2_interface, 1, 0);
    wl_resource_set_implementation(W.tablet_tool, &srv_ttool_impl, &W.tablet_tool, clear_res_ptr);
    zwp_tablet_seat_v2_send_tool_added(W.tablet_seat, W.tablet_tool);
    zwp_tablet_tool_v2_send_type(W.tablet_tool, ZWP_TABLET_TOOL_V2_TYPE_PEN);
    zwp_tablet_tool_v2_send_done(W.tablet_tool);

    while (!W.tool_cursor) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }

    captured_action_count = 0;
    zwp_tablet_tool_v2_send_proximity_in(W.tablet_tool, 30, W.tablet_dev, W.surfaces[0].res);
    zwp_tablet_tool_v2_send_motion(W.tablet_tool, 140 * 256, 16 * 256);
    zwp_tablet_tool_v2_send_down(W.tablet_tool, 31);
    zwp_tablet_tool_v2_send_frame(W.tablet_tool, 300);
    while (captured_action_count < 1 || W.tool_shape != GB_CURSOR_SHAPE_POINTER) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
        CHECK(pump_input(inp) >= 0);
    }

    zwp_tablet_tool_v2_send_up(W.tablet_tool);
    zwp_tablet_tool_v2_send_proximity_out(W.tablet_tool);
    zwp_tablet_tool_v2_send_frame(W.tablet_tool, 310);

    while (captured_action_count < 3) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
        CHECK(pump_input(inp) >= 0);
    }
    CHECK(!strcmp(captured_actions[0].name, "drag_press") &&
          !strcmp(captured_actions[1].name, "drag_rel") &&
          !strcmp(captured_actions[2].name, "drag_click"));

    /* Remove tablet devices cleanly */
    zwp_tablet_pad_v2_send_removed(W.tablet_pad);
    zwp_tablet_v2_send_removed(W.tablet_dev);
    zwp_tablet_tool_v2_send_removed(W.tablet_tool);
    while (W.tablet_pad || W.tablet_dev || W.tablet_tool) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }

    /* Check Wayland clipboard: outbound non-blocking io_uring copy + invalid UTF-8 rejection! */
    const uint8_t bad_utf8[] = {0xff, 0xfe};
    CHECK(gb_shell_set_selection(h.shell, 0, bad_utf8, sizeof(bad_utf8)) == -EILSEQ);

    const char *copy_str = "gaybar-wave2-clipboard-payload";
    CHECK(gb_shell_set_selection(h.shell, 0, (const uint8_t *)copy_str,
                                 (uint32_t)strlen(copy_str)) == 0);
    while (!W.selection_source) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }
    int cpipe[2];
    CHECK(pipe2(cpipe, O_CLOEXEC | O_NONBLOCK) == 0);
    wl_data_source_send_send(W.selection_source, "text/plain;charset=utf-8", cpipe[1]);
    close(cpipe[1]);
    char copy_read[64] = {};
    size_t copy_got = 0;
    for (;;) {
        harness_pump(&h, 1'000'000);
        ssize_t n = read(cpipe[0], copy_read + copy_got, sizeof(copy_read) - 1 - copy_got);
        if (n > 0)
            copy_got += (size_t)n;
        else if (n == 0)
            break;
        else
            CHECK(errno == EAGAIN);
        CHECK(test_now() < end);
    }
    close(cpipe[0]);
    CHECK(copy_got == strlen(copy_str) && !strcmp(copy_read, copy_str));

    /* Check Wayland clipboard: inbound non-blocking io_uring paste into focused text-commit! */
    struct wl_array empty_keys;
    wl_array_init(&empty_keys);
    wl_keyboard_send_enter(W.keyboard, 40, W.surfaces[0].res, &empty_keys);
    wl_array_release(&empty_keys);

    W.active_offer = wl_resource_create(W.client, &wl_data_offer_interface, 3, 0);
    wl_resource_set_implementation(W.active_offer, &srv_doffer_impl, &W.active_offer,
                                   clear_res_ptr);
    wl_data_device_send_data_offer(W.data_device, W.active_offer);
    wl_data_offer_send_offer(W.active_offer, "text/plain;charset=utf-8");
    wl_data_device_send_selection(W.data_device, W.active_offer);
    harness_pump(&h, 1'000'000);

    captured_action_count = 0;
    int paste_rc;
    while ((paste_rc = gb_shell_paste_selection(h.shell, 0)) == -ENOENT || paste_rc == -ENODATA) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }
    CHECK(paste_rc == 0);
    while (W.offer_receive_fd < 0) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }
    CHECK(!strcmp(W.offer_receive_mime, "text/plain;charset=utf-8"));
    const char *paste_str = "pasted-via-io_uring";
    CHECK(write(W.offer_receive_fd, paste_str, strlen(paste_str)) == (ssize_t)strlen(paste_str));
    close(W.offer_receive_fd);
    W.offer_receive_fd = -1;

    while (captured_action_count < 1) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
        CHECK(gb_keyboards_progress(keyboards, 32) >= 0);
        CHECK(pump_input(inp) >= 0);
    }
    CHECK(!strcmp(captured_actions[0].name, "commit_txt") && captured_actions[0].has_text &&
          !strcmp(captured_actions[0].text, paste_str));

    /* Clean teardown */
    CHECK(gb_surface_pointer_source(surf, nullptr) == 0);
    gb_input_snapshot_release(isnap);
    gb_input_stop(inp);
    while (!gb_input_closed(inp))
        CHECK(pump_input(inp) >= 0);
    CHECK(gb_input_destroy(&inp) == 0);

    CHECK(gb_surface_buffer_destroy(&buf) == 0);
    CHECK(gb_surface_close(surf) == 0);
    while (gb_surface_destroy(&surf) == -EBUSY) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }

    harness_stop(&h);
    CHECK(gb_keyboards_destroy(&keyboards) == 0);

    gb_hit_image_release(hits);
    gb_paint_frame_release(pf);
    gb_geometry_frame_release(gf);
    gb_scene_image_release(simg);
    gb_presentation_snapshot_release(psnap);
    gb_presentation_state_destroy(&pstate);
    gb_text_budget_release(tbud);
    gb_presentation_program_release(pprog);
    gb_box_tree_release(btree);
    gb_style_sheet_release(sheet);
    gb_style_engine_destroy(&seng);
    gb_view_snapshot_release(vsnap);
    gb_view_state_destroy(&vstate);
    gb_view_program_release(vprog);
    gb_output_effective_destroy(&eff);
    gb_glob_workspace_destroy(&ws);
    gb_declarations_destroy(&decl);
}

/* ---- 3. Dashboard scope = "seat" & GWP1 / console_spans provider model ---- */
static void test_seat_scope_and_gwp1(void)
{
    const char *kdl = "schema 1\n"
                      "provider seat_ws module=seat_ws.wasm scope=seat start=on-demand\n"
                      "view main layout=row { provider seat_ws { config table=console_spans } }\n"
                      "output view=main\n";

    struct gb_declarations *decl = style_compile(kdl);
    struct gb_ring_config rcfg = gb_ring_default_config();
    struct gb_ring_diagnostic rdiag;
    struct gb_reactor *reactor = nullptr;
    CHECK(gb_reactor_create(&reactor, &rcfg, &rdiag) == 0);

    struct gb_epoch_allocator epochs;
    gb_epoch_init(&epochs, 10);
    struct gb_dashboard_options dopts = {
        .modules = {.compiler = "/nonexistent/compiler",
                    .worker = "/nonexistent/worker",
                    .preparer = "/nonexistent/prepare",
                    .config_directory = -1,
                    .bundle_directory = -1,
                    .cache_directory = -1,
                    .file_parallelism = 1,
                    .allocation_budget = 4u << 20,
                    .service_budget = 4u << 20},
        .module_budget = {.instances = 8, .service_bytes = 16u << 20, .wasm_bytes = 64u << 20},
        .registry_bytes = 1u << 20,
        .view_bytes = 4u << 20,
        .text_bytes = 1u << 20,
        .output_bytes = 65536,
        .starting_limit = 4,
        .timeout_ns = 1'000'000'000};

    struct gb_dashboard *dash = nullptr;
    /* Previously returned -ENOTSUP when any provider declared scope = "seat"! */
    CHECK(gb_dashboard_start(&dash, reactor, decl, &epochs, &dopts) == 0);
    uint64_t out_ctx = 0, seat_ctx = 0;
    CHECK(gb_dashboard_output_open(dash, &out_ctx) == 0 && out_ctx != 0);
    CHECK(gb_dashboard_seat_open(dash, &seat_ctx) == 0 && seat_ctx != 0 && seat_ctx != out_ctx);

    uint32_t active_prov = 99;
    CHECK(gb_dashboard_inspect_providers(dash, nullptr, nullptr, &active_prov) == 0 &&
          active_prov == 0);

    CHECK(gb_dashboard_seat_close(dash, seat_ctx) == 0);
    CHECK(gb_dashboard_output_close(dash, out_ctx) == 0);
    CHECK(gb_dashboard_stop(dash) == 0);
    while (!gb_dashboard_closed(dash))
        CHECK(gb_dashboard_progress(dash) >= 0);
    CHECK(gb_dashboard_destroy(&dash) == 0);
    CHECK(gb_reactor_destroy(&reactor) == 0);
    gb_declarations_destroy(&decl);
}

struct scroll_capture {
    uint64_t surface, node;
    double x, y;
    uint32_t count;
};
static struct scroll_capture last_scroll;
static int capture_scroll_cb(void *owner, uint64_t surface, uint64_t view_node, double sx,
                             double sy)
{
    (void)owner;
    last_scroll = (struct scroll_capture){surface, view_node, sx, sy, last_scroll.count + 1u};
    return 0;
}

/* ---- 4. Wave-3 GB_COLOR_AUTO, zxdg_output_v1, diagnose_missing & scroll input ---- */
static void test_wave3_color_auto_xdg_output_and_scroll(void)
{
    struct client_harness h = {};
    harness_start(&h);
    gb_shell_request_output_layout(h.shell);
    CHECK(gb_shell_pointer_start(h.shell, 1 << 20) == 0);

    /* Verify gb_shell_diagnose_missing names unadvertised wp_color_manager_v1 & linux-dmabuf */
    char missing[512] = {};
    CHECK(gb_shell_diagnose_missing(h.shell, GB_SHELL_COLOR | GB_SHELL_DMABUF, missing,
                                    sizeof(missing)) == 2);
    CHECK(strstr(missing, "wp_color_manager_v1") != nullptr &&
          strstr(missing, "zwp_linux_dmabuf_v1") != nullptr);

    /* Pump until zxdg_output_v1 populates layout_name and layout_description */
    uint64_t end = test_deadline();
    struct gb_output_info oi = {};
    for (;;) {
        CHECK(gb_shell_output(h.shell, 0, &oi) == 0);
        if (oi.layout_name && oi.layout_description)
            break;
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }
    CHECK(!strcmp(oi.layout_name, "XDG-DP-1") &&
          !strcmp(oi.layout_description, "Studio DELL U2723QE") && oi.logical_position &&
          oi.logical_x == 100 && oi.logical_y == 200);

    /* Build a vertical scroll container (height=34, content=3*34=102 -> max_scroll_y=68)
     * on an output rule using color_policy='auto' and exclusive_zone='auto' matched via alias! */
    const char *kdl = "schema 1\n"
                      "alias dell description=\"*DELL*\"\n"
                      "view main layout=scroll {\n"
                      "    style width=100 height=34\n"
                      "    text item-a { style width=100 height=34 }\n"
                      "    text item-b { style width=100 height=34 }\n"
                      "    text item-c { style width=100 height=34 }\n"
                      "}\n"
                      "output alias=dell view=main color_policy=auto exclusive_zone=auto\n";

    struct gb_declarations *decl = style_compile(kdl);
    struct gb_epoch_allocator scene_epochs;
    gb_epoch_init(&scene_epochs, 1);
    struct gb_view_program *vprog = nullptr;
    CHECK(gb_view_program_create(&vprog, decl, 1 << 24, nullptr) == 0);
    struct gb_view_state *vstate = nullptr;
    CHECK(gb_view_state_create(&vstate, vprog, 0, &scene_epochs, 1 << 24) == 0);
    CHECK(gb_view_state_begin(vstate, nullptr, 0) == 0);
    while (gb_view_state_progress(vstate, 1024) == 0) {
    }
    struct gb_view_snapshot *vsnap = gb_view_state_snapshot(vstate);

    struct gb_style_engine *seng = nullptr;
    struct gb_style_sheet *sheet = nullptr;
    struct gb_box_tree *btree = nullptr;
    struct gb_presentation_program *pprog = nullptr;
    struct gb_text_budget *tbud = nullptr;
    struct gb_presentation_state *pstate = nullptr;
    struct gb_style_error sterr = {};
    CHECK(gb_style_engine_create(&seng, decl, nullptr, 0, 1 << 22) == 0);
    CHECK(gb_style_sheet_prepare(seng, vsnap, &sheet, &sterr) == 0);
    CHECK(gb_box_tree_prepare(sheet, 1 << 20, &btree, &sterr) == 0);
    CHECK(gb_presentation_program_create(&pprog, btree, vsnap, 1 << 22, &sterr) == 0);
    CHECK(gb_text_budget_create(&tbud, 1 << 20) == 0);
    CHECK(gb_presentation_state_create(&pstate, pprog, &scene_epochs, tbud, 4096, 1 << 22) == 0);
    CHECK(gb_presentation_begin(pstate, vsnap) == 0);
    while (gb_presentation_progress(pstate, 256) == 0) {
    }
    struct gb_presentation_snapshot *psnap = gb_presentation_capture(pstate);
    CHECK(psnap != nullptr);

    struct gb_scene_image_source isrc = gb_presentation_image_source(psnap);
    int sfd = -1;
    CHECK(gb_scene_image_prepare(&sfd, &isrc, 1, 1, 1 << 20, nullptr) == 0);
    struct gb_scene_image *simg = nullptr;
    CHECK(gb_scene_image_map(&simg, sfd, 1 << 20, nullptr) == 0);
    close(sfd);

    struct gb_geometry_state *gstate = nullptr;
    CHECK(gb_geometry_state_create(&gstate, gb_scene_image_layout(simg), 1 << 22) == 0);
    CHECK(gb_geometry_begin(gstate, nullptr, 640.0, 34.0, GB_LAYOUT_SCALE_1X) == 0);
    for (;;) {
        struct gb_geometry_query q;
        int gr = gb_geometry_progress(gstate, 256, &q);
        CHECK(gr >= 0);
        if (gr == 2)
            break;
        if (gr == 1) {
            struct gb_geometry_measurement m = {.content = {{16.0, 40.0, 40.0}, {16.0, 16.0, 16.0}},
                                                .baseline = {0.0, 12.0}};
            CHECK(gb_geometry_answer(gstate, &q, &m) == 0);
        }
    }
    struct gb_geometry_frame *gf = gb_geometry_snapshot(gstate);
    gb_geometry_state_destroy(&gstate);

    struct gb_paint_source psrc = gb_scene_image_paint(simg);
    psrc.hit_test = true;
    struct gb_paint_frame *pf = nullptr;
    CHECK(gb_paint_prepare(gf, &psrc, 1, 1, 1 << 20, &pf, nullptr) == 0);
    int hfd = -1;
    CHECK(gb_hit_image_prepare(&hfd, pf, 1, GB_HIT_ORDERED, 1 << 22) == 0);
    struct gb_hit_context hctx = {.scene = 1,
                                  .geometry = 1,
                                  .sources = gb_presentation_source_count(psnap),
                                  .boxes = gb_presentation_box_count(psnap),
                                  .width = 640.0,
                                  .height = 34.0};
    struct gb_hit_image *hits = nullptr;
    CHECK(gb_hit_image_map(&hits, hfd, &hctx, 1 << 22) == 0);
    close(hfd);

    /* Resolve output via zxdg_output_v1 layout_description alias + GB_COLOR_AUTO fallback! */
    struct gb_output_identity oid = {
        .name = {(const uint8_t *)oi.name, (uint32_t)strlen(oi.name)},
        .description = {(const uint8_t *)oi.description, (uint32_t)strlen(oi.description)},
        .layout_name = {(const uint8_t *)oi.layout_name, (uint32_t)strlen(oi.layout_name)},
        .layout_description = {(const uint8_t *)oi.layout_description,
                               (uint32_t)strlen(oi.layout_description)}};
    struct gb_glob_workspace *ws = nullptr;
    struct gb_output_effective eff = {};
    CHECK(gb_declarations_resolve(decl, GB_BYTES_LITERAL("main"), &oid, &ws, 1 << 20, &eff) == 0);
    struct gb_surface_config cfg;
    CHECK(gb_output_surface_config(&eff, &cfg) == 0 && cfg.color_policy == GB_COLOR_AUTO);
    cfg.accepts_input = true;

    /* Omitting color_policy in KDL resolves to GB_COLOR_AUTO ("auto" default contract) */
    {
        struct gb_declarations *omitted_decl =
            style_compile("schema 1\nview main type=text text=ok\noutput view=main\n");
        struct gb_output_effective omitted_eff = {};
        CHECK(gb_declarations_resolve(omitted_decl, GB_BYTES_LITERAL("main"), &oid, &ws, 1 << 20,
                                      &omitted_eff) == 0);
        CHECK(omitted_eff.color_policy == GB_COLOR_AUTO);
        gb_output_effective_destroy(&omitted_eff);
        gb_declarations_destroy(&omitted_decl);
    }

    struct gb_surface *surf = nullptr;
    /* Compositor has NO wp_color_manager_v1 -> GB_COLOR_AUTO falls back seamlessly! */
    CHECK(gb_surface_create(&surf, h.shell, oi.identity, &cfg) == 0);
    struct gb_surface_buffer *buf = commit_solid_frame(&h, surf, 0);
    struct gb_surface_status sst;
    CHECK(gb_surface_get_status(surf, &sst) == 0);

    struct gb_input *inp = nullptr;
    struct gb_dashboard *dummy_dash = (struct gb_dashboard *)&h;
    CHECK(gb_input_create(&inp, h.shell, dummy_dash, 1 << 20, 1 << 22) == 0);
    memset(&last_scroll, 0, sizeof(last_scroll));
    gb_input_scrolls(inp, capture_scroll_cb, nullptr);

    struct gb_input_snapshot *isnap = nullptr;
    CHECK(gb_input_snapshot_create(inp, psnap, hits, sst.committed_content, sst.geometry.geometry,
                                   &isnap) == 0);
    struct gb_pointer_source ptr_src = {&isnap, gb_input_capture, gb_input_same_key_target,
                                        gb_input_text_target};
    CHECK(gb_surface_pointer_source(surf, &ptr_src) == 0);

    while (!W.pointer || !W.touch) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }

    /* 1. Discrete vertical wheel (+36.0) with duplicate axis in same frame deduplicated! */
    wl_pointer_send_enter(W.pointer, 10, W.surfaces[0].res, 20 * 256, 16 * 256);
    wl_pointer_send_axis_source(W.pointer, WL_POINTER_AXIS_SOURCE_WHEEL);
    wl_pointer_send_axis_value120(W.pointer, WL_POINTER_AXIS_VERTICAL_SCROLL, 120);
    wl_pointer_send_axis(W.pointer, 100, WL_POINTER_AXIS_VERTICAL_SCROLL, 15 * 256);
    wl_pointer_send_frame(W.pointer);
    while (last_scroll.count < 1) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
        CHECK(gb_input_progress(inp, 64) >= 0);
    }
    CHECK(fabs(last_scroll.x) < 1e-6 && fabs(last_scroll.y - 36.0) < 1e-6);

    /* 2. Smooth touchpad vertical axis (+200.0) -> clamps to max_scroll_y (68.0)! */
    wl_pointer_send_axis_source(W.pointer, WL_POINTER_AXIS_SOURCE_FINGER);
    wl_pointer_send_axis(W.pointer, 110, WL_POINTER_AXIS_VERTICAL_SCROLL, 200 * 256);
    wl_pointer_send_frame(W.pointer);
    while (last_scroll.count < 2) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
        CHECK(gb_input_progress(inp, 64) >= 0);
    }
    CHECK(fabs(last_scroll.y - 68.0) < 1e-6);

    /* 3. wl_touch drag down by 20px -> pans scroll_y from 68.0 back to 48.0! */
    wl_touch_send_down(W.touch, 20, 200, W.surfaces[0].res, 0, 20 * 256, 8 * 256);
    wl_touch_send_frame(W.touch);
    harness_pump(&h, 1'000'000);
    CHECK(gb_input_progress(inp, 64) >= 0);
    wl_touch_send_motion(W.touch, 210, 0, 20 * 256, 28 * 256);
    wl_touch_send_frame(W.touch);
    while (last_scroll.count < 3) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
        CHECK(gb_input_progress(inp, 64) >= 0);
    }
    CHECK(fabs(last_scroll.y - 48.0) < 1e-6);
    wl_touch_send_up(W.touch, 21, 220, 0);
    wl_touch_send_frame(W.touch);
    harness_pump(&h, 1'000'000);
    CHECK(gb_input_progress(inp, 64) >= 0);

    CHECK(gb_surface_pointer_source(surf, nullptr) == 0);
    gb_input_snapshot_release(isnap);
    gb_input_stop(inp);
    while (!gb_input_closed(inp))
        CHECK(gb_input_progress(inp, 64) >= 0);
    CHECK(gb_input_destroy(&inp) == 0);

    CHECK(gb_surface_buffer_destroy(&buf) == 0);
    CHECK(gb_surface_close(surf) == 0);
    while (gb_surface_destroy(&surf) == -EBUSY) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }
    harness_stop(&h);

    gb_hit_image_release(hits);
    gb_paint_frame_release(pf);
    gb_geometry_frame_release(gf);
    gb_scene_image_release(simg);
    gb_presentation_snapshot_release(psnap);
    gb_presentation_state_destroy(&pstate);
    gb_text_budget_release(tbud);
    gb_presentation_program_release(pprog);
    gb_box_tree_release(btree);
    gb_style_sheet_release(sheet);
    gb_style_engine_destroy(&seng);
    gb_view_snapshot_release(vsnap);
    gb_view_state_destroy(&vstate);
    gb_view_program_release(vprog);
    gb_output_effective_destroy(&eff);
    gb_glob_workspace_destroy(&ws);
    gb_declarations_destroy(&decl);
}

static struct wl_resource *v5_feedback_res;
static void srv_v5_fb_req(struct wl_client *c, struct wl_resource *m, uint32_t id,
                          struct wl_resource *s)
{
    (void)m;
    (void)s;
    static const struct zwp_linux_dmabuf_feedback_v1_interface impl = {.destroy = srv_destroy_res};
    v5_feedback_res = wl_resource_create(c, &zwp_linux_dmabuf_feedback_v1_interface, 5, id);
    CHECK(v5_feedback_res);
    wl_resource_set_implementation(v5_feedback_res, &impl, &v5_feedback_res, clear_res_ptr);
}
static const struct zwp_linux_dmabuf_v1_interface srv_v5_dmabuf_impl = {
    .destroy = srv_destroy_res, .get_surface_feedback = srv_v5_fb_req};
static void bind_v5_dmabuf(struct wl_client *c, void *d, uint32_t v, uint32_t id)
{
    (void)d;
    CHECK(v == 5);
    struct wl_resource *r = wl_resource_create(c, &zwp_linux_dmabuf_v1_interface, 5, id);
    CHECK(r);
    wl_resource_set_implementation(r, &srv_v5_dmabuf_impl, nullptr, nullptr);
}
static void srv_sync_surf_req(struct wl_client *c, struct wl_resource *m, uint32_t id,
                              struct wl_resource *s)
{
    (void)m;
    (void)s;
    static const struct wp_linux_drm_syncobj_surface_v1_interface impl = {.destroy =
                                                                              srv_destroy_res};
    struct wl_resource *r =
        wl_resource_create(c, &wp_linux_drm_syncobj_surface_v1_interface, 1, id);
    CHECK(r);
    wl_resource_set_implementation(r, &impl, nullptr, nullptr);
}
static const struct wp_linux_drm_syncobj_manager_v1_interface srv_sync_mgr_impl = {
    .destroy = srv_destroy_res, .get_surface = srv_sync_surf_req};
static void bind_sync_mgr(struct wl_client *c, void *d, uint32_t v, uint32_t id)
{
    (void)d;
    struct wl_resource *r =
        wl_resource_create(c, &wp_linux_drm_syncobj_manager_v1_interface, (int)v, id);
    CHECK(r);
    wl_resource_set_implementation(r, &srv_sync_mgr_impl, nullptr, nullptr);
}

static void test_dmabuf_v5_feedback(void)
{
    struct client_harness h = {};
    v5_feedback_res = nullptr;
    harness_start(&h);
    CHECK(wl_global_create(W.display, &zwp_linux_dmabuf_v1_interface, 5, nullptr, bind_v5_dmabuf));
    CHECK(wl_global_create(W.display, &wp_linux_drm_syncobj_manager_v1_interface, 1, nullptr,
                           bind_sync_mgr));
    wl_display_flush_clients(W.display);
    gb_shell_request_gpu(h.shell, false);

    uint64_t end = test_deadline();
    while (gb_shell_require(h.shell, GB_SHELL_DMABUF | GB_SHELL_SYNCOBJ) != 0) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }

    struct gb_output_info oi;
    CHECK(gb_shell_output(h.shell, 0, &oi) == 0);
    struct gb_surface_config cfg = {.color_policy = GB_COLOR_COMPOSITOR_DEFAULT,
                                    .height = 34,
                                    .preferred_width = 640,
                                    .preferred_height = 34,
                                    .anchors = 13,
                                    .layer = 2,
                                    .namespace = "gaybar-v5-dmabuf"};
    struct gb_surface *surf = nullptr;
    CHECK(gb_surface_create(&surf, h.shell, oi.identity, &cfg) == 0);

    struct gb_gpu_capture_pool *cpool = nullptr;
    CHECK(gb_gpu_capture_pool_create(&cpool, 65536) == 0);
    struct gb_dmabuf_view *dview = nullptr;
    CHECK(gb_dmabuf_view_create(&dview, surf, cpool, 4096) == 0);
    while (!v5_feedback_res) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }
    const struct gb_gpu_capture *cap = gb_dmabuf_view_feedback(dview);
    CHECK(cap != nullptr);

    int tfd = memfd_create("v5-format-table", MFD_CLOEXEC);
    uint32_t pair_entry[] = {0x34325241, 0, 0, 0};
    CHECK(tfd >= 0 && write(tfd, pair_entry, sizeof(pair_entry)) == sizeof(pair_entry));
    zwp_linux_dmabuf_feedback_v1_send_format_table(v5_feedback_res, tfd, sizeof(pair_entry));
    close(tfd);

    dev_t dev = 42;
    uint16_t idx = 0;
    struct wl_array dev_arr = {sizeof(dev), sizeof(dev), &dev};
    struct wl_array idx_arr = {sizeof(idx), sizeof(idx), &idx};

    /* 1. Valid v5 feedback: main_device + scanout tranche (1) + general tranche (0 -> SAMPLING) */
    zwp_linux_dmabuf_feedback_v1_send_main_device(v5_feedback_res, &dev_arr);
    zwp_linux_dmabuf_feedback_v1_send_tranche_target_device(v5_feedback_res, &dev_arr);
    zwp_linux_dmabuf_feedback_v1_send_tranche_flags(v5_feedback_res, 1);
    zwp_linux_dmabuf_feedback_v1_send_tranche_formats(v5_feedback_res, &idx_arr);
    zwp_linux_dmabuf_feedback_v1_send_tranche_done(v5_feedback_res);
    zwp_linux_dmabuf_feedback_v1_send_tranche_target_device(v5_feedback_res, &dev_arr);
    zwp_linux_dmabuf_feedback_v1_send_tranche_flags(v5_feedback_res, 0);
    zwp_linux_dmabuf_feedback_v1_send_tranche_formats(v5_feedback_res, &idx_arr);
    zwp_linux_dmabuf_feedback_v1_send_tranche_done(v5_feedback_res);
    zwp_linux_dmabuf_feedback_v1_send_done(v5_feedback_res);

    while (gb_gpu_capture_generation(cap) < 1) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }
    CHECK(gb_gpu_capture_error(cap) == 0);
    struct gb_gpu_batch *batch = gb_gpu_capture_latest((struct gb_gpu_capture *)cap);
    CHECK(batch != nullptr);
    struct gb_gpu_piece_view pv = gb_gpu_piece_view(gb_gpu_batch_first(batch));
    uint32_t seen_flags[2] = {}, nflags = 0;
    for (uint32_t off = GB_GPU_PACKET_HEADER; off + 8 <= pv.length;) {
        uint32_t kind = gb_get_u32(pv.bytes + off);
        uint32_t sz = gb_get_u32(pv.bytes + off + 4);
        if (kind == GB_GPU_FLAGS_EVENT && sz == 4 && nflags < 2)
            seen_flags[nflags++] = gb_get_u32(pv.bytes + off + 8);
        off += 8 + sz;
    }
    CHECK(nflags == 2 && seen_flags[0] == GB_GPU_SCANOUT && seen_flags[1] == GB_GPU_SAMPLING);
    gb_gpu_batch_release(batch);

    /* 2. Missing main_device on v5 -> -EPROTO */
    zwp_linux_dmabuf_feedback_v1_send_tranche_target_device(v5_feedback_res, &dev_arr);
    zwp_linux_dmabuf_feedback_v1_send_tranche_flags(v5_feedback_res, 0);
    zwp_linux_dmabuf_feedback_v1_send_tranche_formats(v5_feedback_res, &idx_arr);
    zwp_linux_dmabuf_feedback_v1_send_tranche_done(v5_feedback_res);
    zwp_linux_dmabuf_feedback_v1_send_done(v5_feedback_res);
    while (gb_gpu_capture_generation(cap) < 2) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }
    CHECK(gb_gpu_capture_error(cap) == -EPROTO);

    /* 3. Invalid v6 sampling=2 flag on v5 -> -EPROTO */
    zwp_linux_dmabuf_feedback_v1_send_main_device(v5_feedback_res, &dev_arr);
    zwp_linux_dmabuf_feedback_v1_send_tranche_target_device(v5_feedback_res, &dev_arr);
    zwp_linux_dmabuf_feedback_v1_send_tranche_flags(v5_feedback_res, 2);
    zwp_linux_dmabuf_feedback_v1_send_tranche_formats(v5_feedback_res, &idx_arr);
    zwp_linux_dmabuf_feedback_v1_send_tranche_done(v5_feedback_res);
    zwp_linux_dmabuf_feedback_v1_send_done(v5_feedback_res);
    while (gb_gpu_capture_generation(cap) < 3) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }
    CHECK(gb_gpu_capture_error(cap) == -EPROTO);

    /* 4. Subsequent valid v5 round recovers cleanly */
    zwp_linux_dmabuf_feedback_v1_send_main_device(v5_feedback_res, &dev_arr);
    zwp_linux_dmabuf_feedback_v1_send_tranche_target_device(v5_feedback_res, &dev_arr);
    zwp_linux_dmabuf_feedback_v1_send_tranche_flags(v5_feedback_res, 0);
    zwp_linux_dmabuf_feedback_v1_send_tranche_formats(v5_feedback_res, &idx_arr);
    zwp_linux_dmabuf_feedback_v1_send_tranche_done(v5_feedback_res);
    zwp_linux_dmabuf_feedback_v1_send_done(v5_feedback_res);
    while (gb_gpu_capture_generation(cap) < 4) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }
    CHECK(gb_gpu_capture_error(cap) == 0);

    CHECK(gb_dmabuf_view_destroy(&dview) == 0);
    gb_gpu_capture_pool_release(cpool);
    CHECK(gb_surface_close(surf) == 0);
    while (gb_surface_destroy(&surf) == -EBUSY) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }
    harness_stop(&h);
}

/* ---- 5. Wave-5 conditional actions, press-serial tickets & popup lifecycle ---- */
static struct gb_model *make_bool_model(const char *col0, bool v0, const char *col1, bool v1)
{
    struct gb_column_spec cols[2] = {
        {.name = {(const uint8_t *)col0, (uint32_t)strlen(col0)}, .kind = GB_VALUE_BOOL},
        {.name = {(const uint8_t *)col1, (uint32_t)strlen(col1)}, .kind = GB_VALUE_BOOL},
    };
    uint32_t n = col1 ? 2u : 1u, len = 0;
    CHECK(gb_model_size(cols, n, 1, 0, &len) == 0);
    uint8_t *raw = calloc(1, len);
    CHECK(raw);
    struct gb_write_column fields[2] = {};
    struct gb_model_writer w = {};
    CHECK(gb_model_write_begin(&w, raw, len, cols, fields, n, 1, 0, 1, 1) == 0);
    CHECK(gb_model_write_id(&w, 0, 0) == 0);
    CHECK(gb_model_write_bool(&w, 0, 0, v0) == 0);
    if (col1)
        CHECK(gb_model_write_bool(&w, 0, 1, v1) == 0);
    struct gb_model *m = nullptr;
    struct gb_model_error merr = {};
    CHECK(gb_model_prepare(&m, raw, len, &merr) == 0);
    free(raw);
    return m;
}

static struct gb_input_snapshot *
build_wave5_snapshot(struct gb_input *inp, struct gb_declarations *decl,
                     struct gb_view_program *vprog, uint32_t view_id, struct gb_model *items_m,
                     struct gb_model *menu_m, uint64_t content_rev, uint64_t geom_rev,
                     struct gb_presentation_snapshot **out_psnap, struct gb_hit_image **out_hits)
{
    struct gb_epoch_allocator epochs;
    gb_epoch_init(&epochs, 1);
    struct gb_view_state *vstate = nullptr;
    CHECK(gb_view_state_create(&vstate, vprog, view_id, &epochs, 1 << 24) == 0);
    uint32_t scount = gb_view_program_sources(vprog);
    struct gb_view_input vinputs[8] = {};
    CHECK(scount <= 8);
    for (uint32_t i = 0; i < scount; ++i) {
        struct gb_view_source_info sinfo = {};
        CHECK(gb_view_program_source(vprog, i, &sinfo) == 0);
        if (!sinfo.model)
            vinputs[i] = (struct gb_view_input){nullptr, 77, false};
        else if (sinfo.name.length == 5 && !memcmp(sinfo.name.data, "items", 5))
            vinputs[i] = (struct gb_view_input){items_m, 77, items_m == nullptr};
        else
            vinputs[i] = (struct gb_view_input){menu_m, 77, menu_m == nullptr};
    }
    CHECK(gb_view_state_begin(vstate, vinputs, scount) == 0);
    while (gb_view_state_progress(vstate, 1024) == 0) {
    }
    struct gb_view_snapshot *vsnap = gb_view_state_snapshot(vstate);

    struct gb_style_engine *seng = nullptr;
    struct gb_style_sheet *sheet = nullptr;
    struct gb_box_tree *btree = nullptr;
    struct gb_presentation_program *pprog = nullptr;
    struct gb_text_budget *tbud = nullptr;
    struct gb_presentation_state *pstate = nullptr;
    struct gb_style_error sterr = {};
    CHECK(gb_style_engine_create(&seng, decl, nullptr, 0, 1 << 22) == 0);
    CHECK(gb_style_sheet_prepare(seng, vsnap, &sheet, &sterr) == 0);
    CHECK(gb_box_tree_prepare(sheet, 1 << 20, &btree, &sterr) == 0);
    CHECK(gb_presentation_program_create(&pprog, btree, vsnap, 1 << 22, &sterr) == 0);
    CHECK(gb_text_budget_create(&tbud, 1 << 20) == 0);
    CHECK(gb_presentation_state_create(&pstate, pprog, &epochs, tbud, 4096, 1 << 22) == 0);
    CHECK(gb_presentation_begin(pstate, vsnap) == 0);
    while (gb_presentation_progress(pstate, 256) == 0) {
    }
    struct gb_presentation_snapshot *psnap = gb_presentation_capture(pstate);
    CHECK(psnap != nullptr);

    struct gb_scene_image_source isrc = gb_presentation_image_source(psnap);
    int sfd = -1;
    CHECK(gb_scene_image_prepare(&sfd, &isrc, 1, 1, 1 << 20, nullptr) == 0);
    struct gb_scene_image *simg = nullptr;
    CHECK(gb_scene_image_map(&simg, sfd, 1 << 20, nullptr) == 0);
    close(sfd);

    struct gb_geometry_state *gstate = nullptr;
    CHECK(gb_geometry_state_create(&gstate, gb_scene_image_layout(simg), 1 << 22) == 0);
    CHECK(gb_geometry_begin(gstate, nullptr, 640.0, 34.0, GB_LAYOUT_SCALE_1X) == 0);
    for (;;) {
        struct gb_geometry_query q;
        int gr = gb_geometry_progress(gstate, 256, &q);
        CHECK(gr >= 0);
        if (gr == 2)
            break;
        if (gr == 1) {
            struct gb_geometry_measurement m = {.content = {{32.0, 64.0, 64.0}, {16.0, 24.0, 24.0}},
                                                .baseline = {0.0, 12.0}};
            CHECK(gb_geometry_answer(gstate, &q, &m) == 0);
        }
    }
    struct gb_geometry_frame *gf = gb_geometry_snapshot(gstate);
    gb_geometry_state_destroy(&gstate);

    struct gb_paint_source psrc = gb_scene_image_paint(simg);
    psrc.hit_test = true;
    struct gb_paint_frame *pf = nullptr;
    CHECK(gb_paint_prepare(gf, &psrc, 1, 1, 1 << 20, &pf, nullptr) == 0);
    int hfd = -1;
    CHECK(gb_hit_image_prepare(&hfd, pf, 1, GB_HIT_ORDERED, 1 << 22) == 0);
    struct gb_hit_context hctx = {.scene = 1,
                                  .geometry = 1,
                                  .sources = gb_presentation_source_count(psnap),
                                  .boxes = gb_presentation_box_count(psnap),
                                  .width = 640.0,
                                  .height = 34.0};
    struct gb_hit_image *hits = nullptr;
    CHECK(gb_hit_image_map(&hits, hfd, &hctx, 1 << 22) == 0);
    close(hfd);

    struct gb_input_snapshot *isnap = nullptr;
    CHECK(gb_input_snapshot_create(inp, psnap, hits, content_rev, geom_rev, &isnap) == 0);

    gb_paint_frame_release(pf);
    gb_geometry_frame_release(gf);
    gb_scene_image_release(simg);
    gb_presentation_state_destroy(&pstate);
    gb_text_budget_release(tbud);
    gb_presentation_program_release(pprog);
    gb_box_tree_release(btree);
    gb_style_sheet_release(sheet);
    gb_style_engine_destroy(&seng);
    gb_view_snapshot_release(vsnap);
    gb_view_state_destroy(&vstate);

    *out_psnap = psnap;
    *out_hits = hits;
    return isnap;
}

struct wave5_popup_state {
    struct gb_input *inp;
    bool open;
    uint32_t opens, toggles, lifecycle_closes;
    struct gb_popup_launch last_launch;
    struct gb_popup_ticket *retained_ticket;
    struct gb_action_image *on_close_img;
    struct gb_input_snapshot *launch_snap;
    uint32_t on_close_action;
    uint64_t popup_surface_id;
};
static struct wave5_popup_state W5;

static int wave5_popup_cb(void *owner, struct gb_popup_launch *launch,
                          struct gb_popup_ticket **ticket)
{
    (void)owner;
    if (W5.open && W5.last_launch.action == launch->action) {
        W5.open = false;
        ++W5.toggles;
        if (W5.on_close_img) {
            gb_input_submit_prepared(W5.inp, W5.launch_snap, W5.last_launch.ordinal,
                                     W5.on_close_action, &W5.on_close_img);
        }
        gb_input_snapshot_release(W5.launch_snap);
        W5.launch_snap = nullptr;
        launch->opened_view = 0;
        return 0;
    }
    gb_popup_ticket_release(&W5.retained_ticket);
    W5.retained_ticket = *ticket;
    *ticket = nullptr;
    W5.last_launch = *launch;
    W5.open = true;
    ++W5.opens;
    const struct gb_declarations *decls = gb_view_program_declarations(launch->program);
    const struct gb_decl_action *pdecl = gb_declarations_action(decls, launch->action);
    if (pdecl && pdecl->popup_on_close != GB_SCHEMA_NONE) {
        CHECK(gb_input_prepare_close(W5.inp, launch->snapshot, launch->ordinal,
                                     pdecl->popup_on_close, &W5.on_close_img) == 0);
        W5.on_close_action = pdecl->popup_on_close;
        W5.launch_snap = launch->snapshot;
        gb_input_snapshot_acquire(W5.launch_snap);
    }
    launch->opened_view = 101;
    return 1;
}

static void wave5_lifecycle_cb(void *owner, uint64_t id, bool by_surface, int outcome)
{
    (void)owner;
    if (outcome < 0 && ((by_surface && id == W5.popup_surface_id) || (!by_surface && id == 101))) {
        ++W5.lifecycle_closes;
        W5.open = false;
        if (W5.on_close_img) {
            gb_input_submit_prepared(W5.inp, W5.launch_snap, W5.last_launch.ordinal,
                                     W5.on_close_action, &W5.on_close_img);
        }
        gb_input_snapshot_release(W5.launch_snap);
        W5.launch_snap = nullptr;
    }
}

static void test_wave5_conditional_actions_and_popup_lifecycle(void)
{
    const char *kdl =
        "schema 1\n"
        "provider p module=p.wasm\n"
        "view pop layout=row {\n"
        "    style width=200 height=34\n"
        "    text item {\n"
        "        style width=200 height=34\n"
        "        actions {\n"
        "            click {\n"
        "                - provider=p action=submenu-toggle close_popup=closes_menu {\n"
        "                    source provider=p table=menu row=0\n"
        "                    when field=is_submenu\n"
        "                }\n"
        "                - provider=p action=leaf-click close_popup=closes_menu { source "
        "provider=p table=menu row=0 }\n"
        "            }\n"
        "        }\n"
        "    }\n"
        "}\n"
        "view main layout=row {\n"
        "    style width=640 height=34\n"
        "    text tray {\n"
        "        style width=120 height=34\n"
        "        actions {\n"
        "            primary-press {\n"
        "                - popup=pop {\n"
        "                    when field=primary_opens_menu { source provider=p table=items row=0 "
        "}\n"
        "                    on_open provider=p action=menu-open\n"
        "                    on_close provider=p action=menu-close { source provider=p table=items "
        "row=0 }\n"
        "                    open_while field=open { source provider=p table=menu row=0 }\n"
        "                }\n"
        "            }\n"
        "            click { - provider=p action=activate { when field=primary_opens_menu "
        "negate=#true { source provider=p table=items row=0 } } }\n"
        "            secondary-press popup=pop { when field=has_menu { source provider=p "
        "table=items row=0 } }\n"
        "            secondary-click provider=p action=context-menu { args { serial @event=serial "
        "} }\n"
        "            middle-click popup=pop\n"
        "        }\n"
        "    }\n"
        "}\n"
        "output view=main\n";

    struct gb_declarations *decl = style_compile(kdl);
    struct gb_view_program *vprog = nullptr;
    CHECK(gb_view_program_create(&vprog, decl, 1 << 24, nullptr) == 0);

    /* Part A: Non-xdg_wm_base compositor (#159): secondary-press popup skipped, secondary-click
     * fires on button release with release serial 42, without setting popups_requested! */
    omit_xdg_wm_base = true;
    struct client_harness h = {};
    harness_start(&h);
    CHECK(gb_shell_require(h.shell, GB_SHELL_POPUP) == -ENOTSUP);
    CHECK(gb_shell_pointer_start(h.shell, 1 << 20) == 0);

    struct gb_output_info oi;
    CHECK(gb_shell_output(h.shell, 0, &oi) == 0);
    struct gb_surface_config cfg = {.color_policy = GB_COLOR_COMPOSITOR_DEFAULT,
                                    .height = 34,
                                    .preferred_width = 640,
                                    .preferred_height = 34,
                                    .anchors = 13,
                                    .layer = 2,
                                    .accepts_input = true,
                                    .namespace = "gaybar-w5-no-wm"};
    struct gb_surface *surf = nullptr;
    CHECK(gb_surface_create(&surf, h.shell, oi.identity, &cfg) == 0);
    struct gb_surface_buffer *buf = commit_solid_frame(&h, surf, 0);
    struct gb_surface_status sst;
    CHECK(gb_surface_get_status(surf, &sst) == 0);

    struct gb_input *inp = nullptr;
    struct gb_dashboard *dummy_dash = (struct gb_dashboard *)&h;
    CHECK(gb_input_create(&inp, h.shell, dummy_dash, 1 << 20, 1 << 22) == 0);
    memset(&W5, 0, sizeof(W5));
    W5.inp = inp;
    gb_input_popups(inp, wave5_popup_cb, nullptr);
    gb_input_popup_lifecycle(inp, wave5_lifecycle_cb, nullptr);

    struct gb_model *items_m = make_bool_model("primary_opens_menu", false, "has_menu", true);
    struct gb_model *menu_m = make_bool_model("open", false, "is_submenu", false);
    struct gb_presentation_snapshot *psnap = nullptr;
    struct gb_hit_image *hits = nullptr;
    struct gb_input_snapshot *isnap =
        build_wave5_snapshot(inp, decl, vprog, 0, items_m, menu_m, sst.committed_content,
                             sst.geometry.geometry, &psnap, &hits);
    struct gb_pointer_source ptr_src = {&isnap, gb_input_capture, gb_input_same_key_target,
                                        gb_input_text_target};
    CHECK(gb_surface_pointer_source(surf, &ptr_src) == 0);

    uint64_t end = test_deadline();
    while (!W.pointer) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }
    captured_action_count = 0;
    wl_pointer_send_enter(W.pointer, 40, W.surfaces[0].res, 20 * 256, 16 * 256);
    wl_pointer_send_button(W.pointer, 41, 100, 0x111, WL_POINTER_BUTTON_STATE_PRESSED);
    wl_pointer_send_button(W.pointer, 42, 101, 0x111, WL_POINTER_BUTTON_STATE_RELEASED);
    wl_pointer_send_frame(W.pointer);
    while (captured_action_count < 1) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
        CHECK(pump_input(inp) >= 0);
    }
    CHECK(W5.opens == 0 && (gb_shell_input_requirements(h.shell) & GB_SHELL_POPUP) == 0);
    CHECK(!strcmp(captured_actions[0].name, "context-menu") && captured_actions[0].has_serial &&
          captured_actions[0].serial == 42);

    CHECK(gb_surface_pointer_source(surf, nullptr) == 0);
    gb_input_snapshot_release(isnap);
    gb_hit_image_release(hits);
    gb_presentation_snapshot_release(psnap);
    gb_input_stop(inp);
    while (!gb_input_closed(inp))
        CHECK(pump_input(inp) >= 0);
    CHECK(gb_input_destroy(&inp) == 0);
    CHECK(gb_surface_buffer_destroy(&buf) == 0);
    CHECK(gb_surface_close(surf) == 0);
    while (gb_surface_destroy(&surf) == -EBUSY) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }
    harness_stop(&h);
    omit_xdg_wm_base = false;

    /* Part B: Full xdg_wm_base compositor: when guards, candidate arrays, on_open, on_close,
     * open_while, press-serial ticket retention, close_popup FIFO ordering, and Escape! */
    memset(&h, 0, sizeof(h));
    harness_start(&h);
    CHECK(gb_shell_pointer_start(h.shell, 1 << 20) == 0);
    CHECK(gb_shell_output(h.shell, 0, &oi) == 0);
    CHECK(gb_surface_create(&surf, h.shell, oi.identity, &cfg) == 0);
    buf = commit_solid_frame(&h, surf, 0);
    CHECK(gb_surface_get_status(surf, &sst) == 0);

    CHECK(gb_input_create(&inp, h.shell, dummy_dash, 1 << 20, 1 << 22) == 0);
    memset(&W5, 0, sizeof(W5));
    W5.inp = inp;
    gb_input_popups(inp, wave5_popup_cb, nullptr);
    gb_input_popup_lifecycle(inp, wave5_lifecycle_cb, nullptr);

    /* 1. primary_opens_menu = false -> left click runs 'activate' without opening popup */
    isnap = build_wave5_snapshot(inp, decl, vprog, 0, items_m, menu_m, sst.committed_content,
                                 sst.geometry.geometry, &psnap, &hits);
    ptr_src.owner = &isnap;
    CHECK(gb_surface_pointer_source(surf, &ptr_src) == 0);
    end = test_deadline();
    while (!W.pointer) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }
    captured_action_count = 0;
    wl_pointer_send_enter(W.pointer, 50, W.surfaces[0].res, 20 * 256, 16 * 256);
    wl_pointer_send_button(W.pointer, 51, 110, 0x110, WL_POINTER_BUTTON_STATE_PRESSED);
    wl_pointer_send_button(W.pointer, 52, 111, 0x110, WL_POINTER_BUTTON_STATE_RELEASED);
    wl_pointer_send_frame(W.pointer);
    while (captured_action_count < 1) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
        CHECK(pump_input(inp) >= 0);
    }
    CHECK(W5.opens == 0 && !strcmp(captured_actions[0].name, "activate"));

    /* 2. primary_opens_menu = true -> primary-press opens popup + co-dispatches menu-open,
     *    suppresses click on release, and toggle-close skips menu-open while firing menu-close! */
    gb_model_release(items_m);
    items_m = make_bool_model("primary_opens_menu", true, "has_menu", true);
    gb_input_snapshot_release(isnap);
    gb_hit_image_release(hits);
    gb_presentation_snapshot_release(psnap);
    isnap = build_wave5_snapshot(inp, decl, vprog, 0, items_m, menu_m, sst.committed_content,
                                 sst.geometry.geometry, &psnap, &hits);

    captured_action_count = 0;
    wl_pointer_send_button(W.pointer, 61, 120, 0x110, WL_POINTER_BUTTON_STATE_PRESSED);
    wl_pointer_send_button(W.pointer, 62, 121, 0x110, WL_POINTER_BUTTON_STATE_RELEASED);
    wl_pointer_send_frame(W.pointer);
    while (captured_action_count < 1) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
        CHECK(pump_input(inp) >= 0);
    }
    /* Pump once more to verify 'activate' was suppressed on release! */
    harness_pump(&h, 1'000'000);
    CHECK(pump_input(inp) >= 0);
    CHECK(W5.opens == 1 && W5.open && captured_action_count == 1 &&
          !strcmp(captured_actions[0].name, "menu-open"));

    bool ow_val = true;
    CHECK(gb_input_popup_open_while(psnap, W5.last_launch.identity, W5.last_launch.action,
                                    &ow_val) == 1 &&
          !ow_val);

    /* Toggle-close with second primary-press: no menu-open, only pre-built menu-close! */
    captured_action_count = 0;
    wl_pointer_send_button(W.pointer, 63, 122, 0x110, WL_POINTER_BUTTON_STATE_PRESSED);
    wl_pointer_send_button(W.pointer, 64, 123, 0x110, WL_POINTER_BUTTON_STATE_RELEASED);
    wl_pointer_send_frame(W.pointer);
    while (captured_action_count < 1) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
        CHECK(pump_input(inp) >= 0);
    }
    CHECK(W5.toggles == 1 && !W5.open && captured_action_count == 1 &&
          !strcmp(captured_actions[0].name, "menu-close"));

    /* 3. Press-serial popup ticket retention across separate press/release frames on middle-click!
     */
    wl_pointer_send_button(W.pointer, 91, 130, 0x112, WL_POINTER_BUTTON_STATE_PRESSED);
    wl_pointer_send_frame(W.pointer);
    harness_pump(&h, 1'000'000);
    CHECK(pump_input(inp) >= 0);
    CHECK(W5.opens == 1);
    wl_pointer_send_button(W.pointer, 92, 131, 0x112, WL_POINTER_BUTTON_STATE_RELEASED);
    wl_pointer_send_frame(W.pointer);
    while (W5.opens < 2) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
        CHECK(pump_input(inp) >= 0);
    }
    CHECK(W5.retained_ticket != nullptr);
    struct gb_surface *psurf = nullptr;
    struct gb_surface_config pcfg = cfg;
    pcfg.width = 200;
    pcfg.height = 34;
    struct gb_sp120_rect anchor = {0, 0, 120 * 120, 34 * 120};
    CHECK(gb_surface_popup_create(&psurf, h.shell, surf, W5.retained_ticket, &pcfg,
                                  W5.last_launch.policy, anchor) == 0);
    gb_popup_ticket_release(&W5.retained_ticket);
    struct gb_surface_buffer *pbuf = commit_solid_frame(&h, psurf, 256 * 1024);
    CHECK(W.surfaces[1].is_popup && W.surfaces[1].grab_serial == 91);
    W5.popup_surface_id = gb_surface_identity(psurf);

    /* 4. Re-open primary-press popup (so on_close = menu-close is armed!) and test popup view
     *    candidate array + close_popup FIFO ordering (leaf-click BEFORE menu-close) + Escape! */
    W5.open = false;
    captured_action_count = 0;
    wl_pointer_send_button(W.pointer, 95, 135, 0x110, WL_POINTER_BUTTON_STATE_PRESSED);
    wl_pointer_send_button(W.pointer, 96, 136, 0x110, 0);
    wl_pointer_send_frame(W.pointer);
    while (captured_action_count < 1) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
        CHECK(pump_input(inp) >= 0);
    }
    CHECK(W5.open && W5.on_close_img != nullptr && !strcmp(captured_actions[0].name, "menu-open"));

    struct gb_surface_status psst;
    CHECK(gb_surface_get_status(psurf, &psst) == 0);
    gb_model_release(menu_m);
    menu_m = make_bool_model("is_submenu", true, "closes_menu", false);
    struct gb_presentation_snapshot *ppsnap = nullptr;
    struct gb_hit_image *phits = nullptr;
    struct gb_input_snapshot *pisnap =
        build_wave5_snapshot(inp, decl, vprog, 1, items_m, menu_m, psst.committed_content,
                             psst.geometry.geometry, &ppsnap, &phits);
    struct gb_pointer_source pptr_src = {&pisnap, gb_input_capture, gb_input_same_key_target,
                                         gb_input_text_target};
    CHECK(gb_surface_pointer_source(psurf, &pptr_src) == 0);

    /* Submenu row: submenu-toggle runs, popup stays open! */
    captured_action_count = 0;
    wl_pointer_send_leave(W.pointer, 100, W.surfaces[0].res);
    wl_pointer_send_enter(W.pointer, 101, W.surfaces[1].res, 20 * 256, 16 * 256);
    wl_pointer_send_button(W.pointer, 102, 140, 0x110, WL_POINTER_BUTTON_STATE_PRESSED);
    wl_pointer_send_button(W.pointer, 103, 141, 0x110, WL_POINTER_BUTTON_STATE_RELEASED);
    wl_pointer_send_frame(W.pointer);
    while (captured_action_count < 1) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
        CHECK(pump_input(inp) >= 0);
    }
    CHECK(!strcmp(captured_actions[0].name, "submenu-toggle") && W5.lifecycle_closes == 0 &&
          W5.open);

    /* Unhandled Escape key dismisses popup and triggers on_close! */
    struct gb_key_event esc_ev = {
        .snapshot = {pisnap, gb_input_snapshot_acquire, gb_input_snapshot_release},
        .seat = 1,
        .surface = W5.popup_surface_id,
        .code = 1,
        .state = GB_KEY_PRESS,
        .serial = 104};
    struct gb_key_result esc_res = {.keysym = 0xff1b};
    captured_action_count = 0;
    CHECK(gb_input_key(inp, &esc_ev, &esc_res) == 1);
    while (captured_action_count < 1) {
        CHECK(test_now() < end);
        CHECK(pump_input(inp) >= 0);
    }
    CHECK(W5.lifecycle_closes == 1 && !W5.open && !strcmp(captured_actions[0].name, "menu-close"));

    /* Re-arm on_close and click leaf row (is_submenu = false, closes_menu = true):
     * MUST submit leaf-click FIRST and menu-close SECOND! */
    CHECK(gb_input_prepare_close(inp, isnap, W5.last_launch.ordinal, W5.on_close_action,
                                 &W5.on_close_img) == 0);
    W5.launch_snap = isnap;
    gb_input_snapshot_acquire(W5.launch_snap);
    W5.open = true;

    gb_model_release(menu_m);
    menu_m = make_bool_model("is_submenu", false, "closes_menu", true);
    gb_input_snapshot_release(pisnap);
    gb_hit_image_release(phits);
    gb_presentation_snapshot_release(ppsnap);
    pisnap = build_wave5_snapshot(inp, decl, vprog, 1, items_m, menu_m, psst.committed_content,
                                  psst.geometry.geometry, &ppsnap, &phits);

    captured_action_count = 0;
    wl_pointer_send_button(W.pointer, 110, 150, 0x110, WL_POINTER_BUTTON_STATE_PRESSED);
    wl_pointer_send_button(W.pointer, 111, 151, 0x110, WL_POINTER_BUTTON_STATE_RELEASED);
    wl_pointer_send_frame(W.pointer);
    while (captured_action_count < 2) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
        CHECK(pump_input(inp) >= 0);
    }
    CHECK(W5.lifecycle_closes == 2 && !W5.open);
    CHECK(!strcmp(captured_actions[0].name, "leaf-click") &&
          !strcmp(captured_actions[1].name, "menu-close"));

    CHECK(gb_surface_pointer_source(psurf, nullptr) == 0);
    CHECK(gb_surface_pointer_source(surf, nullptr) == 0);
    gb_popup_ticket_release(&W5.retained_ticket);
    gb_input_discard_prepared(&W5.on_close_img);
    gb_input_snapshot_release(W5.launch_snap);
    gb_input_snapshot_release(pisnap);
    gb_hit_image_release(phits);
    gb_presentation_snapshot_release(ppsnap);
    gb_input_snapshot_release(isnap);
    gb_hit_image_release(hits);
    gb_presentation_snapshot_release(psnap);
    gb_model_release(items_m);
    gb_model_release(menu_m);

    gb_input_stop(inp);
    while (!gb_input_closed(inp))
        CHECK(pump_input(inp) >= 0);
    CHECK(gb_input_destroy(&inp) == 0);

    CHECK(gb_surface_buffer_destroy(&pbuf) == 0);
    CHECK(gb_surface_close(psurf) == 0);
    while (gb_surface_destroy(&psurf) == -EBUSY) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }
    CHECK(gb_surface_buffer_destroy(&buf) == 0);
    CHECK(gb_surface_close(surf) == 0);
    while (gb_surface_destroy(&surf) == -EBUSY) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }
    harness_stop(&h);
    gb_view_program_release(vprog);
    gb_declarations_destroy(&decl);
}

struct glass_point_log {
    uint32_t count;
    bool inside;
    struct gb_pointer_position position;
};
static void glass_point_observe(void *ctx, uint64_t surface,
                                const struct gb_pointer_position *point)
{
    struct glass_point_log *log = ctx;
    CHECK(surface);
    log->count++;
    log->inside = point != nullptr;
    if (point)
        log->position = *point;
}

struct wave6_ptr_log {
    uint64_t surface, hovered, active;
    uint32_t calls;
};
static int wave6_ptr_cb(void *owner, uint64_t surface, uint64_t hovered, uint64_t active)
{
    struct wave6_ptr_log *log = owner;
    log->surface = surface;
    log->hovered = hovered;
    log->active = active;
    ++log->calls;
    return 0;
}

static void test_wave6_popup_resize_hover_state_and_ready_when(void)
{
    const char *kdl = "schema 1\n"
                      "provider p module=p.wasm\n"
                      "view pop layout=column {\n"
                      "    style width=200 height=max-content\n"
                      "    text row\n"
                      "}\n"
                      "view main layout=row {\n"
                      "    style width=640 height=34\n"
                      "    text chipA {\n"
                      "        style width=120 height=34 {\n"
                      "            hover background=\"#223344\"\n"
                      "            active background=\"#445566\"\n"
                      "        }\n"
                      "        actions {\n"
                      "            wheel:0 provider=p action=on_wheel { args { v @event=value } }\n"
                      "            axis:0 provider=p action=on_axis { args { v @event=value } }\n"
                      "        }\n"
                      "    }\n"
                      "    text chipB {\n"
                      "        style width=120 height=34\n"
                      "        actions { primary-press popup=pop size=auto { ready_when "
                      "field=ready { source provider=p table=menu row=0 } } }\n"
                      "    }\n"
                      "    text chipC {\n"
                      "        style width=120 height=34\n"
                      "        actions {\n"
                      "            secondary-press popup=pop { size 240 auto }\n"
                      "            axis:0 provider=p action=only_axis { args { v @event=value } }\n"
                      "        }\n"
                      "    }\n"
                      "}\n"
                      "output view=main\n";

    struct gb_declarations *decl = style_compile(kdl);
    struct gb_view_program *vprog = nullptr;
    CHECK(gb_view_program_create(&vprog, decl, 1 << 24, nullptr) == 0);

    struct client_harness h = {};
    harness_start(&h);
    CHECK(gb_shell_pointer_start(h.shell, 1 << 20) == 0);
    struct gb_output_info oi;
    CHECK(gb_shell_output(h.shell, 0, &oi) == 0);
    struct gb_surface_config cfg = {.color_policy = GB_COLOR_COMPOSITOR_DEFAULT,
                                    .height = 34,
                                    .preferred_width = 640,
                                    .preferred_height = 34,
                                    .anchors = 13,
                                    .layer = 2,
                                    .accepts_input = true,
                                    .namespace = "gaybar-w6"};
    struct gb_surface *surf = nullptr;
    CHECK(gb_surface_create(&surf, h.shell, oi.identity, &cfg) == 0);
    struct gb_surface_buffer *buf = commit_solid_frame(&h, surf, 0);
    struct gb_surface_status sst;
    CHECK(gb_surface_get_status(surf, &sst) == 0);

    struct gb_input *inp = nullptr;
    struct gb_dashboard *dummy_dash = (struct gb_dashboard *)&h;
    CHECK(gb_input_create(&inp, h.shell, dummy_dash, 1 << 20, 1 << 22) == 0);
    memset(&W5, 0, sizeof(W5));
    W5.inp = inp;
    gb_input_popups(inp, wave5_popup_cb, nullptr);
    struct wave6_ptr_log plog = {};
    gb_input_pointer_states(inp, wave6_ptr_cb, &plog);
    struct glass_point_log glass_log = {};
    gb_input_pointer_positions(inp, glass_point_observe, &glass_log);

    struct gb_model *items_m = make_bool_model("unused", false, "unused2", false);
    struct gb_model *menu_m = make_bool_model("ready", false, "other", false);
    struct gb_presentation_snapshot *psnap = nullptr;
    struct gb_hit_image *hits = nullptr;
    /* Note: views are sorted lexically: main=0, pop=1 */
    struct gb_input_snapshot *isnap =
        build_wave5_snapshot(inp, decl, vprog, 0, items_m, menu_m, sst.committed_content,
                             sst.geometry.geometry, &psnap, &hits);
    struct gb_pointer_source ptr_src = {&isnap, gb_input_capture, gb_input_same_key_target,
                                        gb_input_text_target};
    CHECK(gb_surface_pointer_source(surf, &ptr_src) == 0);

    const struct gb_view_topology *topo = gb_view_snapshot_topology(gb_presentation_input(psnap));
    CHECK(gb_view_topology_count(topo) == 4);
    const struct gb_view_node *nodes = gb_view_topology_nodes(topo);
    uint64_t id_a = nodes[1].identity, id_b = nodes[2].identity, id_c = nodes[3].identity;
    CHECK(id_a && id_b && id_c && id_a != id_b && id_b != id_c);

    /* Cross-check leaf identity handoff into gb_presentation_set_pointer_state:
     * chipA has hover+active overrides -> returns 1 on change, 0 on repeat;
     * chipB <-> chipC have no hover/active styles -> returns 0 (zero spurious rebuilds)! */
    {
        struct gb_epoch_allocator pep;
        gb_epoch_init(&pep, 900);
        struct gb_style_engine *seng = nullptr;
        struct gb_style_sheet *sheet = nullptr;
        struct gb_box_tree *btree = nullptr;
        struct gb_presentation_program *pprog = nullptr;
        struct gb_text_budget *tbud = nullptr;
        struct gb_presentation_state *pstate = nullptr;
        struct gb_style_error sterr = {};
        struct gb_view_snapshot *vsnap = gb_presentation_input(psnap);
        CHECK(gb_style_engine_create(&seng, decl, nullptr, 0, 1 << 22) == 0);
        CHECK(gb_style_sheet_prepare(seng, vsnap, &sheet, &sterr) == 0);
        CHECK(gb_box_tree_prepare(sheet, 1 << 20, &btree, &sterr) == 0);
        CHECK(gb_presentation_program_create(&pprog, btree, vsnap, 1 << 22, &sterr) == 0);
        CHECK(gb_text_budget_create(&tbud, 1 << 20) == 0);
        CHECK(gb_presentation_state_create(&pstate, pprog, &pep, tbud, 4096, 1 << 22) == 0);
        CHECK(gb_presentation_set_pointer_state(pstate, id_a, 0) == 1);
        CHECK(gb_presentation_set_pointer_state(pstate, id_a, 0) == 0);
        CHECK(gb_presentation_set_pointer_state(pstate, id_a, id_a) == 1);
        CHECK(gb_presentation_set_pointer_state(pstate, id_b, 0) == 1);
        CHECK(gb_presentation_set_pointer_state(pstate, id_c, 0) == 0);
        CHECK(gb_presentation_set_pointer_state(pstate, 0, 0) == 0);
        gb_presentation_state_destroy(&pstate);
        gb_text_budget_release(tbud);
        gb_presentation_program_release(pprog);
        gb_box_tree_release(btree);
        gb_style_sheet_release(sheet);
        gb_style_engine_destroy(&seng);
    }

    uint64_t end = test_deadline();
    while (!W.pointer || !W.touch) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }

    /* 1. Hover & active tracking on passive node chipA (no actions, only style.hover/active)! */
    wl_pointer_send_enter(W.pointer, 200, W.surfaces[0].res, 40 * 256, 16 * 256);
    wl_pointer_send_frame(W.pointer);
    while (plog.calls < 1) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
        CHECK(pump_input(inp) >= 0);
    }
    CHECK(plog.surface == gb_surface_identity(surf) && plog.hovered == id_a && plog.active == 0);

    CHECK(glass_log.inside && !glass_log.position.primary && glass_log.position.x == 40 * 256);
    unsigned glass_events = glass_log.count;
    wl_pointer_send_motion(W.pointer, 9, 42 * 256 + 32, 16 * 256);
    wl_pointer_send_frame(W.pointer);
    while (glass_log.count == glass_events) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
        CHECK(pump_input(inp) >= 0);
    }
    CHECK(glass_log.position.x == 42 * 256 + 32 && plog.calls == 1);

    wl_pointer_send_button(W.pointer, 201, 10, 0x110, WL_POINTER_BUTTON_STATE_PRESSED);
    wl_pointer_send_frame(W.pointer);
    while (plog.calls < 2) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
        CHECK(pump_input(inp) >= 0);
    }
    CHECK(plog.hovered == id_a && plog.active == id_a);

    CHECK(glass_log.position.primary);
    /* Drag over chipC while button still held -> hovered moves to chipC, active stays chipA! */
    wl_pointer_send_motion(W.pointer, 11, 280 * 256, 16 * 256);
    wl_pointer_send_frame(W.pointer);
    while (plog.calls < 3) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
        CHECK(pump_input(inp) >= 0);
    }
    CHECK(plog.hovered == id_c && plog.active == id_a);

    wl_pointer_send_button(W.pointer, 202, 12, 0x110, WL_POINTER_BUTTON_STATE_RELEASED);
    wl_pointer_send_frame(W.pointer);
    while (plog.calls < 4) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
        CHECK(pump_input(inp) >= 0);
    }
    CHECK(plog.hovered == id_c && plog.active == 0);

    /* Leave clears pointer state to (0, 0) */
    wl_pointer_send_leave(W.pointer, 203, W.surfaces[0].res);
    wl_pointer_send_frame(W.pointer);
    while (plog.calls < 5) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
        CHECK(pump_input(inp) >= 0);
    }
    CHECK(plog.hovered == 0 && plog.active == 0);

    CHECK(!glass_log.inside);

    // A glass-only bar still tracks an unbound capsule without a hit snapshot.
    struct gb_input_snapshot *saved_snapshot = isnap;
    isnap = nullptr;
    wl_pointer_send_enter(W.pointer, 203, W.surfaces[0].res, 30 * 256, 12 * 256);
    wl_pointer_send_frame(W.pointer);
    while (!glass_log.inside) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
        CHECK(pump_input(inp) >= 0);
    }
    CHECK(glass_log.position.x == 30 * 256 && plog.calls == 5);
    wl_pointer_send_leave(W.pointer, 203, W.surfaces[0].res);
    wl_pointer_send_frame(W.pointer);
    while (glass_log.inside) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
        CHECK(pump_input(inp) >= 0);
    }
    isnap = saved_snapshot;

    /* Touch tap clears both hovered and active on touch_up (no sticky hover)! */
    uint32_t calls_before = plog.calls;
    wl_touch_send_down(W.touch, 204, 15, W.surfaces[0].res, 0, 50 * 256, 16 * 256);
    wl_touch_send_frame(W.touch);
    while (plog.calls <= calls_before || plog.active != id_a) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
        CHECK(pump_input(inp) >= 0);
    }
    CHECK(plog.hovered == id_a && plog.active == id_a);
    calls_before = plog.calls;
    wl_touch_send_up(W.touch, 205, 16, 0);
    wl_touch_send_frame(W.touch);
    while (plog.calls <= calls_before) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
        CHECK(pump_input(inp) >= 0);
    }
    CHECK(plog.hovered == 0 && plog.active == 0);

    /* 1b. Wheel+axis action deduplication: mouse wheel (axis_value120 + axis) on chipA fires ONLY
     *     on_wheel (never double-firing on_axis), touchpad (axis only) fires on_axis, and chipC
     *     (binding only axis:0) still receives mouse wheel axis events. */
    captured_action_count = 0;
    wl_pointer_send_enter(W.pointer, 206, W.surfaces[0].res, 40 * 256, 16 * 256);
    wl_pointer_send_axis_value120(W.pointer, WL_POINTER_AXIS_VERTICAL_SCROLL, -120);
    wl_pointer_send_axis(W.pointer, 17, WL_POINTER_AXIS_VERTICAL_SCROLL, -15 * 256);
    wl_pointer_send_frame(W.pointer);
    while (captured_action_count < 1) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
        CHECK(pump_input(inp) >= 0);
    }
    harness_pump(&h, 1'000'000);
    CHECK(pump_input(inp) >= 0);
    CHECK(captured_action_count == 1 && !strcmp(captured_actions[0].name, "on_wheel"));

    wl_pointer_send_axis(W.pointer, 18, WL_POINTER_AXIS_VERTICAL_SCROLL, -12 * 256);
    wl_pointer_send_frame(W.pointer);
    while (captured_action_count < 2) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
        CHECK(pump_input(inp) >= 0);
    }
    CHECK(captured_action_count == 2 && !strcmp(captured_actions[1].name, "on_axis"));

    wl_pointer_send_motion(W.pointer, 19, 280 * 256, 16 * 256);
    wl_pointer_send_axis_value120(W.pointer, WL_POINTER_AXIS_VERTICAL_SCROLL, 120);
    wl_pointer_send_axis(W.pointer, 19, WL_POINTER_AXIS_VERTICAL_SCROLL, 15 * 256);
    wl_pointer_send_frame(W.pointer);
    while (captured_action_count < 3) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
        CHECK(pump_input(inp) >= 0);
    }
    CHECK(captured_action_count == 3 && !strcmp(captured_actions[2].name, "only_axis"));
    wl_pointer_send_leave(W.pointer, 207, W.surfaces[0].res);
    wl_pointer_send_frame(W.pointer);

    /* 2. Click chipB to launch size="auto" popup with ready_when + test gb_surface_popup_resize! */
    wl_pointer_send_enter(W.pointer, 210, W.surfaces[0].res, 160 * 256, 16 * 256);
    wl_pointer_send_button(W.pointer, 211, 20, 0x110, WL_POINTER_BUTTON_STATE_PRESSED);
    wl_pointer_send_button(W.pointer, 212, 21, 0x110, WL_POINTER_BUTTON_STATE_RELEASED);
    wl_pointer_send_frame(W.pointer);
    while (W5.opens < 1) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
        CHECK(pump_input(inp) >= 0);
    }
    CHECK((W5.last_launch.policy.rules & (GB_POPUP_AUTO_WIDTH | GB_POPUP_AUTO_HEIGHT)) ==
          (GB_POPUP_AUTO_WIDTH | GB_POPUP_AUTO_HEIGHT));

    bool rdy = true;
    CHECK(gb_input_popup_ready_when(psnap, W5.last_launch.identity, W5.last_launch.action, &rdy) ==
              1 &&
          !rdy);

    /* Flip menu.ready = true -> gb_input_popup_ready_when becomes true! */
    gb_model_release(menu_m);
    menu_m = make_bool_model("ready", true, "other", false);
    gb_input_snapshot_release(isnap);
    gb_hit_image_release(hits);
    gb_presentation_snapshot_release(psnap);
    isnap = build_wave5_snapshot(inp, decl, vprog, 0, items_m, menu_m, sst.committed_content,
                                 sst.geometry.geometry, &psnap, &hits);
    CHECK(gb_input_popup_ready_when(psnap, W5.last_launch.identity, W5.last_launch.action, &rdy) ==
              1 &&
          rdy);

    /* Open popup at initial measured 180x96, then live-resize via gb_surface_popup_resize to
     * 264x212 with IDENTICAL anchor -> sends xdg_popup_reposition and reconfigures geometry! */
    struct gb_popup_policy ppol = W5.last_launch.policy;
    ppol.width = 180;
    ppol.height = 96;
    struct gb_surface_config pcfg = cfg;
    pcfg.width = 180;
    pcfg.height = 96;
    pcfg.preferred_width = 180;
    pcfg.preferred_height = 96;
    pcfg.keyboard_mode = 2;
    struct gb_sp120_rect anchor = {120 * 120, 0, 240 * 120, 34 * 120};
    while (gb_shell_require(h.shell, GB_SHELL_POPUP) == -EAGAIN) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }
    CHECK(W.surfaces[0].committed_kb_mode == 0);
    struct gb_surface *psurf = nullptr;
    CHECK(gb_surface_popup_create(&psurf, h.shell, surf, W5.retained_ticket, &pcfg, ppol, anchor) ==
          0);
    gb_popup_ticket_release(&W5.retained_ticket);
    struct gb_surface_buffer *pbuf = commit_solid_frame(&h, psurf, 256 * 1024);
    /* Root zwlr_layer_surface_v1 must have committed keyboard_interactivity=2 strictly before
     * xdg_popup.grab arrived on the wire so Smithay/Niri installs PopupKeyboardGrab! */
    CHECK(W.surfaces[1].is_popup && W.surfaces[1].width == 180 && W.surfaces[1].height == 96 &&
          W.surfaces[1].root_kb_at_grab == 2 && W.surfaces[0].committed_kb_mode == 2);

    CHECK(gb_surface_popup_resize(psurf, 264, 212, anchor) == 0);
    while (W.surfaces[1].repos_count < 1) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }
    struct gb_surface_status psst = {};
    while (gb_surface_get_status(psurf, &psst) == 0 &&
           (psst.geometry.width != 264 || psst.geometry.height != 212)) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }
    CHECK(psst.geometry.width == 264 && psst.geometry.height == 212);
    /* Calling resize again with unchanged (264, 212, anchor) sends NO duplicate reposition! */
    CHECK(gb_surface_popup_resize(psurf, 264, 212, anchor) == 0);
    harness_pump(&h, 1'000'000);
    CHECK(W.surfaces[1].repos_count == 1);

    /* Surface close notification clears pointer hover state cleanly */
    gb_input_surface_refreshed(inp, gb_surface_identity(surf), nullptr);
    CHECK(plog.hovered == 0 && plog.active == 0);

    /* 3. gb_input_resize on a column container (padding 4 6, gap 6, 19px headerbar + flex=1
     *    provider widget at font_size=13) resolves the GB_VIEW_PROVIDER child's 708x407 box
     *    (90x22 cells) rather than the outer column's 708x432 box (which clipped rows 23..24)! */
    {
        const char *term_kdl = "schema 1\n"
                               "provider p module=p.wasm\n"
                               "view term layout=column {\n"
                               "    actions {\n"
                               "        resize provider=p action=term_resize {\n"
                               "            args {\n"
                               "                w @event=width\n"
                               "                h @event=height\n"
                               "                cols @event=columns\n"
                               "                rows @event=rows\n"
                               "            }\n"
                               "        }\n"
                               "    }\n"
                               "    style gap=6 { padding 4 6 }\n"
                               "    row { style height=19\n text hdr }\n"
                               "    provider p {\n"
                               "        config font_size=13\n"
                               "        style flex=1\n"
                               "    }\n"
                               "}\n"
                               "output view=term\n";
        struct gb_declarations *tdecl = style_compile(term_kdl);
        struct gb_epoch_allocator tep;
        gb_epoch_init(&tep, 2000);
        struct gb_view_program *tvprog = nullptr;
        CHECK(gb_view_program_create(&tvprog, tdecl, 1 << 22, nullptr) == 0);
        struct gb_view_input tvinputs[4] = {
            {.owner = 77}, {.owner = 77}, {.owner = 77}, {.owner = 77}};
        uint32_t tnsrc = gb_view_program_sources(tvprog);
        struct gb_view_state *tvstate = nullptr;
        CHECK(gb_view_state_create(&tvstate, tvprog, 0, &tep, 1 << 22) == 0);
        CHECK(gb_view_state_begin(tvstate, tnsrc ? tvinputs : nullptr, tnsrc) == 0);
        while (gb_view_state_progress(tvstate, 1024) == 0) {
        }
        struct gb_view_snapshot *tvsnap = gb_view_state_snapshot(tvstate);
        struct gb_style_engine *tseng = nullptr;
        struct gb_style_sheet *tsheet = nullptr;
        struct gb_box_tree *tbtree = nullptr;
        struct gb_presentation_program *tpprog = nullptr;
        struct gb_text_budget *ttbud = nullptr;
        struct gb_presentation_state *tpstate = nullptr;
        struct gb_style_error tsterr = {};
        CHECK(gb_style_engine_create(&tseng, tdecl, nullptr, 0, 1 << 22) == 0);
        CHECK(gb_style_sheet_prepare(tseng, tvsnap, &tsheet, &tsterr) == 0);
        CHECK(gb_box_tree_prepare(tsheet, 1 << 20, &tbtree, &tsterr) == 0);
        CHECK(gb_presentation_program_create(&tpprog, tbtree, tvsnap, 1 << 22, &tsterr) == 0);
        CHECK(gb_text_budget_create(&ttbud, 1 << 20) == 0);
        CHECK(gb_presentation_state_create(&tpstate, tpprog, &tep, ttbud, 4096, 1 << 22) == 0);
        CHECK(gb_presentation_begin(tpstate, tvsnap) == 0);
        while (gb_presentation_progress(tpstate, 256) == 0) {
        }
        struct gb_presentation_snapshot *tpsnap = gb_presentation_capture(tpstate);
        struct gb_scene_image_source tisrc = gb_presentation_image_source(tpsnap);
        int tsfd = -1;
        CHECK(gb_scene_image_prepare(&tsfd, &tisrc, 1, 1, 1 << 20, nullptr) == 0);
        struct gb_scene_image *tsimg = nullptr;
        CHECK(gb_scene_image_map(&tsimg, tsfd, 1 << 20, nullptr) == 0);
        close(tsfd);
        struct gb_geometry_state *tgstate = nullptr;
        CHECK(gb_geometry_state_create(&tgstate, gb_scene_image_layout(tsimg), 1 << 22) == 0);
        CHECK(gb_geometry_begin(tgstate, nullptr, 720.0, 440.0, GB_LAYOUT_SCALE_1X) == 0);
        for (;;) {
            struct gb_geometry_query tq;
            int tgr = gb_geometry_progress(tgstate, 256, &tq);
            CHECK(tgr >= 0);
            if (tgr == 2)
                break;
            if (tgr == 1) {
                struct gb_geometry_measurement tm = {
                    .content = {{16.0, 40.0, 40.0}, {16.0, 16.0, 16.0}}, .baseline = {0.0, 12.0}};
                CHECK(gb_geometry_answer(tgstate, &tq, &tm) == 0);
            }
        }
        struct gb_geometry_frame *tgf = gb_geometry_snapshot(tgstate);
        gb_geometry_state_destroy(&tgstate);
        struct gb_paint_source tpsrc = gb_scene_image_paint(tsimg);
        tpsrc.hit_test = true;
        struct gb_paint_frame *tpf = nullptr;
        CHECK(gb_paint_prepare(tgf, &tpsrc, 1, 1, 1 << 20, &tpf, nullptr) == 0);
        int thfd = -1;
        CHECK(gb_hit_image_prepare(&thfd, tpf, 1, GB_HIT_ORDERED, 1 << 22) == 0);
        struct gb_hit_context thctx = {.scene = 1,
                                       .geometry = 1,
                                       .sources = gb_presentation_source_count(tpsnap),
                                       .boxes = gb_presentation_box_count(tpsnap),
                                       .width = 720.0,
                                       .height = 440.0};
        struct gb_hit_image *thits = nullptr;
        CHECK(gb_hit_image_map(&thits, thfd, &thctx, 1 << 22) == 0);
        close(thfd);
        struct gb_input_snapshot *tisnap = nullptr;
        CHECK(gb_input_snapshot_create(inp, tpsnap, thits, 1, 1, &tisnap) == 0);
        captured_action_count = 0;
        CHECK(gb_input_resize(inp, tisnap, 720, 440) == 1);
        while (captured_action_count < 1) {
            CHECK(test_now() < end);
            CHECK(pump_input(inp) >= 0);
        }
        CHECK(!strcmp(captured_actions[0].name, "term_resize") && captured_actions[0].has_w &&
              fabs(captured_actions[0].width - 708.0) < 1e-6 && captured_actions[0].has_h &&
              fabs(captured_actions[0].height - 407.0) < 1e-6 && captured_actions[0].has_cols &&
              captured_actions[0].columns == 90 && captured_actions[0].has_rows &&
              captured_actions[0].rows == 22);
        gb_input_snapshot_release(tisnap);
        gb_hit_image_release(thits);
        gb_paint_frame_release(tpf);
        gb_geometry_frame_release(tgf);
        gb_scene_image_release(tsimg);
        gb_presentation_snapshot_release(tpsnap);
        gb_presentation_state_destroy(&tpstate);
        gb_text_budget_release(ttbud);
        gb_presentation_program_release(tpprog);
        gb_box_tree_release(tbtree);
        gb_style_sheet_release(tsheet);
        gb_style_engine_destroy(&tseng);
        gb_view_snapshot_release(tvsnap);
        gb_view_state_destroy(&tvstate);
        gb_view_program_release(tvprog);
        gb_declarations_destroy(&tdecl);
    }

    CHECK(gb_surface_pointer_source(surf, nullptr) == 0);
    gb_input_snapshot_release(isnap);
    gb_hit_image_release(hits);
    gb_presentation_snapshot_release(psnap);
    gb_model_release(items_m);
    gb_model_release(menu_m);
    gb_input_stop(inp);
    while (!gb_input_closed(inp))
        CHECK(pump_input(inp) >= 0);
    CHECK(gb_input_destroy(&inp) == 0);
    CHECK(gb_surface_buffer_destroy(&pbuf) == 0);
    CHECK(gb_surface_close(psurf) == 0);
    while (gb_surface_destroy(&psurf) == -EBUSY) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }
    /* Closing the last grabbed keyboard popup restores root keyboard_interactivity = 0! */
    while (W.surfaces[0].committed_kb_mode != 0) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }
    CHECK(gb_surface_buffer_destroy(&buf) == 0);
    CHECK(gb_surface_close(surf) == 0);
    while (gb_surface_destroy(&surf) == -EBUSY) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }
    harness_stop(&h);
    gb_view_program_release(vprog);
    gb_declarations_destroy(&decl);
}

static int wave8_ptr_capture(void *o, uint64_t c, uint64_t g, struct gb_pointer_snapshot *s)
{
    (void)o;
    (void)c;
    (void)g;
    *s = (struct gb_pointer_snapshot){};
    return 0;
}

static void test_wave8_ui_scale_hidpi_surface_popup_and_input(void)
{
    static unsigned dummy_snap;
    struct gb_pointer_source src = {.owner = &dummy_snap, .capture = wave8_ptr_capture};
    struct client_harness h = {};
    harness_start(&h);
    gb_shell_request_output_layout(h.shell);
    CHECK(gb_shell_pointer_start(h.shell, 1 << 20) == 0);

    uint64_t end = test_deadline();
    while (!W.xdg_output || !W.pointer) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }
    /* Configure DP-1 as a 27" 5K monitor (5120x2880 @ 600x340mm) with unscaled compositor layout
     * (Scale: 1, Logical size: 5120x2880 at (100, 200)), matching the live ASUS PA27JCV setup. */
    wl_output_send_geometry(W.output, 100, 200, 600, 340, WL_OUTPUT_SUBPIXEL_HORIZONTAL_RGB,
                            "ASUSTek", "PA27JCV", WL_OUTPUT_TRANSFORM_NORMAL);
    wl_output_send_mode(W.output, WL_OUTPUT_MODE_CURRENT, 5120, 2880, 60000);
    wl_output_send_scale(W.output, 1);
    zxdg_output_v1_send_logical_position(W.xdg_output, 100, 200);
    zxdg_output_v1_send_logical_size(W.xdg_output, 5120, 2880);
    wl_output_send_done(W.output);

    struct gb_output_info oi = {};
    while (gb_shell_output(h.shell, 0, &oi) == 0 &&
           (oi.mode_width != 5120 || oi.logical_width != 5120)) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }
    CHECK(gb_output_resolve_ui_scale(&oi, 0, true) == 240);

    /* 1. auto_ui_scale on 5K Scale: 1 resolves 2.0x: design 36px -> 72px compositor surface,
     *    design (2560, 36) @ scale 240 -> (5120, 72) raster buffer, satisfying text/GPU invariant!
     */
    W.configure_w = 5120;
    W.configure_h = 72;
    struct gb_surface_config cfg = {.color_policy = GB_COLOR_COMPOSITOR_DEFAULT,
                                    .auto_ui_scale = true,
                                    .height = 36,
                                    .preferred_width = 2560,
                                    .preferred_height = 36,
                                    .exclusive_zone = 36,
                                    .margin_top = 4,
                                    .anchors = 13,
                                    .layer = 2,
                                    .input_region_mode = GB_INPUT_REGION_INTERACTIVE,
                                    .accepts_input = true,
                                    .screen_hints = true,
                                    .popup_actions = true,
                                    .namespace = "gaybar-5k"};
    struct gb_surface *surf = nullptr;
    CHECK(gb_surface_create(&surf, h.shell, oi.identity, &cfg) == 0);
    CHECK(gb_surface_ui_scale(surf) == 240);
    CHECK(gb_surface_pointer_source(surf, &src) == 0);
    struct gb_sp120_rect irec = {10 * 120, 2 * 120, 130 * 120, 34 * 120};
    CHECK(gb_surface_set_input_rects(surf, &irec, 1) == 0);

    struct gb_surface_buffer *buf = commit_solid_frame(&h, surf, 0);
    struct gb_surface_status sst = {};
    CHECK(gb_surface_get_status(surf, &sst) == 0);
    CHECK(W.surfaces[0].height == 72 && W.surfaces[0].exclusive_zone == 72 &&
          W.surfaces[0].margins[0] == 8 && W.surfaces[0].vp_dst_w == 5120 &&
          W.surfaces[0].vp_dst_h == 72 && W.surfaces[0].vp_src_w == 0);
    CHECK(sst.geometry.width == 2560 && sst.geometry.height == 36 && sst.geometry.scale == 240 &&
          sst.geometry.pixel_width == 5120 && sst.geometry.pixel_height == 72);
    CHECK(gb_text_geometry_validate(&(struct gb_text_geometry){
              .identity = 1,
              .width = sst.geometry.width,
              .height = sst.geometry.height,
              .pixel_width = sst.geometry.pixel_width,
              .pixel_height = sst.geometry.pixel_height,
              .stride = sst.geometry.pixel_width * 4u,
              .scale = sst.geometry.scale,
          }) == 0);
    CHECK(W.surfaces[0].has_committed_region && W.surfaces[0].committed_region.count == 1 &&
          W.surfaces[0].committed_region.rects[0].x == 20 &&
          W.surfaces[0].committed_region.rects[0].y == 4 &&
          W.surfaces[0].committed_region.rects[0].width == 240 &&
          W.surfaces[0].committed_region.rects[0].height == 64);

    /* 2. Pointer coordinates unscale to design 24.8 space while screen_x/screen_y keep raw
     *    compositor coordinates; button press mints popup ticket for scaled child xdg_popup! */
    wl_pointer_send_enter(W.pointer, 300, W.surfaces[0].res, 400 * 256, 40 * 256);
    wl_pointer_send_axis(W.pointer, 1, WL_POINTER_AXIS_VERTICAL_SCROLL, 24 * 256);
    wl_pointer_send_frame(W.pointer);
    wl_pointer_send_button(W.pointer, 301, 2, BTN_LEFT, WL_POINTER_BUTTON_STATE_PRESSED);
    wl_pointer_send_button(W.pointer, 302, 3, BTN_LEFT, WL_POINTER_BUTTON_STATE_RELEASED);
    wl_pointer_send_frame(W.pointer);

    struct gb_popup_ticket *pticket = nullptr;
    bool got_enter = false, got_axis = false, got_press = false;
    while (!got_press) {
        struct gb_pointer_frame *pf = nullptr;
        while (gb_shell_pointer_next(h.shell, &pf) == 0) {
            CHECK(test_now() < end);
            harness_pump(&h, 1'000'000);
        }
        struct gb_pointer_cursor cur = {};
        gb_pointer_frame_begin(&cur);
        struct gb_pointer_item item = {};
        while (gb_pointer_frame_next(pf, &cur, &item) == 1) {
            if (item.event->kind == GB_POINTER_ENTER) {
                CHECK(item.event->x == 200 * 256 && item.event->y == 20 * 256);
                got_enter = true;
            } else if (item.event->kind == GB_POINTER_AXIS) {
                CHECK(item.event->value == 12 * 256);
                got_axis = true;
            } else if (item.event->kind == GB_POINTER_BUTTON && item.event->value == 1) {
                CHECK(item.event->x == 200 * 256 && item.event->y == 20 * 256);
                /* Compositor layout origin (100, 200 + margin_top 8) + surface (400, 40) = (500,
                 * 248) */
                CHECK(item.screen_position && item.screen_x == 500 && item.screen_y == 248);
                CHECK(gb_shell_popup_ticket(h.shell, pf, item.origin_index, item.event_index,
                                            &pticket) == 0);
                got_press = true;
            }
        }
        gb_pointer_frame_release(pf);
    }
    CHECK(got_enter && got_axis && pticket != nullptr);

    /* 3. Child xdg_popup inherits parent 2.0x ui_scale, scales xdg_positioner size & anchor rect,
     *    and live-resizes cleanly via gb_surface_popup_resize! */
    while (gb_shell_require(h.shell, GB_SHELL_POPUP) == -EAGAIN) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }
    struct gb_popup_policy ppol = {.width = 180,
                                   .height = 96,
                                   .rules = GB_POPUP_AUTO_EDGE | (GB_POPUP_AUTO_EDGE << 4) |
                                            GB_POPUP_GRAB | GB_POPUP_REACTIVE};
    struct gb_surface_config pcfg = {.color_policy = GB_COLOR_COMPOSITOR_DEFAULT,
                                     .width = 180,
                                     .height = 96,
                                     .preferred_width = 180,
                                     .preferred_height = 96,
                                     .accepts_input = true,
                                     .namespace = "gaybar-popup"};
    struct gb_sp120_rect anchor = {120 * 120, 0, 240 * 120, 36 * 120};
    struct gb_surface *psurf = nullptr;
    CHECK(gb_surface_popup_create(&psurf, h.shell, surf, pticket, &pcfg, ppol, anchor) == 0);
    gb_popup_ticket_release(&pticket);
    CHECK(gb_surface_ui_scale(psurf) == 240);
    struct gb_surface_buffer *pbuf = commit_solid_frame(&h, psurf, 1800 * 1024);
    struct gb_surface_status psst = {};
    CHECK(gb_surface_get_status(psurf, &psst) == 0);
    CHECK(W.surfaces[1].is_popup && W.surfaces[1].width == 360 && W.surfaces[1].height == 192 &&
          W.surfaces[1].anchor_x == 240 && W.surfaces[1].anchor_w == 240 &&
          W.surfaces[1].anchor_h == 72 && psst.geometry.width == 180 &&
          psst.geometry.height == 96 && psst.geometry.pixel_width == 360 &&
          psst.geometry.pixel_height == 192);
    CHECK(gb_surface_popup_resize(psurf, 264, 212, anchor) == 0);
    while (gb_surface_get_status(psurf, &psst) == 0 &&
           (psst.geometry.width != 264 || psst.geometry.height != 212)) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }
    CHECK(W.surfaces[1].width == 528 && W.surfaces[1].height == 424 &&
          psst.geometry.pixel_width == 528 && psst.geometry.pixel_height == 424);

    /* 4. Odd compositor configure height (41px at ui_scale = 1.25x) + exclusive_zone = -1 sentinel:
     *    verifies exact wp_viewport_set_source sub-pixel crop & GSF4/text geometry validity! */
    W.configure_w = 2560;
    W.configure_h = 41;
    struct gb_surface_config odd_cfg = {.color_policy = GB_COLOR_COMPOSITOR_DEFAULT,
                                        .ui_scale = 150,
                                        .height = 33,
                                        .preferred_width = 2048,
                                        .preferred_height = 33,
                                        .exclusive_zone = -1,
                                        .anchors = 13,
                                        .layer = 2,
                                        .namespace = "gaybar-odd"};
    struct gb_surface *odd_surf = nullptr;
    CHECK(gb_surface_create(&odd_surf, h.shell, oi.identity, &odd_cfg) == 0);
    struct gb_surface_buffer *odd_buf = commit_solid_frame(&h, odd_surf, 3000 * 1024);
    struct gb_surface_status ost = {};
    CHECK(gb_surface_get_status(odd_surf, &ost) == 0);
    CHECK(W.surfaces[2].exclusive_zone == -1 && W.surfaces[2].vp_dst_w == 2560 &&
          W.surfaces[2].vp_dst_h == 41 && W.surfaces[2].vp_src_w == 2560 * 256 &&
          W.surfaces[2].vp_src_h == 41 * 256);
    CHECK(ost.geometry.width == 2048 && ost.geometry.height == 33 && ost.geometry.scale == 150 &&
          ost.geometry.pixel_width == 2560 && ost.geometry.pixel_height == 42);
    CHECK(gb_text_geometry_validate(&(struct gb_text_geometry){
              .identity = 1,
              .width = ost.geometry.width,
              .height = ost.geometry.height,
              .pixel_width = ost.geometry.pixel_width,
              .pixel_height = ost.geometry.pixel_height,
              .stride = ost.geometry.pixel_width * 4u,
              .scale = ost.geometry.scale,
          }) == 0);

    CHECK(gb_surface_pointer_source(surf, nullptr) == 0);
    CHECK(gb_surface_buffer_destroy(&odd_buf) == 0);
    CHECK(gb_surface_close(odd_surf) == 0);
    while (gb_surface_destroy(&odd_surf) == -EBUSY) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }
    CHECK(gb_surface_buffer_destroy(&pbuf) == 0);
    CHECK(gb_surface_close(psurf) == 0);
    while (gb_surface_destroy(&psurf) == -EBUSY) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }
    CHECK(gb_surface_buffer_destroy(&buf) == 0);
    CHECK(gb_surface_close(surf) == 0);
    while (gb_surface_destroy(&surf) == -EBUSY) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }
    harness_stop(&h);
}

/* ---- 9. Exact sp120 dual Wayland regions, single-step ui_scale, autohide & sp120 popups ---- */
static void popup_glass_commits(struct client_harness *client, struct gb_surface *popup,
                                struct gb_surface_buffer *buffer)
{
    struct srv_surface *s = &W.surfaces[1];
    CHECK(gb_shell_require(client->shell, GB_SHELL_LIVE_GLASS) == -ENOTSUP);
    struct wl_global *global = wl_global_create(W.display, &gaybar_live_glass_manager_v2_interface,
                                                1, nullptr, bind_live_manager);
    CHECK(global);
    uint64_t end = test_deadline();
    while (gb_shell_require(client->shell, GB_SHELL_LIVE_GLASS)) {
        CHECK(test_now() < end);
        harness_pump(client, 1'000'000);
    }

    uint8_t group[56] = "GGE2", empty[16] = "GGE1";
    gb_put_u32(group + 4, 1);
    double data[] = {8, 1.25, -0.5, 100, 40, 10};
    memcpy(group + 8, data, sizeof(data));
    struct gb_panel_material material = {GB_MATERIAL_REGULAR_DARK, 15.f, 0.4f};
    struct gb_glass_feedback feedback = {};
    struct gb_frame frame;
    uint32_t expected = 0;
    for (unsigned i = 0; i != 7; ++i) {
        bool clear = i == 4 || i == 5;
        bool hover = i == 3;
        struct gb_bytes panes = clear ? (struct gb_bytes){empty, sizeof(empty)}
                                      : (struct gb_bytes){group, sizeof(group)};
        struct gb_surface_status st;
        CHECK(!gb_surface_get_status(popup, &st));
        uint64_t releases = st.releases;
        CHECK(!gb_surface_invalidate(popup, st.geometry.content + 1));
        CHECK(!gb_surface_begin_frame(popup, buffer, &frame));
        struct gb_frame stale = frame;
        ++stale.ticket;
        CHECK(gb_surface_stage_glass(popup, &stale, 1, material, 15, panes, 0, 0, &feedback,
                                     false) == -ESTALE);
        CHECK(!gb_surface_stage_glass(popup, &frame, clear ? 2 : 1, material, 15, panes, hover, 0,
                                      &feedback, hover));
        harness_pump(client, 1'000'000);
        CHECK(s->live_updates == expected && s->committed_lenses == (i > 1 && i <= 4));
        if (i == 0) {
            CHECK(gb_surface_finish_frame(popup, &frame, buffer, -ECANCELED) == -ECANCELED);
            continue;
        }
        CHECK(!gb_surface_finish_frame(popup, &frame, buffer, 0));
        do {
            CHECK(test_now() < end);
            harness_pump(client, 1'000'000);
            CHECK(!gb_surface_get_status(popup, &st));
        } while (st.frame_pending || st.releases == releases);
        /* First successful apply, changed lighting, and marker removal.
         * Repaint alone never rebuilds the group or reapplies its state. */
        expected += i == 1 || i == 3 || i == 4 || i == 6;
        CHECK(W.live_adds == 1 + (i == 6) && s->live_updates == expected &&
              s->committed_lenses == !clear);
        if (!clear)
            CHECK(s->live_hover == hover && s->live_flags == (hover ? 2u : 0u));
        CHECK(!s->has_committed_blur);
    }
    struct gb_surface_status st;
    CHECK(!gb_surface_get_status(popup, &st));
    CHECK(!gb_surface_invalidate(popup, st.geometry.content + 1));
    CHECK(!gb_surface_begin_frame(popup, buffer, &frame));
    struct gb_bytes panes = {group, sizeof(group)};
    CHECK(!gb_surface_stage_glass(popup, &frame, 1, material, 15, panes, 0, 0, &feedback, false));
    uint32_t commits = s->commits;
    wl_global_destroy(global);
    while (!gb_shell_require(client->shell, GB_SHELL_LIVE_GLASS)) {
        CHECK(test_now() < end);
        harness_pump(client, 1'000'000);
    }
    CHECK(gb_shell_require(client->shell, GB_SHELL_LIVE_GLASS) == -ENOTSUP);
    CHECK(gb_surface_finish_frame(popup, &frame, buffer, 0) == -ENOTSUP);
    CHECK(!gb_surface_get_status(popup, &st) && !st.rendering && !st.frame_pending);
    CHECK(s->commits == commits && s->live_updates == expected && s->committed_lenses);
    CHECK(!gb_surface_repaint(popup));
    CHECK(!gb_surface_begin_frame(popup, buffer, &frame));
    CHECK(gb_surface_stage_glass(popup, &frame, 1, material, 15, panes, 0, 0, &feedback, false) ==
          -ENOTSUP);
    CHECK(gb_surface_finish_frame(popup, &frame, buffer, -ENOTSUP) == -ENOTSUP);
}

static void test_wave9_sp120_regions_opaque_and_atomic_commit(void)
{
    /* Pass 1: Single-step sp120 outward input vs inward opaque across ui_scale
     * {120, 150, 160, 180, 240, binary64 1.234567} + clamping + zero double rounding. */
    struct client_harness h = {};
    harness_start(&h);
    uint64_t end = test_deadline();
    struct gb_output_info oi = {};
    CHECK(gb_shell_output(h.shell, 0, &oi) == 0);

    static const struct {
        gb_raster_scale ui_scale;
        uint32_t cfg_w, cfg_h;
        struct srv_rect exp_in;
        struct srv_rect exp_op;
    } scale_cases[] = {
        /* R1 = {1300, 140, 3640, 1940} sp120 = [10.8333, 1.1667, 30.3333, 16.1667] lpx:
         * Single-step exact differs from double rounding on 150/160/180/240! */
        {120u, 100, 40, {10, 1, 21, 16}, {11, 2, 19, 14}},
        {150u, 100, 40, {13, 1, 25, 20}, {14, 2, 23, 18}},
        {160u, 100, 40, {14, 1, 27, 21}, {15, 2, 25, 19}},
        {180u, 100, 40, {16, 1, 30, 24}, {17, 2, 28, 22}},
        {240u, 100, 40, {21, 2, 40, 31}, {22, 3, 38, 29}},
    };

    const struct gb_sp120_rect r1 = {1300, 140, 3640, 1940};
    for (unsigned i = 0; i < sizeof(scale_cases) / sizeof(*scale_cases); ++i) {
        W.configure_w = scale_cases[i].cfg_w;
        W.configure_h = scale_cases[i].cfg_h;
        struct gb_surface_config cfg = {.color_policy = GB_COLOR_COMPOSITOR_DEFAULT,
                                        .ui_scale = scale_cases[i].ui_scale,
                                        .height = 32,
                                        .preferred_width = 100,
                                        .preferred_height = 32,
                                        .exclusive_zone = 32,
                                        .anchors = 13,
                                        .layer = 2,
                                        .input_region_mode = GB_INPUT_REGION_INTERACTIVE,
                                        .accepts_input = true,
                                        .namespace = "gaybar-sp120"};
        struct gb_surface *surf = nullptr;
        unsigned sidx = W.surface_count;
        CHECK(gb_surface_create(&surf, h.shell, oi.identity, &cfg) == 0);
        CHECK(gb_surface_ui_scale(surf) == scale_cases[i].ui_scale);
        /* Wait for configure before staging so we can assert exact single-commit delta. */
        struct gb_surface_status st = {};
        while (!gb_surface_get_status(surf, &st) && !st.configured) {
            CHECK(test_now() < end);
            harness_pump(&h, 1'000'000);
        }
        uint32_t commits_before = W.surfaces[sidx].commits;
        /* Include R1 + partially out-of-bounds rect + fully negative/off-right/empty rects. */
        struct gb_sp120_rect in_rects[] = {
            r1,
            {-600, -240, 50000, 50000},
            {-500, -100, -10, 500},
            {200000, 0, 300000, 1200},
            {500, 500, 500, 900},
        };
        struct gb_sp120_rect op_rects[] = {
            r1,
            {130, 130, 140, 140}, /* sub-pixel collapses inward -> dropped */
            {-600, -240, 50000, 50000},
            {-500, -100, -10, 500},
        };
        CHECK(gb_surface_stage_frame_regions(surf, in_rects, 5, op_rects, 4) == 0);
        /* Staging MUST NOT trigger any standalone commit. */
        for (unsigned k = 0; k < 4; ++k)
            harness_pump(&h, 1'000'000);
        CHECK(W.surfaces[sidx].commits == commits_before);

        struct gb_surface_buffer *buf = nullptr;
        CHECK(gb_surface_buffer_create(&buf, surf, h.pool, i * 256u * 1024u,
                                       st.geometry.pixel_width, st.geometry.pixel_height,
                                       st.geometry.pixel_width * 4u) == 0);
        struct gb_frame frame = {};
        CHECK(gb_surface_begin_frame(surf, buf, &frame) == 0);
        CHECK(gb_surface_finish_frame(surf, &frame, buf, 0) == 0);
        while (!gb_surface_get_status(surf, &st) && (st.frame_pending || !st.releases)) {
            CHECK(test_now() < end);
            harness_pump(&h, 1'000'000);
        }
        /* Exactly ONE commit delivered buffer + input_region + opaque_region atomically! */
        CHECK(W.surfaces[sidx].commits == commits_before + 1);
        CHECK(W.surfaces[sidx].has_committed_region &&
              W.surfaces[sidx].committed_region.count == 2);
        CHECK(!memcmp(&W.surfaces[sidx].committed_region.rects[0], &scale_cases[i].exp_in,
                      sizeof(struct srv_rect)));
        CHECK(W.surfaces[sidx].committed_region.rects[1].x == 0 &&
              W.surfaces[sidx].committed_region.rects[1].y == 0 &&
              W.surfaces[sidx].committed_region.rects[1].width == (int32_t)scale_cases[i].cfg_w &&
              W.surfaces[sidx].committed_region.rects[1].height == (int32_t)scale_cases[i].cfg_h);

        CHECK(W.surfaces[sidx].has_committed_opaque &&
              W.surfaces[sidx].committed_opaque.count == 2);
        CHECK(!memcmp(&W.surfaces[sidx].committed_opaque.rects[0], &scale_cases[i].exp_op,
                      sizeof(struct srv_rect)));
        CHECK(W.surfaces[sidx].committed_opaque.rects[1].x == 0 &&
              W.surfaces[sidx].committed_opaque.rects[1].y == 0 &&
              W.surfaces[sidx].committed_opaque.rects[1].width == (int32_t)scale_cases[i].cfg_w &&
              W.surfaces[sidx].committed_opaque.rects[1].height == (int32_t)scale_cases[i].cfg_h);

        /* Exact multiple-of-90 drift check at ui_scale = 160 (4/3x):
         * u0=270 -> 270*160/14400 = 3.0 exact, u1=990 -> 990*160/14400 = 11.0 exact. */
        if (scale_cases[i].ui_scale == 160u) {
            struct gb_sp120_rect exact90 = {270, 180, 990, 900};
            uint32_t op_reqs = W.surfaces[sidx].opaque_region_requests;
            uint32_t in_reqs = W.surfaces[sidx].input_region_requests;
            CHECK(gb_surface_invalidate(surf, 2) == 0);
            CHECK(gb_surface_stage_frame_regions(surf, &exact90, 1, &exact90, 1) == 0);
            CHECK(gb_surface_begin_frame(surf, buf, &frame) == 0);
            CHECK(gb_surface_finish_frame(surf, &frame, buf, 0) == 0);
            while (!gb_surface_get_status(surf, &st) && (st.frame_pending || st.releases < 2)) {
                CHECK(test_now() < end);
                harness_pump(&h, 1'000'000);
            }
            CHECK(W.surfaces[sidx].commits == commits_before + 2);
            CHECK(W.surfaces[sidx].opaque_region_requests == op_reqs + 1);
            CHECK(W.surfaces[sidx].input_region_requests == in_reqs + 1);
            CHECK(W.surfaces[sidx].committed_region.count == 1 &&
                  W.surfaces[sidx].committed_region.rects[0].x == 3 &&
                  W.surfaces[sidx].committed_region.rects[0].y == 2 &&
                  W.surfaces[sidx].committed_region.rects[0].width == 8 &&
                  W.surfaces[sidx].committed_region.rects[0].height == 8);
            CHECK(W.surfaces[sidx].committed_opaque.count == 1 &&
                  W.surfaces[sidx].committed_opaque.rects[0].x == 3 &&
                  W.surfaces[sidx].committed_opaque.rects[0].y == 2 &&
                  W.surfaces[sidx].committed_opaque.rects[0].width == 8 &&
                  W.surfaces[sidx].committed_opaque.rects[0].height == 8);
        }

        CHECK(gb_surface_buffer_destroy(&buf) == 0);
        CHECK(gb_surface_close(surf) == 0);
        while (gb_surface_destroy(&surf) == -EBUSY) {
            CHECK(test_now() < end);
            harness_pump(&h, 1'000'000);
        }
    }

    /* Also test arbitrary binary64 tagged ui_scale = 1.234567 and resize re-clamping. */
    {
        gb_raster_scale bin_ui = gb_scale_from_factor(1.234567);
        CHECK((bin_ui & gb_scale_tag) != 0);
        W.configure_w = 100;
        W.configure_h = 40;
        struct gb_surface_config cfg = {.color_policy = GB_COLOR_COMPOSITOR_DEFAULT,
                                        .ui_scale = bin_ui,
                                        .height = 32,
                                        .preferred_width = 100,
                                        .preferred_height = 32,
                                        .anchors = 13,
                                        .layer = 2,
                                        .input_region_mode = GB_INPUT_REGION_INTERACTIVE,
                                        .accepts_input = true,
                                        .namespace = "gaybar-bin64"};
        struct gb_surface *surf = nullptr;
        unsigned sidx = W.surface_count;
        CHECK(gb_surface_create(&surf, h.shell, oi.identity, &cfg) == 0);
        /* u0 = 1200 (10 lpx) * 1.234567 = 12.34567 -> floor=12, ceil=13
         * u1 = 4800 (40 lpx) * 1.234567 = 49.38268 -> ceil=50, floor=49 */
        struct gb_sp120_rect rb = {1200, 240, 4800, 2400};
        CHECK(gb_surface_stage_frame_regions(surf, &rb, 1, &rb, 1) == 0);
        struct gb_surface_buffer *buf = commit_solid_frame(&h, surf, 6u * 256u * 1024u);
        CHECK(W.surfaces[sidx].has_committed_region &&
              W.surfaces[sidx].committed_region.count == 1 &&
              W.surfaces[sidx].committed_region.rects[0].x == 12 &&
              W.surfaces[sidx].committed_region.rects[0].y == 2 &&
              W.surfaces[sidx].committed_region.rects[0].width == 38 &&
              W.surfaces[sidx].committed_region.rects[0].height == 23);
        CHECK(W.surfaces[sidx].has_committed_opaque &&
              W.surfaces[sidx].committed_opaque.count == 1 &&
              W.surfaces[sidx].committed_opaque.rects[0].x == 13 &&
              W.surfaces[sidx].committed_opaque.rects[0].y == 3 &&
              W.surfaces[sidx].committed_opaque.rects[0].width == 36 &&
              W.surfaces[sidx].committed_opaque.rects[0].height == 21);

        /* Compositor shrinks surface to 30x20: next frame auto-reclamps opaque & input! */
        zwlr_layer_surface_v1_send_configure(W.surfaces[sidx].layer, ++W.surfaces[sidx].serial, 30,
                                             20);
        struct gb_surface_status st = {};
        while (!gb_surface_get_status(surf, &st) && !st.dirty) {
            CHECK(test_now() < end);
            harness_pump(&h, 1'000'000);
        }
        struct gb_surface_buffer *buf2 = nullptr;
        CHECK(gb_surface_buffer_create(&buf2, surf, h.pool, 7u * 256u * 1024u,
                                       st.geometry.pixel_width, st.geometry.pixel_height,
                                       st.geometry.pixel_width * 4u) == 0);
        struct gb_frame frame = {};
        CHECK(gb_surface_begin_frame(surf, buf2, &frame) == 0);
        CHECK(gb_surface_finish_frame(surf, &frame, buf2, 0) == 0);
        while (!gb_surface_get_status(surf, &st) && (st.frame_pending || st.releases < 2)) {
            CHECK(test_now() < end);
            harness_pump(&h, 1'000'000);
        }
        CHECK(W.surfaces[sidx].committed_region.rects[0].x == 12 &&
              W.surfaces[sidx].committed_region.rects[0].width == 18 &&
              W.surfaces[sidx].committed_region.rects[0].y == 2 &&
              W.surfaces[sidx].committed_region.rects[0].height == 18);
        CHECK(W.surfaces[sidx].committed_opaque.rects[0].x == 13 &&
              W.surfaces[sidx].committed_opaque.rects[0].width == 17 &&
              W.surfaces[sidx].committed_opaque.rects[0].y == 3 &&
              W.surfaces[sidx].committed_opaque.rects[0].height == 17);

        CHECK(gb_surface_buffer_destroy(&buf) == 0);
        CHECK(gb_surface_buffer_destroy(&buf2) == 0);
        CHECK(gb_surface_close(surf) == 0);
        while (gb_surface_destroy(&surf) == -EBUSY) {
            CHECK(test_now() < end);
            harness_pump(&h, 1'000'000);
        }
    }
    harness_stop(&h);

    /* Pass 2: Autohide clears & restores BOTH opaque_region and input_region, plus
     * exact single-step sp120 popup anchors & popup opaque_region. */
    harness_start(&h);
    CHECK(gb_shell_pointer_start(h.shell, 1 << 20) == 0);
    W.configure_w = 200;
    W.configure_h = 40;
    CHECK(gb_shell_output(h.shell, 0, &oi) == 0);
    struct gb_surface_config ah_cfg = {.color_policy = GB_COLOR_COMPOSITOR_DEFAULT,
                                       .ui_scale = 150u, /* 1.25x */
                                       .height = 32,
                                       .preferred_width = 160,
                                       .preferred_height = 32,
                                       .exclusive_zone = 32,
                                       .anchors = 13,
                                       .layer = 2,
                                       .input_region_mode = GB_INPUT_REGION_INTERACTIVE,
                                       .accepts_input = true,
                                       .popup_actions = true,
                                       .autohide = true,
                                       .reveal_ns = 15'000'000,
                                       .hide_ns = 20'000'000,
                                       .namespace = "gaybar-ah-op"};
    struct gb_surface *surf = nullptr;
    CHECK(gb_surface_create(&surf, h.shell, oi.identity, &ah_cfg) == 0);
    static unsigned wave9_dummy_snap;
    struct gb_pointer_source src = {.owner = &wave9_dummy_snap, .capture = wave8_ptr_capture};
    CHECK(gb_surface_pointer_source(surf, &src) == 0);
    CHECK(gb_surface_stage_frame_regions(surf, &r1, 1, &r1, 1) == 0);

    while (!W.pointer || !W.surfaces[0].configured_sent) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }
    struct gb_surface_buffer *buf = commit_solid_frame(&h, surf, 0);
    CHECK(W.surfaces[0].has_committed_region && W.surfaces[0].has_committed_opaque);
    CHECK(W.surfaces[0].committed_opaque.count == 1 &&
          W.surfaces[0].committed_opaque.rects[0].x == 14 &&
          W.surfaces[0].committed_opaque.rects[0].width == 23);

    /* Wait for autohide retract: BOTH input_region AND opaque_region MUST clear to nullptr! */
    while (W.surfaces[0].margins[0] != -39) {
        CHECK(test_now() < end);
        harness_pump(&h, 5'000'000);
    }
    CHECK(!W.surfaces[0].has_committed_region && !W.surfaces[0].has_committed_opaque);

    /* Reveal via pointer enter: BOTH input_region AND opaque_region MUST restore! */
    wl_pointer_send_enter(W.pointer, 10, W.surfaces[0].res, 20 * 256, 0);
    wl_pointer_send_frame(W.pointer);
    while (W.surfaces[0].margins[0] != 0) {
        CHECK(test_now() < end);
        harness_pump(&h, 5'000'000);
    }
    CHECK(W.surfaces[0].has_committed_region && W.surfaces[0].has_committed_opaque &&
          W.surfaces[0].committed_opaque.count == 1 &&
          W.surfaces[0].committed_opaque.rects[0].x == 14 &&
          W.surfaces[0].committed_opaque.rects[0].width == 23);

    /* Exact sp120 popup anchor helper validation + single-step outward scaling + clamping. */
    struct gb_popup_rect proj = {};
    CHECK(gb_surface_popup_anchor(surf, r1, &proj) == 0 && proj.x == 13 && proj.y == 1 &&
          proj.width == 25 && proj.height == 20);
    CHECK(gb_surface_popup_anchor(surf, (struct gb_sp120_rect){-500, -500, 50000, 50000}, &proj) ==
              0 &&
          proj.x == 0 && proj.y == 0 && proj.width == 200 && proj.height == 40);
    CHECK(gb_surface_popup_anchor(surf, (struct gb_sp120_rect){10, 10, 10, 20}, &proj) == -EINVAL);
    CHECK(gb_surface_popup_anchor(surf, (struct gb_sp120_rect){50000, 0, 60000, 1200}, &proj) ==
          -ESTALE);

    /* Mint popup ticket and create + reposition + resize via exact sp120 APIs + popup opaque. */
    struct gb_pointer_frame *pf = nullptr;
    while (gb_shell_pointer_next(h.shell, &pf) == 1)
        gb_pointer_frame_release(pf);
    wl_pointer_send_button(W.pointer, 11, 100, BTN_LEFT, WL_POINTER_BUTTON_STATE_PRESSED);
    wl_pointer_send_button(W.pointer, 12, 101, BTN_LEFT, WL_POINTER_BUTTON_STATE_RELEASED);
    wl_pointer_send_frame(W.pointer);
    while (gb_shell_pointer_next(h.shell, &pf) == 0) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }
    struct gb_pointer_cursor cur = {};
    struct gb_pointer_item item = {};
    gb_pointer_frame_begin(&cur);
    CHECK(gb_pointer_frame_next(pf, &cur, &item) == 1 && item.event->kind == GB_POINTER_BUTTON);
    struct gb_popup_ticket *ticket = nullptr;
    CHECK(gb_shell_popup_ticket(h.shell, pf, item.origin_index, item.event_index, &ticket) == 0);
    gb_pointer_frame_release(pf);
    while (gb_shell_require(h.shell, GB_SHELL_POPUP) == -EAGAIN) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }
    struct gb_popup_policy ppol = {.width = 120,
                                   .height = 64,
                                   .rules = GB_POPUP_AUTO_EDGE | (GB_POPUP_AUTO_EDGE << 4) |
                                            GB_POPUP_GRAB | GB_POPUP_REACTIVE};
    struct gb_surface_config pcfg = {.color_policy = GB_COLOR_COMPOSITOR_DEFAULT,
                                     .width = 120,
                                     .height = 64,
                                     .preferred_width = 120,
                                     .preferred_height = 64,
                                     .accepts_input = true,
                                     .native_face = true,
                                     .namespace = "gaybar-popup-sp120"};
    struct gb_surface *psurf = nullptr;
    CHECK(gb_surface_popup_create(&psurf, h.shell, surf, ticket, &pcfg, ppol, r1) == 0);
    gb_popup_ticket_release(&ticket);
    /* Popup surface also supports atomic staged opaque_region! */
    struct gb_sp120_rect pop_op = {120, 120, 11880,
                                   6240}; /* [1..99]x[1..52] * 1.25 = [2..123]x[2..65] */
    CHECK(gb_surface_stage_frame_regions(psurf, nullptr, 0, &pop_op, 1) == 0);
    struct gb_surface_buffer *pbuf = commit_solid_frame(&h, psurf, 512u * 1024u);
    CHECK(W.surfaces[1].is_popup && W.surfaces[1].anchor_x == 13 && W.surfaces[1].anchor_y == 1 &&
          W.surfaces[1].anchor_w == 25 && W.surfaces[1].anchor_h == 20);
    CHECK(W.surfaces[1].has_committed_opaque && W.surfaces[1].committed_opaque.count == 1 &&
          W.surfaces[1].committed_opaque.rects[0].x == 2 &&
          W.surfaces[1].committed_opaque.rects[0].y == 2 &&
          W.surfaces[1].committed_opaque.rects[0].width == 121 &&
          W.surfaces[1].committed_opaque.rects[0].height == 63);

    popup_glass_commits(&h, psurf, pbuf);

    /* Reposition & resize popup via exact sp120 anchor! */
    struct gb_sp120_rect r2 = {2400, 140, 6040, 1940}; /* [20..50.333] * 1.25 = [25..63] */
    CHECK(gb_surface_popup_reposition(psurf, r2) == 0);
    while (W.surfaces[1].anchor_x != 25) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }
    CHECK(W.surfaces[1].anchor_w == 38 && W.surfaces[1].anchor_h == 20);
    CHECK(gb_surface_popup_resize(psurf, 160, 80, r1) == 0);
    while (W.surfaces[1].width != 200 || W.surfaces[1].anchor_x != 13) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }
    CHECK(W.surfaces[1].height == 100 && W.surfaces[1].anchor_w == 25);

    CHECK(gb_surface_pointer_source(surf, nullptr) == 0);
    CHECK(gb_surface_buffer_destroy(&pbuf) == 0);
    CHECK(gb_surface_close(psurf) == 0);
    while (gb_surface_destroy(&psurf) == -EBUSY) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }
    CHECK(gb_surface_buffer_destroy(&buf) == 0);
    CHECK(gb_surface_close(surf) == 0);
    while (gb_surface_destroy(&surf) == -EBUSY) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }
    harness_stop(&h);
}

/* ---- 10. Wave-2c GSP2 Patch Emitter, Zero-Memfd Semantics & Exact sp120 Popup Anchors ---- */
static struct gb_model *make_text_model(const char *col0, const char *val0)
{
    struct gb_column_spec cols[1] = {
        {.name = {(const uint8_t *)col0, (uint32_t)strlen(col0)}, .kind = GB_VALUE_TEXT}};
    uint32_t vlen = (uint32_t)strlen(val0), len = 0;
    CHECK(gb_model_size(cols, 1, 1, vlen, &len) == 0);
    uint8_t *raw = calloc(1, len);
    CHECK(raw);
    struct gb_write_column fields[1] = {};
    struct gb_model_writer w = {};
    CHECK(gb_model_write_begin(&w, raw, len, cols, fields, 1, 1, vlen, 1, 1) == 0);
    CHECK(gb_model_write_id(&w, 0, 0) == 0);
    CHECK(gb_model_write_text(&w, 0, 0, (struct gb_bytes){(const uint8_t *)val0, vlen}) == 0);
    struct gb_model *m = nullptr;
    struct gb_model_error merr = {};
    CHECK(gb_model_prepare(&m, raw, len, &merr) == 0);
    free(raw);
    return m;
}

static int single_rgba_pixel_at(const void *owner, uint32_t index,
                                struct gb_pixel_representation *out)
{
    if (index != 0)
        return -ENOENT;
    *out = (struct gb_pixel_representation){
        .pixels = owner, .bytes = 4, .width = 1, .height = 1, .ordinal = 0};
    return 0;
}

static struct gb_pixel_asset *make_1x1_asset(struct gb_pixel_pool *pool, uint8_t r, uint8_t g,
                                             uint8_t b, uint8_t a)
{
    uint8_t rgba[4] = {r, g, b, a};
    struct gb_pixel_source src = {
        .owner = rgba, .count = 1, .order = GB_PIXELS_RGBA8, .at = single_rgba_pixel_at};
    struct gb_pixel_encoder enc = {};
    CHECK(gb_pixels_encode_begin(&enc, &src) == 0);
    struct gb_pixel_asset *up = nullptr, *asset = nullptr;
    CHECK(gb_pixel_upload_begin(pool, enc.length, &up) == 0);
    for (;;) {
        struct gb_bytes chunk = {};
        int n = gb_pixels_encode_next(&enc, 256, &chunk);
        CHECK(n >= 0);
        if (!n)
            break;
        CHECK(gb_pixel_upload_append(up, chunk) == 0);
        CHECK(gb_pixels_encode_consume(&enc, chunk.length) == 0);
    }
    struct gb_pixel_error perr = {};
    CHECK(gb_pixel_upload_finish(&up, &asset, &perr) == 0 && asset != nullptr);
    return asset;
}

static struct gb_presentation_snapshot *run_pres_pass(struct gb_presentation_state *pstate,
                                                      struct gb_view_snapshot *vsnap)
{
    int r = gb_presentation_begin(pstate, vsnap);
    CHECK(r >= 0);
    if (r == 0) {
        while (gb_presentation_progress(pstate, 256) == 0) {
        }
    }
    struct gb_presentation_snapshot *snap = gb_presentation_capture(pstate);
    CHECK(snap != nullptr);
    return snap;
}

static uint64_t find_view_by_text(const struct gb_declarations *decl,
                                  const struct gb_view_snapshot *vsnap, const char *needle)
{
    const struct gb_view_topology *topo = gb_view_snapshot_topology(vsnap);
    uint64_t n = gb_view_topology_count(topo);
    const struct gb_view_node *nodes = gb_view_topology_nodes(topo);
    size_t nlen = strlen(needle);
    for (uint64_t i = 0; i < n; ++i) {
        if (gb_view_node_kind(&nodes[i]) != GB_VIEW_TEXT)
            continue;
        struct gb_bytes lit = {};
        if (gb_declarations_text_literal(decl, gb_view_node_definition(&nodes[i]), &lit) == 0 &&
            lit.length == nlen && !memcmp(lit.data, needle, nlen))
            return i;
    }
    return UINT64_MAX;
}

static void test_wave10_gsp2_patch_semantics_and_sp120_popup_anchors(void)
{
    /* ---- Part A: GB_PATCH_TEXT (>64 leaves across CoW chunks, UTF-8, empty, 4K->8K growth) ----
     */
    {
        char kdl[16384];
        size_t pos = 0;
        pos += (size_t)snprintf(kdl + pos, sizeof(kdl) - pos,
                                "schema 1\n"
                                "provider p module=p.wasm\n"
                                "view main layout=row {\n");
        for (unsigned i = 0; i < 68; ++i)
            pos += (size_t)snprintf(kdl + pos, sizeof(kdl) - pos, "text s%u\n", i);
        pos += (size_t)snprintf(kdl + pos, sizeof(kdl) - pos,
                                "text {\n"
                                "    source provider=p table=t row=0\n"
                                "    parts { - column=v }\n"
                                "}\n"
                                "text tail\n"
                                "}\n"
                                "output view=main\n");
        CHECK(pos < sizeof(kdl));

        struct gb_declarations *decl = style_compile(kdl);
        struct gb_epoch_allocator epochs;
        gb_epoch_init(&epochs, 1);
        struct gb_view_program *vprog = nullptr;
        CHECK(gb_view_program_create(&vprog, decl, 1 << 24, nullptr) == 0);
        struct gb_view_state *vstate = nullptr;
        CHECK(gb_view_state_create(&vstate, vprog, 0, &epochs, 1 << 24) == 0);

        struct gb_model *m1 = make_text_model("v", "alpha");
        struct gb_view_input in1 = {m1, 1, false};
        CHECK(gb_view_state_begin(vstate, &in1, 1) == 0);
        while (gb_view_state_progress(vstate, 1024) == 0) {
        }
        struct gb_view_snapshot *vs1 = gb_view_state_snapshot(vstate);

        struct gb_style_engine *seng = nullptr;
        struct gb_style_sheet *sheet = nullptr;
        struct gb_box_tree *btree = nullptr;
        struct gb_presentation_program *pprog = nullptr;
        struct gb_text_budget *tbud = nullptr;
        struct gb_presentation_state *pstate = nullptr;
        struct gb_style_error sterr = {};
        CHECK(gb_style_engine_create(&seng, decl, nullptr, 0, 1 << 22) == 0);
        CHECK(gb_style_sheet_prepare(seng, vs1, &sheet, &sterr) == 0);
        CHECK(gb_box_tree_prepare(sheet, 1 << 20, &btree, &sterr) == 0);
        CHECK(gb_presentation_program_create(&pprog, btree, vs1, 1 << 22, &sterr) == 0);
        CHECK(gb_text_budget_create(&tbud, 1 << 20) == 0);
        CHECK(gb_presentation_state_create(&pstate, pprog, &epochs, tbud, 16384, 1 << 22) == 0);

        struct gb_presentation_snapshot *ps1 = run_pres_pass(pstate, vs1);

        /* Same-topology text update (UTF-8 multi-byte in 2nd 64-entry chunk) */
        struct gb_model *m2 = make_text_model("v", "beta-\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e");
        struct gb_view_input in2 = {m2, 1, false};
        CHECK(gb_view_state_begin(vstate, &in2, 1) == 0);
        while (gb_view_state_progress(vstate, 1024) == 0) {
        }
        struct gb_view_snapshot *vs2 = gb_view_state_snapshot(vstate);
        struct gb_presentation_snapshot *ps2 = run_pres_pass(pstate, vs2);

        CHECK(gb_presentation_patch_eligible(ps1, ps2));
        CHECK(!gb_presentation_patch_eligible(ps1, ps1));
        CHECK(!gb_presentation_patch_eligible(ps2, ps1));

        uint8_t small_buf[32];
        uint32_t out_len = 0;
        CHECK(gb_presentation_encode_patch(ps1, ps2, 7, small_buf, sizeof(small_buf), &out_len) ==
              -ENOSPC);
        CHECK(gb_presentation_encode_patch(ps2, ps1, 7, small_buf, sizeof(small_buf), &out_len) ==
              -EXDEV);

        uint8_t patch_buf[1024];
        CHECK(gb_presentation_encode_patch(ps1, ps2, 7, patch_buf, sizeof(patch_buf), &out_len) ==
              0);
        struct gb_render_patch_header hdr = {};
        CHECK(gb_render_patch_validate(patch_buf, out_len, &hdr) == 0);
        CHECK(hdr.scene == 7 && hdr.base_revision == gb_presentation_revision(ps1) &&
              hdr.revision == gb_presentation_revision(ps2) && hdr.op_count == 1 && hdr.flags == 0);
        struct gb_render_patch_op op = {};
        uint32_t consumed = 0;
        CHECK(gb_render_patch_op_read(patch_buf + GB_RENDER_PATCH_BYTES,
                                      out_len - GB_RENDER_PATCH_BYTES, &op, &consumed) == 0);
        CHECK(op.kind == GB_PATCH_TEXT && op.flags == 0 && op.node == 69 &&
              op.text.length == strlen("beta-\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e") &&
              !memcmp(op.text.data, "beta-\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e", op.text.length));

        /* Empty string update (param == 0, 16-byte op) */
        struct gb_model *m3 = make_text_model("v", "");
        struct gb_view_input in3 = {m3, 1, false};
        CHECK(gb_view_state_begin(vstate, &in3, 1) == 0);
        while (gb_view_state_progress(vstate, 1024) == 0) {
        }
        struct gb_view_snapshot *vs3 = gb_view_state_snapshot(vstate);
        struct gb_presentation_snapshot *ps3 = run_pres_pass(pstate, vs3);
        CHECK(gb_presentation_encode_patch(ps2, ps3, 7, patch_buf, sizeof(patch_buf), &out_len) ==
              0);
        CHECK(gb_render_patch_validate(patch_buf, out_len, &hdr) == 0 && hdr.op_count == 1);
        CHECK(gb_render_patch_op_read(patch_buf + GB_RENDER_PATCH_BYTES,
                                      out_len - GB_RENDER_PATCH_BYTES, &op, &consumed) == 0);
        CHECK(op.kind == GB_PATCH_TEXT && op.param == 0 && op.text.length == 0 &&
              consumed == GB_RENDER_PATCH_OP_BYTES);

        /* Large >4 KiB text update tests gb_image_encoder_try_patch buffer growth & max_bytes */
        char *big_str = malloc(6001);
        CHECK(big_str);
        memset(big_str, 'Z', 6000);
        big_str[6000] = 0;
        struct gb_model *m4 = make_text_model("v", big_str);
        struct gb_view_input in4 = {m4, 1, false};
        CHECK(gb_view_state_begin(vstate, &in4, 1) == 0);
        while (gb_view_state_progress(vstate, 1024) == 0) {
        }
        struct gb_view_snapshot *vs4 = gb_view_state_snapshot(vstate);
        struct gb_presentation_snapshot *ps4 = run_pres_pass(pstate, vs4);

        uint8_t *dyn_buf = nullptr;
        uint32_t dyn_cap = 0, dyn_len = 0;
        CHECK(gb_image_encoder_try_patch(7, ps3, ps4, 1024, &dyn_buf, &dyn_cap, &dyn_len) ==
              -ENOSPC);
        CHECK(gb_image_encoder_try_patch(7, ps3, ps4, 65536, &dyn_buf, &dyn_cap, &dyn_len) == 0);
        CHECK(dyn_cap >= 8192 && dyn_len > 6000);
        CHECK(gb_render_patch_validate(dyn_buf, dyn_len, &hdr) == 0 && hdr.op_count == 1);
        CHECK(gb_render_patch_op_read(dyn_buf + GB_RENDER_PATCH_BYTES,
                                      dyn_len - GB_RENDER_PATCH_BYTES, &op, &consumed) == 0 &&
              op.kind == GB_PATCH_TEXT && op.text.length == 6000 &&
              !memcmp(op.text.data, big_str, 6000));
        free(dyn_buf);
        free(big_str);

        /* Different gb_presentation_program pointer -> rejected with -EXDEV */
        struct gb_presentation_program *pprog2 = nullptr;
        struct gb_presentation_state *pstate2 = nullptr;
        CHECK(gb_presentation_program_create(&pprog2, btree, vs1, 1 << 22, &sterr) == 0);
        CHECK(gb_presentation_state_create(&pstate2, pprog2, &epochs, tbud, 16384, 1 << 22) == 0);
        struct gb_presentation_snapshot *ps_other = run_pres_pass(pstate2, vs1);
        CHECK(!gb_presentation_patch_eligible(ps1, ps_other));
        CHECK(gb_presentation_encode_patch(ps1, ps_other, 7, patch_buf, sizeof(patch_buf),
                                           &out_len) == -EXDEV);

        gb_presentation_snapshot_release(ps_other);
        gb_presentation_state_destroy(&pstate2);
        gb_presentation_program_release(pprog2);
        gb_presentation_snapshot_release(ps4);
        gb_presentation_snapshot_release(ps3);
        gb_presentation_snapshot_release(ps2);
        gb_presentation_snapshot_release(ps1);
        gb_view_snapshot_release(vs4);
        gb_view_snapshot_release(vs3);
        gb_view_snapshot_release(vs2);
        gb_view_snapshot_release(vs1);
        gb_model_release(m4);
        gb_model_release(m3);
        gb_model_release(m2);
        gb_model_release(m1);
        gb_presentation_state_destroy(&pstate);
        gb_text_budget_release(tbud);
        gb_presentation_program_release(pprog);
        gb_box_tree_release(btree);
        gb_style_sheet_release(sheet);
        gb_style_engine_destroy(&seng);
        gb_view_state_destroy(&vstate);
        gb_view_program_release(vprog);
        gb_declarations_destroy(&decl);
    }

    /* ---- Part B: GB_PATCH_BG, GB_PATCH_VISUAL (+CLEAR_VISUAL), GB_PATCH_SCROLL,
     *              GB_PATCH_FOLLOWER & Image/Provider Rejection ---- */
    {
        const char *kdl = "schema 1\n"
                          "provider p module=p.wasm\n"
                          "view main layout=row {\n"
                          "    row {\n"
                          "        style background=\"#112233\" {\n"
                          "            hover background=\"#445566\"\n"
                          "            active background=\"#778899\" border_radius=8 opacity=0.75\n"
                          "        }\n"
                          "        text btnA\n"
                          "    }\n"
                          "    row {\n"
                          "        style background=\"#102030\" border_radius=6 { hover "
                          "background=\"#405060\" border_radius=0 }\n"
                          "        text btnB\n"
                          "    }\n"
                          "    row {\n"
                          "        style { hover color=\"#ff2244\" }\n"
                          "        text btnC\n"
                          "    }\n"
                          "    scroll {\n"
                          "        style width=80 height=30\n"
                          "        text sc0 { style width=80 height=100 }\n"
                          "    }\n"
                          "    scroll {\n"
                          "        style width=80 height=30\n"
                          "        text sc1 { style width=80 height=100 }\n"
                          "    }\n"
                          "    row {\n"
                          "        row {\n"
                          "            style follower=#true\n"
                          "            (array)children\n"
                          "        }\n"
                          "        row {\n"
                          "            style follower=#true follower_tau=\"30ms\"\n"
                          "            (array)children\n"
                          "        }\n"
                          "        row { text tab1 }\n"
                          "        row { text tab2 }\n"
                          "        row { text tab3 }\n"
                          "    }\n"
                          "    image { style width=16 height=16 }\n"
                          "    provider p\n"
                          "}\n"
                          "output view=main\n";

        struct gb_declarations *decl = style_compile(kdl);
        struct gb_epoch_allocator epochs;
        gb_epoch_init(&epochs, 1);
        struct gb_view_program *vprog = nullptr;
        CHECK(gb_view_program_create(&vprog, decl, 1 << 24, nullptr) == 0);
        struct gb_view_state *vstate = nullptr;
        CHECK(gb_view_state_create(&vstate, vprog, 0, &epochs, 1 << 24) == 0);
        CHECK(gb_view_state_begin(vstate, nullptr, 0) == 0);
        while (gb_view_state_progress(vstate, 1024) == 0) {
        }
        struct gb_view_snapshot *vsnap = gb_view_state_snapshot(vstate);
        const struct gb_view_topology *topo = gb_view_snapshot_topology(vsnap);
        const struct gb_view_node *vnodes = gb_view_topology_nodes(topo);
        uint64_t vcount = gb_view_topology_count(topo);

        struct gb_style_engine *seng = nullptr;
        struct gb_style_sheet *sheet = nullptr;
        struct gb_box_tree *btree = nullptr;
        struct gb_presentation_program *pprog = nullptr;
        struct gb_text_budget *tbud = nullptr;
        struct gb_presentation_state *pstate = nullptr;
        struct gb_style_error sterr = {};
        CHECK(gb_style_engine_create(&seng, decl, nullptr, 0, 1 << 22) == 0);
        CHECK(gb_style_sheet_prepare(seng, vsnap, &sheet, &sterr) == 0);
        CHECK(gb_box_tree_prepare(sheet, 1 << 20, &btree, &sterr) == 0);
        CHECK(gb_presentation_program_create(&pprog, btree, vsnap, 1 << 22, &sterr) == 0);
        CHECK(gb_text_budget_create(&tbud, 1 << 20) == 0);
        CHECK(gb_presentation_state_create(&pstate, pprog, &epochs, tbud, 4096, 1 << 22) == 0);

        uint64_t v_txtA = find_view_by_text(decl, vsnap, "btnA");
        uint64_t v_txtB = find_view_by_text(decl, vsnap, "btnB");
        uint64_t v_txtC = find_view_by_text(decl, vsnap, "btnC");
        uint64_t v_tab1_txt = find_view_by_text(decl, vsnap, "tab1");
        uint64_t v_tab2_txt = find_view_by_text(decl, vsnap, "tab2");
        uint64_t v_tab3_txt = find_view_by_text(decl, vsnap, "tab3");
        CHECK(v_txtA != UINT64_MAX && v_txtB != UINT64_MAX && v_txtC != UINT64_MAX &&
              v_tab1_txt != UINT64_MAX && v_tab2_txt != UINT64_MAX && v_tab3_txt != UINT64_MAX);
        uint64_t v_btnA = v_txtA - vnodes[v_txtA].parent_distance;
        uint64_t v_btnB = v_txtB - vnodes[v_txtB].parent_distance;
        uint64_t v_tab1 = v_tab1_txt - vnodes[v_tab1_txt].parent_distance;
        uint64_t v_tab2 = v_tab2_txt - vnodes[v_tab2_txt].parent_distance;
        uint64_t v_tab3 = v_tab3_txt - vnodes[v_tab3_txt].parent_distance;
        uint64_t v_sc0 = UINT64_MAX, v_img = UINT64_MAX, v_prov = UINT64_MAX;
        uint64_t v_f0 = UINT64_MAX, v_f1 = UINT64_MAX;
        uint64_t v_tab_parent = v_tab1 - vnodes[v_tab1].parent_distance;
        for (uint64_t i = 0; i < vcount; ++i) {
            uint8_t k = gb_view_node_kind(&vnodes[i]);
            if (k == GB_VIEW_SCROLL && v_sc0 == UINT64_MAX)
                v_sc0 = i;
            else if (k == GB_VIEW_IMAGE)
                v_img = i;
            else if (k == GB_VIEW_PROVIDER)
                v_prov = i;
            else if (k == GB_VIEW_ROW && vnodes[i].parent_distance &&
                     i - vnodes[i].parent_distance == v_tab_parent && i < v_tab1) {
                if (v_f0 == UINT64_MAX)
                    v_f0 = i;
                else if (v_f1 == UINT64_MAX)
                    v_f1 = i;
            }
        }
        CHECK(v_sc0 != UINT64_MAX && v_img != UINT64_MAX && v_prov != UINT64_MAX &&
              v_f0 != UINT64_MAX && v_f1 != UINT64_MAX);

        struct gb_presentation_snapshot *s0 = run_pres_pass(pstate, vsnap);
        uint8_t buf[4096];
        uint32_t len = 0;
        struct gb_render_patch_header hdr = {};
        struct gb_render_patch_op op = {};
        uint32_t cons = 0;

        /* 1. Node A plain base -> plain hover -> GB_PATCH_BG without CLEAR_VISUAL */
        CHECK(gb_presentation_set_pointer_state(pstate, vnodes[v_txtA].identity, 0) == 1);
        struct gb_presentation_snapshot *s1 = run_pres_pass(pstate, vsnap);
        CHECK(gb_presentation_encode_patch(s0, s1, 11, buf, sizeof(buf), &len) == 0);
        CHECK(gb_render_patch_validate(buf, len, &hdr) == 0 && hdr.op_count == 1);
        CHECK(gb_render_patch_op_read(buf + GB_RENDER_PATCH_BYTES, len - GB_RENDER_PATCH_BYTES, &op,
                                      &cons) == 0);
        CHECK(op.kind == GB_PATCH_BG && op.flags == 0 && op.param == 0xff445566u &&
              op.node == gb_box_tree_owner(btree, v_btnA));

        /* 2. Node A hover -> active (rich visual: radius=8, opacity=0.75) -> GB_PATCH_VISUAL */
        CHECK(gb_presentation_set_pointer_state(pstate, vnodes[v_txtA].identity,
                                                vnodes[v_txtA].identity) == 1);
        struct gb_presentation_snapshot *s2 = run_pres_pass(pstate, vsnap);
        CHECK(gb_presentation_encode_patch(s1, s2, 11, buf, sizeof(buf), &len) == 0);
        CHECK(gb_render_patch_validate(buf, len, &hdr) == 0 && hdr.op_count == 1);
        CHECK(gb_render_patch_op_read(buf + GB_RENDER_PATCH_BYTES, len - GB_RENDER_PATCH_BYTES, &op,
                                      &cons) == 0);
        CHECK(op.kind == GB_PATCH_VISUAL && op.param == 0xff778899u);
        struct gb_visual_style vis = {};
        memcpy(&vis, op.visual.data, sizeof(vis));
        CHECK(gb_visual_style_validate(&vis) == 0 && fabsf(vis.opacity - 0.75f) < 1e-5f &&
              fabsf(vis.border_radius[0] - 8.0f) < 1e-5f);

        /* 3. Node A rich active -> plain base -> GB_PATCH_BG with GB_PATCH_BG_CLEAR_VISUAL */
        CHECK(gb_presentation_set_pointer_state(pstate, 0, 0) == 1);
        struct gb_presentation_snapshot *s3 = run_pres_pass(pstate, vsnap);
        CHECK(gb_presentation_encode_patch(s2, s3, 11, buf, sizeof(buf), &len) == 0);
        CHECK(gb_render_patch_validate(buf, len, &hdr) == 0 && hdr.op_count == 1);
        CHECK(gb_render_patch_op_read(buf + GB_RENDER_PATCH_BYTES, len - GB_RENDER_PATCH_BYTES, &op,
                                      &cons) == 0);
        CHECK(op.kind == GB_PATCH_BG && op.flags == GB_PATCH_BG_CLEAR_VISUAL &&
              op.param == 0xff112233u);

        /* 4. Node B rich base (radius=6) -> plain hover (radius=0) MUST emit GB_PATCH_VISUAL! */
        CHECK(gb_presentation_set_pointer_state(pstate, vnodes[v_txtB].identity, 0) == 1);
        struct gb_presentation_snapshot *s4 = run_pres_pass(pstate, vsnap);
        CHECK(gb_presentation_encode_patch(s3, s4, 11, buf, sizeof(buf), &len) == 0);
        CHECK(gb_render_patch_validate(buf, len, &hdr) == 0 && hdr.op_count == 1);
        CHECK(gb_render_patch_op_read(buf + GB_RENDER_PATCH_BYTES, len - GB_RENDER_PATCH_BYTES, &op,
                                      &cons) == 0);
        CHECK(op.kind == GB_PATCH_VISUAL && op.param == 0xff405060u &&
              op.node == gb_box_tree_owner(btree, v_btnB));
        memcpy(&vis, op.visual.data, sizeof(vis));
        CHECK(gb_visual_style_is_plain(&vis));

        /* 5. Node B plain hover -> rich base restores radius=6 via GB_PATCH_VISUAL */
        CHECK(gb_presentation_set_pointer_state(pstate, 0, 0) == 1);
        struct gb_presentation_snapshot *s5 = run_pres_pass(pstate, vsnap);
        CHECK(gb_presentation_encode_patch(s4, s5, 11, buf, sizeof(buf), &len) == 0);
        CHECK(gb_render_patch_validate(buf, len, &hdr) == 0 && hdr.op_count == 1);
        CHECK(gb_render_patch_op_read(buf + GB_RENDER_PATCH_BYTES, len - GB_RENDER_PATCH_BYTES, &op,
                                      &cons) == 0 &&
              op.kind == GB_PATCH_VISUAL && op.param == 0xff102030u);
        memcpy(&vis, op.visual.data, sizeof(vis));
        CHECK(fabsf(vis.border_radius[0] - 6.0f) < 1e-5f);

        /* 6. Node C container hover foreground propagates to child GB_VIEW_TEXT */
        CHECK(gb_presentation_set_pointer_state(pstate, vnodes[v_txtC].identity, 0) == 1);
        struct gb_presentation_snapshot *s6 = run_pres_pass(pstate, vsnap);
        CHECK(gb_presentation_encode_patch(s5, s6, 11, buf, sizeof(buf), &len) == 0);
        CHECK(gb_render_patch_validate(buf, len, &hdr) == 0 && hdr.op_count == 2);
        uint32_t off_c = GB_RENDER_PATCH_BYTES;
        bool saw_child_fg = false;
        for (uint32_t k = 0; k < hdr.op_count; ++k) {
            CHECK(gb_render_patch_op_read(buf + off_c, len - off_c, &op, &cons) == 0 &&
                  op.kind == GB_PATCH_VISUAL);
            off_c += cons;
            if (op.node == gb_box_tree_owner(btree, v_txtC)) {
                memcpy(&vis, op.visual.data, sizeof(vis));
                CHECK((vis.flags & GB_VISUAL_HAS_FG_LINEAR) && vis.foreground_linear.r > 0.9f &&
                      vis.foreground_linear.g < 0.05f && vis.foreground_linear.a > 0.99f);
                saw_child_fg = true;
            }
        }
        CHECK(saw_child_fg);
        CHECK(gb_presentation_set_pointer_state(pstate, 0, 0) == 1);
        struct gb_presentation_snapshot *s7 = run_pres_pass(pstate, vsnap);

        /* 7. Scroll offset delta + -0.0 normalization */
        CHECK(gb_presentation_set_scroll(pstate, v_sc0, 12.5, 48.25) == 0);
        struct gb_presentation_snapshot *s8 = run_pres_pass(pstate, vsnap);
        CHECK(gb_presentation_encode_patch(s7, s8, 11, buf, sizeof(buf), &len) == 0);
        CHECK(gb_render_patch_validate(buf, len, &hdr) == 0 && hdr.op_count == 1);
        CHECK(gb_render_patch_op_read(buf + GB_RENDER_PATCH_BYTES, len - GB_RENDER_PATCH_BYTES, &op,
                                      &cons) == 0 &&
              op.kind == GB_PATCH_SCROLL && op.node == gb_box_tree_owner(btree, v_sc0) &&
              op.scroll.x == 12.5 && op.scroll.y == 48.25);

        CHECK(gb_presentation_set_scroll(pstate, v_sc0, -0.0, 0.0) == 0);
        struct gb_presentation_snapshot *s9 = run_pres_pass(pstate, vsnap);
        CHECK(gb_presentation_encode_patch(s8, s9, 11, buf, sizeof(buf), &len) == 0);
        CHECK(gb_render_patch_validate(buf, len, &hdr) == 0 && hdr.op_count == 1);
        CHECK(gb_render_patch_op_read(buf + GB_RENDER_PATCH_BYTES, len - GB_RENDER_PATCH_BYTES, &op,
                                      &cons) == 0 &&
              op.kind == GB_PATCH_SCROLL && op.scroll.x == 0.0 && !signbit(op.scroll.x) &&
              op.scroll.y == 0.0 && !signbit(op.scroll.y));

        /* 8. Subpixel followers: sibling active -> retarget -> detach -> explicit override */
        CHECK(gb_presentation_set_pointer_state(pstate, 0, vnodes[v_tab1_txt].identity) == 1);
        struct gb_presentation_snapshot *sf1 = run_pres_pass(pstate, vsnap);
        CHECK(gb_presentation_encode_patch(s9, sf1, 11, buf, sizeof(buf), &len) == 0);
        CHECK(gb_render_patch_validate(buf, len, &hdr) == 0 && hdr.op_count == 2);
        uint32_t off = GB_RENDER_PATCH_BYTES;
        CHECK(gb_render_patch_op_read(buf + off, len - off, &op, &cons) == 0 &&
              op.kind == GB_PATCH_FOLLOWER && op.flags == 0 && op.param == 0 &&
              op.node == gb_box_tree_owner(btree, v_f0) &&
              op.follower.target_box == gb_box_tree_owner(btree, v_tab1) &&
              op.follower.tau_usec == 45000u);
        off += cons;
        CHECK(gb_render_patch_op_read(buf + off, len - off, &op, &cons) == 0 &&
              op.kind == GB_PATCH_FOLLOWER && op.flags == 0 && op.param == 0 &&
              op.node == gb_box_tree_owner(btree, v_f1) &&
              op.follower.target_box == gb_box_tree_owner(btree, v_tab1) &&
              op.follower.tau_usec == 30000u);

        CHECK(gb_presentation_set_pointer_state(pstate, 0, vnodes[v_tab2_txt].identity) == 1);
        struct gb_presentation_snapshot *sf2 = run_pres_pass(pstate, vsnap);
        CHECK(gb_presentation_encode_patch(sf1, sf2, 11, buf, sizeof(buf), &len) == 0);
        CHECK(gb_render_patch_validate(buf, len, &hdr) == 0 && hdr.op_count == 2);
        CHECK(gb_render_patch_op_read(buf + GB_RENDER_PATCH_BYTES, len - GB_RENDER_PATCH_BYTES, &op,
                                      &cons) == 0 &&
              op.kind == GB_PATCH_FOLLOWER &&
              op.follower.target_box == gb_box_tree_owner(btree, v_tab2));

        CHECK(gb_presentation_set_pointer_state(pstate, 0, 0) == 1);
        struct gb_presentation_snapshot *sf3 = run_pres_pass(pstate, vsnap);
        CHECK(gb_presentation_encode_patch(sf2, sf3, 11, buf, sizeof(buf), &len) == 0);
        CHECK(gb_render_patch_validate(buf, len, &hdr) == 0 && hdr.op_count == 2);
        CHECK(gb_render_patch_op_read(buf + GB_RENDER_PATCH_BYTES, len - GB_RENDER_PATCH_BYTES, &op,
                                      &cons) == 0 &&
              op.kind == GB_PATCH_FOLLOWER && op.follower.target_box == UINT64_MAX);

        /* Explicit override pins F0 to tab3 even while pointer activates tab1 for F1 */
        CHECK(gb_dashboard_view_follower_target(nullptr, 0, 0) == -EINVAL);
        CHECK(gb_presentation_set_follower_target(pstate, v_f0, v_tab3) == 1);
        CHECK(gb_presentation_set_follower_target(pstate, v_f0, v_tab3) == 0);
        struct gb_presentation_snapshot *sf4 = run_pres_pass(pstate, vsnap);
        uint64_t got_target = 0;
        CHECK(gb_presentation_get_follower_target(sf4, v_f0, &got_target) == 0 &&
              got_target == v_tab3);
        CHECK(gb_presentation_encode_patch(sf3, sf4, 11, buf, sizeof(buf), &len) == 0);
        CHECK(gb_render_patch_validate(buf, len, &hdr) == 0 && hdr.op_count == 1);
        CHECK(gb_render_patch_op_read(buf + GB_RENDER_PATCH_BYTES, len - GB_RENDER_PATCH_BYTES, &op,
                                      &cons) == 0 &&
              op.kind == GB_PATCH_FOLLOWER && op.param == 0 &&
              op.node == gb_box_tree_owner(btree, v_f0) &&
              op.follower.target_box == gb_box_tree_owner(btree, v_tab3));

        CHECK(gb_presentation_set_pointer_state(pstate, 0, vnodes[v_tab1_txt].identity) == 1);
        struct gb_presentation_snapshot *sf5 = run_pres_pass(pstate, vsnap);
        CHECK(gb_presentation_encode_patch(sf4, sf5, 11, buf, sizeof(buf), &len) == 0);
        CHECK(gb_render_patch_validate(buf, len, &hdr) == 0 && hdr.op_count == 1);
        CHECK(gb_render_patch_op_read(buf + GB_RENDER_PATCH_BYTES, len - GB_RENDER_PATCH_BYTES, &op,
                                      &cons) == 0 &&
              op.kind == GB_PATCH_FOLLOWER && op.param == 0 &&
              op.node == gb_box_tree_owner(btree, v_f1) &&
              op.follower.target_box == gb_box_tree_owner(btree, v_tab1));

        CHECK(gb_presentation_set_follower_target(pstate, v_f0, 0) == 1);
        struct gb_presentation_snapshot *root_target = run_pres_pass(pstate, vsnap);
        CHECK(gb_presentation_get_follower_target(root_target, v_f0, &got_target) == 0 &&
              got_target == 0);
        CHECK(gb_presentation_encode_patch(sf5, root_target, 11, buf, sizeof(buf), &len) == 0);
        CHECK(gb_render_patch_op_read(buf + GB_RENDER_PATCH_BYTES, len - GB_RENDER_PATCH_BYTES, &op,
                                      &cons) == 0 &&
              op.kind == GB_PATCH_FOLLOWER &&
              op.follower.target_box == gb_box_tree_owner(btree, 0));
        gb_presentation_snapshot_release(root_target);
        CHECK(gb_presentation_set_follower_target(pstate, v_f0, UINT64_MAX) == 1);
        struct gb_presentation_snapshot *sf6 = run_pres_pass(pstate, vsnap);
        CHECK(gb_presentation_get_follower_target(sf6, v_f0, &got_target) == 0 &&
              got_target == v_tab1);

        /* 9. Pixel asset change -> ineligible (-EXDEV) */
        struct gb_pixel_pool *ppool = nullptr;
        CHECK(gb_pixel_pool_create(&ppool, 1 << 20, 8) == 0);
        struct gb_pixel_asset *img1 = make_1x1_asset(ppool, 255, 0, 0, 255);
        CHECK(gb_presentation_bind_static_image(pstate, v_img, img1) == 0);
        struct gb_presentation_snapshot *s_img = run_pres_pass(pstate, vsnap);
        CHECK(!gb_presentation_patch_eligible(sf6, s_img));
        CHECK(gb_presentation_encode_patch(sf6, s_img, 11, buf, sizeof(buf), &len) == -EXDEV);

        /* 10. GWP1 provider subtree change -> ineligible (-EXDEV) */
        uint8_t gwp_raw[GB_PROVIDER_SUBTREE_HEADER + sizeof(struct gb_provider_node)] = {};
        gb_put_u32(gwp_raw, GB_PROVIDER_SUBTREE_MAGIC);
        gb_put_u32(gwp_raw + 40, 1u);
        struct gb_provider_node pnode = {.parent = UINT32_MAX, .width = 16.0f, .height = 16.0f};
        memcpy(gwp_raw + GB_PROVIDER_SUBTREE_HEADER, &pnode, sizeof(pnode));
        CHECK(gb_presentation_set_provider_subtree(
                  pstate, v_prov, (struct gb_bytes){gwp_raw, sizeof(gwp_raw)}) == 0);
        struct gb_presentation_snapshot *s_prov = run_pres_pass(pstate, vsnap);
        CHECK(!gb_presentation_patch_eligible(s_img, s_prov));
        CHECK(gb_presentation_encode_patch(s_img, s_prov, 11, buf, sizeof(buf), &len) == -EXDEV);

        gb_pixel_asset_release(img1);
        gb_pixel_pool_release(ppool);
        gb_presentation_snapshot_release(s_prov);
        gb_presentation_snapshot_release(s_img);
        gb_presentation_snapshot_release(sf6);
        gb_presentation_snapshot_release(sf5);
        gb_presentation_snapshot_release(sf4);
        gb_presentation_snapshot_release(sf3);
        gb_presentation_snapshot_release(sf2);
        gb_presentation_snapshot_release(sf1);
        gb_presentation_snapshot_release(s9);
        gb_presentation_snapshot_release(s8);
        gb_presentation_snapshot_release(s7);
        gb_presentation_snapshot_release(s6);
        gb_presentation_snapshot_release(s5);
        gb_presentation_snapshot_release(s4);
        gb_presentation_snapshot_release(s3);
        gb_presentation_snapshot_release(s2);
        gb_presentation_snapshot_release(s1);
        gb_presentation_snapshot_release(s0);
        gb_presentation_state_destroy(&pstate);
        gb_text_budget_release(tbud);
        gb_presentation_program_release(pprog);
        gb_box_tree_release(btree);
        gb_style_sheet_release(sheet);
        gb_style_engine_destroy(&seng);
        gb_view_snapshot_release(vsnap);
        gb_view_state_destroy(&vstate);
        gb_view_program_release(vprog);
        gb_declarations_destroy(&decl);
    }

    /* ---- Part C: Zero-Memfd Semantics Parity & Exact Single-Step sp120 Popup Anchors ---- */
    {
        const char *kdl = "schema 1\n"
                          "view pop layout=row {\n"
                          "    style width=120 height=48\n"
                          "    text menu\n"
                          "}\n"
                          "view main layout=row {\n"
                          "    style width=100 height=32 padding_left=10.75 padding_top=1.25 "
                          "role=bar accessibility_id=bar-root label=\"Top Bar\"\n"
                          "    text go {\n"
                          "        style width=18.5 height=16.25 role=button "
                          "accessibility_id=btn-go label=Launch\n"
                          "        actions { primary-press popup=pop }\n"
                          "    }\n"
                          "}\n"
                          "output view=main\n";

        struct gb_declarations *decl = style_compile(kdl);
        struct gb_epoch_allocator epochs;
        gb_epoch_init(&epochs, 1);
        struct gb_view_program *vprog = nullptr;
        CHECK(gb_view_program_create(&vprog, decl, 1 << 24, nullptr) == 0);
        struct gb_view_state *vstate = nullptr;
        CHECK(gb_view_state_create(&vstate, vprog, 0, &epochs, 1 << 24) == 0);
        CHECK(gb_view_state_begin(vstate, nullptr, 0) == 0);
        while (gb_view_state_progress(vstate, 1024) == 0) {
        }
        struct gb_view_snapshot *vsnap = gb_view_state_snapshot(vstate);

        struct gb_style_engine *seng = nullptr;
        struct gb_style_sheet *sheet = nullptr;
        struct gb_box_tree *btree = nullptr;
        struct gb_presentation_program *pprog = nullptr;
        struct gb_text_budget *tbud = nullptr;
        struct gb_presentation_state *pstate = nullptr;
        struct gb_style_error sterr = {};
        CHECK(gb_style_engine_create(&seng, decl, nullptr, 0, 1 << 22) == 0);
        CHECK(gb_style_sheet_prepare(seng, vsnap, &sheet, &sterr) == 0);
        CHECK(gb_box_tree_prepare(sheet, 1 << 20, &btree, &sterr) == 0);
        CHECK(gb_presentation_program_create(&pprog, btree, vsnap, 1 << 22, &sterr) == 0);
        CHECK(gb_text_budget_create(&tbud, 1 << 20) == 0);
        CHECK(gb_presentation_state_create(&pstate, pprog, &epochs, tbud, 4096, 1 << 22) == 0);
        struct gb_presentation_snapshot *psnap = run_pres_pass(pstate, vsnap);

        /* Zero-memfd semantics matches GSI4 memfd semantics byte-for-byte */
        struct gb_scene_image_source isrc = gb_presentation_image_source(psnap);
        int sfd = -1;
        CHECK(gb_scene_image_prepare(&sfd, &isrc, 1, 1, 1 << 20, nullptr) == 0);
        struct gb_scene_image *simg = nullptr;
        CHECK(gb_scene_image_map(&simg, sfd, 1 << 20, nullptr) == 0);
        close(sfd);

        uint64_t scount = gb_presentation_semantic_count(psnap);
        CHECK(scount == 2 && scount == gb_scene_image_semantic_count(simg));
        struct gb_semantic_node direct[2] = {};
        uint64_t actual = 0;
        CHECK(gb_presentation_snapshot_extract_semantics(psnap, direct, 1, &actual) == -ENOSPC &&
              actual == 2);
        CHECK(gb_presentation_snapshot_extract_semantics(psnap, direct, 2, &actual) == 0 &&
              actual == 2);
        for (uint64_t i = 0; i < scount; ++i) {
            struct gb_semantic_node from_img = {};
            CHECK(gb_scene_image_semantic_at(simg, i, &from_img) == 0);
            CHECK(direct[i].node == from_img.node && direct[i].role == from_img.role &&
                  direct[i].accessibility_id.length == from_img.accessibility_id.length &&
                  (!direct[i].accessibility_id.length ||
                   !memcmp(direct[i].accessibility_id.data, from_img.accessibility_id.data,
                           direct[i].accessibility_id.length)) &&
                  direct[i].label.length == from_img.label.length &&
                  (!direct[i].label.length ||
                   !memcmp(direct[i].label.data, from_img.label.data, direct[i].label.length)));
        }

        /* Layout & hit-image for fractional box [10.75, 1.25, 29.25, 17.5] */
        struct gb_geometry_state *gstate = nullptr;
        CHECK(gb_geometry_state_create(&gstate, gb_scene_image_layout(simg), 1 << 22) == 0);
        CHECK(gb_geometry_begin(gstate, nullptr, 100.0, 32.0, GB_LAYOUT_SCALE_1X) == 0);
        for (;;) {
            struct gb_geometry_query q;
            int gr = gb_geometry_progress(gstate, 256, &q);
            CHECK(gr >= 0);
            if (gr == 2)
                break;
            if (gr == 1) {
                struct gb_geometry_measurement m = {
                    .content = {{10.0, 18.5, 18.5}, {10.0, 16.25, 16.25}}, .baseline = {0.0, 12.0}};
                CHECK(gb_geometry_answer(gstate, &q, &m) == 0);
            }
        }
        struct gb_geometry_frame *gf = gb_geometry_snapshot(gstate);
        gb_geometry_state_destroy(&gstate);

        struct gb_paint_source psrc = gb_scene_image_paint(simg);
        psrc.hit_test = true;
        struct gb_paint_frame *pf = nullptr;
        CHECK(gb_paint_prepare(gf, &psrc, 1, 1, 1 << 20, &pf, nullptr) == 0);
        int hfd = -1;
        CHECK(gb_hit_image_prepare(&hfd, pf, 1, GB_HIT_ORDERED, 1 << 22) == 0);
        struct gb_hit_context hctx = {.scene = 1,
                                      .geometry = 1,
                                      .sources = gb_presentation_source_count(psnap),
                                      .boxes = gb_presentation_box_count(psnap),
                                      .width = 100.0,
                                      .height = 32.0};
        struct gb_hit_image *hits = nullptr;
        CHECK(gb_hit_image_map(&hits, hfd, &hctx, 1 << 22) == 0);
        close(hfd);

        struct client_harness h = {};
        harness_start(&h);
        uint64_t end = test_deadline();
        struct gb_output_info oi = {};
        CHECK(gb_shell_output(h.shell, 0, &oi) == 0);
        W.configure_w = 125;
        W.configure_h = 40;
        struct gb_surface_config cfg = {.color_policy = GB_COLOR_COMPOSITOR_DEFAULT,
                                        .ui_scale = 150u, /* 1.25x */
                                        .height = 32,
                                        .preferred_width = 100,
                                        .preferred_height = 32,
                                        .anchors = 13,
                                        .layer = 2,
                                        .accepts_input = true,
                                        .namespace = "gaybar-sp120-pop"};
        struct gb_surface *surf = nullptr;
        CHECK(gb_surface_create(&surf, h.shell, oi.identity, &cfg) == 0);
        struct gb_surface_buffer *buf = commit_solid_frame(&h, surf, 0);

        struct gb_input *inp = nullptr;
        struct gb_dashboard *dummy_dash = (struct gb_dashboard *)&h;
        CHECK(gb_input_create(&inp, h.shell, dummy_dash, 1 << 20, 1 << 22) == 0);
        struct gb_input_snapshot *isnap = nullptr;
        CHECK(gb_input_snapshot_create(inp, psnap, hits, 1, 1, &isnap) == 0);

        uint64_t v_btn = find_view_by_text(decl, vsnap, "go");
        CHECK(v_btn != UINT64_MAX);
        const struct gb_view_node *vnodes =
            gb_view_topology_nodes(gb_view_snapshot_topology(vsnap));
        struct gb_popup_launch launch = {
            .program = vprog, .identity = vnodes[v_btn].identity, .ordinal = v_btn};
        struct gb_sp120_rect sp = {};
        CHECK(gb_input_popup_anchor(nullptr, &launch, &sp) == -ESTALE);
        CHECK(gb_input_popup_anchor(isnap, &launch, &sp) == 0);
        /* Exact single-step sp120: [10.75, 1.25, 29.25, 17.5] * 120 = [1290, 150, 3510, 2100] */
        CHECK(sp.u0 == 1290 && sp.v0 == 150 && sp.u1 == 3510 && sp.v1 == 2100);
        /* Single-step outward projection at ui_scale = 1.25x:
         * [10.75, 29.25] * 1.25 = [13.4375, 36.5625] -> [13, 37] (w=24)
         * [1.25, 17.5]   * 1.25 = [1.5625, 21.875]   -> [1, 22]  (h=21) */
        struct gb_popup_rect proj_sp = {};
        CHECK(gb_surface_popup_anchor(surf, sp, &proj_sp) == 0);
        CHECK(proj_sp.x == 13 && proj_sp.y == 1 && proj_sp.width == 24 && proj_sp.height == 21);

        gb_input_snapshot_release(isnap);
        gb_input_stop(inp);
        while (!gb_input_closed(inp))
            CHECK(gb_input_progress(inp, 64) >= 0);
        CHECK(gb_input_destroy(&inp) == 0);
        CHECK(gb_surface_buffer_destroy(&buf) == 0);
        CHECK(gb_surface_close(surf) == 0);
        while (gb_surface_destroy(&surf) == -EBUSY) {
            CHECK(test_now() < end);
            harness_pump(&h, 1'000'000);
        }
        harness_stop(&h);

        gb_hit_image_release(hits);
        gb_paint_frame_release(pf);
        gb_geometry_frame_release(gf);
        gb_scene_image_release(simg);
        gb_presentation_snapshot_release(psnap);
        gb_presentation_state_destroy(&pstate);
        gb_text_budget_release(tbud);
        gb_presentation_program_release(pprog);
        gb_box_tree_release(btree);
        gb_style_sheet_release(sheet);
        gb_style_engine_destroy(&seng);
        gb_view_snapshot_release(vsnap);
        gb_view_state_destroy(&vstate);
        gb_view_program_release(vprog);
        gb_declarations_destroy(&decl);
    }
}

static bool srv_region_contains(const struct srv_region *reg, int32_t px, int32_t py)
{
    for (uint32_t i = 0; i < reg->count; ++i) {
        const struct srv_rect *r = &reg->rects[i];
        if (px >= r->x && px < r->x + r->width && py >= r->y && py < r->y + r->height)
            return true;
    }
    return false;
}

static void test_glass_backdrop_recovery(void)
{
    struct gb_glass_backdrop_state state = {};
    struct gb_surface_backdrop detached = {.fd = -1};
    struct gb_surface_backdrop wall = {18, 1, 640, 360, 320, 180, 240, 0., 0.};
    CHECK(gb_glass_backdrop_next(&state, &detached, false) == GB_BACKDROP_DRAW);
    CHECK(gb_glass_backdrop_next(&state, &wall, false) == GB_BACKDROP_BIND);

    // An FD number isn't resource identity. An oversized request keeps
    // its failure even when the process reuses or duplicates that FD.
    state.last = wall;
    state.last.fd = -1;
    state.rejected = true;
    wall.fd = 42;
    CHECK(gb_glass_backdrop_next(&state, &wall, false) == GB_BACKDROP_WAIT);
    CHECK(gb_glass_backdrop_next(&state, &detached, true) == GB_BACKDROP_UPDATE);
    wall.bar_wl_y = 1.;
    CHECK(gb_glass_backdrop_next(&state, &wall, false) == GB_BACKDROP_BIND);
    state.rejected = false;
    CHECK(gb_glass_backdrop_next(&state, &wall, false) == GB_BACKDROP_UPDATE);
    wall.bar_wl_y = 0.;
    CHECK(gb_glass_backdrop_next(&state, &wall, false) == GB_BACKDROP_DRAW);
    CHECK(gb_glass_backdrop_next(&state, &wall, true) == GB_BACKDROP_WAIT);

    // A promotion can race a failed frame for the old wallpaper. The
    // same scene revision and geometry must still be able to make progress.
    ++wall.revision;
    CHECK(gb_glass_backdrop_next(&state, &wall, true) == GB_BACKDROP_BIND);
    state.last = wall;
    CHECK(gb_glass_backdrop_next(&state, &wall, false) == GB_BACKDROP_DRAW);
    wall.wall_scale = 180;
    CHECK(gb_glass_backdrop_next(&state, &wall, true) == GB_BACKDROP_UPDATE);
    wall.wall_px_w = 480;
    CHECK(gb_glass_backdrop_next(&state, &wall, true) == GB_BACKDROP_BIND);
    state.last = detached;
    state.rejected = true;
    CHECK(gb_glass_backdrop_next(&state, &detached, false) == GB_BACKDROP_WAIT);
    CHECK(gb_glass_backdrop_next(&state, &wall, false) == GB_BACKDROP_BIND);
}

static void test_glass_feedback(void)
{
    struct gb_output_effective e = {.glass = {GB_MATERIAL_REGULAR_LIGHT, -1.f, 0.5f},
                                    .glass_interactive = true};
    struct gb_surface_config config;
    CHECK(!gb_output_surface_config(&e, &config) && config.accepts_input && config.native_face &&
          config.interactive_face);
    e.input_region = GB_INPUT_REGION_NONE;
    CHECK(!gb_output_surface_config(&e, &config) && !config.accepts_input &&
          !config.requires_cursor);
    e.input_region = GB_INPUT_REGION_AUTO;
    struct gb_output_effective other = e;
    other.glass_interactive = false;
    CHECK(!gb_output_surface_config(&other, &config) && !config.accepts_input);
    CHECK(gb_output_compare(&e, &other) == GB_OUTPUT_RECREATE);
    other = e;
    other.glass.tint_amount = 1.f;
    CHECK(gb_output_compare(&e, &other) == GB_OUTPUT_RECREATE);

    uint8_t marker[16] = "GGH1";
    other = e;
    other.glass_elements = (struct gb_bytes){marker, sizeof(marker)};
    CHECK(gb_material_group_valid(other.glass_elements));
    CHECK(gb_output_compare(&e, &other) == GB_OUTPUT_RECREATE);
    CHECK(!gb_output_surface_config(&other, &config) && config.accepts_input &&
          config.requires_cursor && config.native_face && !config.interactive_face);
    other.input_region = GB_INPUT_REGION_NONE;
    CHECK(!gb_output_surface_config(&other, &config) && !config.accepts_input);
    gb_put_u32(marker + 4, 1);
    CHECK(!gb_material_group_valid(other.glass_elements));
    gb_put_u32(marker + 4, 0);
    double invalid_spacing = 1.;
    memcpy(marker + 8, &invalid_spacing, 8);
    CHECK(!gb_material_group_valid(other.glass_elements));
    CHECK(!gb_material_group_valid((struct gb_bytes){marker, 15}));

    uint8_t group[16 + 2 * 40] = "GGE2";
    gb_put_u32(group + 4, 2);
    double data[] = {30, 4, 4, 80, 32, -1, 90, 4, 60, 32, 0};
    memcpy(group + 8, data, sizeof(data));
    struct gb_bytes boxes = {group, sizeof(group)};
    double side = 0;
    CHECK(gb_material_group_valid(boxes));
    CHECK(!gb_glass_hit(boxes, 160, 40, -1, 0., 4, 4, &side));
    CHECK(gb_glass_hit(boxes, 160, 40, -1, 0., 24.25, 25, &side) == 1 && side == 80);
    CHECK(!gb_glass_hit(boxes, 160, 40, -1, 0., 87, 20, &side));
    CHECK(gb_glass_hit(boxes, 160, 40, -1, 0., 90.25, 4.25, &side) == 2 && side == 60);
    CHECK(!gb_glass_hit(boxes, 160, 40, -1, 0., 150, 20, &side));
    CHECK(gb_glass_hit((struct gb_bytes){}, 160, 40, -1, 0., 100, 20, &side) == 1 && side == 160);
    CHECK(!gb_glass_hit((struct gb_bytes){}, 100, 40, -1, 0., 96, 4, &side));
    CHECK(gb_glass_hit((struct gb_bytes){}, 200, 40, -1, 0., 96, 4, &side) == 1);
    /* At 1.2x the 144 pt layer ends at pixel 173. The hit test shares
     * the size rounding used by the blur region and the rendered mask. */
    CHECK(gb_glass_hit((struct gb_bytes){}, 144, 40, -1, 1. / 1.2, 144.1, 20., &side) == 1);
    CHECK(fabs(side * 1.2 - 173.) < 1.e-10);
    CHECK(!gb_glass_hit((struct gb_bytes){}, 144, 40, -1, 0., 144.1, 20., &side));
    CHECK(gb_glass_hit((struct gb_bytes){}, 120, 40, -1, 1. / 1.2, 100., 20., &side) == 1);
    CHECK(side == 120. && gb_glass_zoom((float)side, 1.f) == 1.f + 2.25f / 120.f);
    struct gb_glass_motion boundary = {};
    CHECK(gb_glass_point(&boundary, 1, 1, 1, gb_glass_extent(120., 1. / 1.3), 45, 15, true));
    CHECK(boundary.damping == 8.75f);
    /* At 1.25x both dimensions are ties. Keep the observed distinction. */
    struct gb_material_rect rect =
        gb_glass_control_rect((struct gb_material_rect){1.3, 4.5, 82, 26, -1}, 0.8);
    CHECK(rect.x == 1.3 && rect.y == 4.5 && rect.width == 103. * 0.8 && rect.height == 32. * 0.8);

    struct gb_glass_motion m = {};
    struct gb_glass_feedback f;
    constexpr uint64_t begin = 1'000'000'000;
    CHECK(gb_glass_point(&m, begin, 1, 1, 144, 24.f, 14.f, false));
    CHECK(!gb_glass_point(&m, begin, 1, 1, 144, 31.f, 15.f, false));
    CHECK(!gb_glass_sample(&m, begin, &f, nullptr) && f.contact == GB_GLASS_HOVER && f.x == 31.f);
    CHECK(gb_glass_point(&m, begin, 1, 1, 144, 31.f, 15.f, true));
    CHECK(gb_glass_sample(&m, begin + 220'000'000, &f, nullptr));
    CHECK(f.lift > 1.f && f.lift < 1.2f && f.glow > 0.95f && f.contact == GB_GLASS_DOWN);
    CHECK(!gb_glass_sample(&m, begin + 900'000'000, &f, nullptr) && f.lift == 1.f);
    CHECK(gb_glass_point(&m, begin + 900'000'000, 1, 2, 60, 110.f, 15.f, false));
    CHECK(gb_glass_sample(&m, begin + 990'000'000, &f, nullptr) && f.contact == GB_GLASS_HOVER &&
          f.press_x == 31.f && f.x == 110.f && f.lift < 1.f && f.spread > 1.f);

    uint8_t frame[GB_RENDER_FRAME_BYTES];
    struct gb_text_geometry written = {.identity = 7,
                                       .width = 160,
                                       .height = 40,
                                       .pixel_width = 240,
                                       .pixel_height = 60,
                                       .scale = 180,
                                       .face = {.material = e.glass,
                                                .width = 160,
                                                .height = 40,
                                                .backing = 180,
                                                .feedback = f,
                                                .interactive = true}};
    struct gb_text_geometry readback = {};
    CHECK(!gb_render_gpu_frame(frame, &written, 1, 10));
    CHECK(!gb_render_frame_target(frame, &readback));
    CHECK(!memcmp(&readback.face.feedback, &f, sizeof(f)) &&
          readback.face.material.tint_amount == 0.5f && readback.face.interactive);
    gb_put_u32(frame + 96, 1u | 3u << 9);
    CHECK(gb_render_frame_target(frame, &readback) == -EINVAL);
    gb_put_u32(frame + 96, 1u | 1u << 12);
    CHECK(gb_render_frame_target(frame, &readback) == -EINVAL);
    struct gb_text_geometry mixed = written;
    mixed.face.delegated = true;
    CHECK(gb_render_gpu_frame(frame, &mixed, 1, 10) == -EINVAL);
    mixed.face.layout = true;
    mixed.face.ui_scale = 132;
    mixed.face.width = 176;
    mixed.face.height = 44;
    mixed.pixel_width = 264;
    mixed.pixel_height = 66;
    mixed.scale = 198;
    CHECK(!gb_render_gpu_frame(frame, &mixed, 1, 10));
    CHECK(!gb_render_frame_target(frame, &readback) && readback.scale == 198 &&
          readback.face.ui_scale == 132 && readback.face.backing == 180 && readback.face.delegated);
    struct gb_material_box control = {.radius = -1, .rect = {0, 0, 3600, 2400}};
    rect = gb_material_source_rect(&readback.face, &control, 0,
                                   gb_scale_factor(readback.face.ui_scale));
    CHECK(fabs(rect.width * 1.5 - 50.) < 1.e-10);
    /* A foreground-only frame must never also request wallpaper pixels. */
    gb_put_u32(frame + 92, GB_RENDER_FRAME_CROP);
    CHECK(gb_render_frame_target(frame, &readback) == -EINVAL);
    mixed.face.backdrop.revision = 1;
    CHECK(gb_render_gpu_frame(frame, &mixed, 1, 10) == -EINVAL);
    mixed.face.backdrop.revision = 0;
    mixed.stride = mixed.pixel_width * 4;
    CHECK(!gb_render_scene_frame(frame, &mixed, 1));
    CHECK(!gb_render_frame_target(frame, &readback) && readback.face.delegated);
    gb_put_u32(frame + 92, GB_RENDER_FRAME_CROP | GB_RENDER_FRAME_CROP_DMA);
    CHECK(gb_render_frame_target(frame, &readback) == -EINVAL);
    mixed.stride = 0;
    mixed.face.ui_scale = 133;
    CHECK(gb_render_gpu_frame(frame, &mixed, 1, 10) == -EINVAL);
    gb_put_u64(frame + 40, 0);
    CHECK(gb_render_frame_target(frame, &readback) == -EINVAL);
    for (unsigned i = 120; i < 152; i += 4) {
        CHECK(!gb_render_gpu_frame(frame, &written, 1, 10));
        gb_put_u32(frame + i, 0x7fc00000u);
        CHECK(gb_render_frame_target(frame, &readback) == -EINVAL);
    }
    written.face.material.tint_amount = 1.01f;
    CHECK(gb_render_gpu_frame(frame, &written, 1, 10) == -EINVAL);
    CHECK(!gb_glass_sample(&m, begin + 2'000'000'000, &f, nullptr) && f.glow == 0.f &&
          f.lift == 0.f && f.contact == GB_GLASS_HOVER);
    CHECK(gb_glass_point(&m, begin + 2'100'000'000, 2, 1, 80, 50.f, 14.f, false));
    CHECK(!m.pressed && !m.primary);
    CHECK(!gb_glass_sample(&m, begin + 2'200'000'000, &f, nullptr) && f.x == 50.f);

    // A quick release followed by a new press keeps spring momentum on
    // the same element. Switching to another element starts it from rest.
    uint64_t t = begin + 3'000'000'000;
    CHECK(gb_glass_point(&m, t, 2, 1, 80, 50.f, 14.f, true));
    t += 22'000'000;
    float v1, v2;
    CHECK(gb_glass_sample(&m, t, &f, &v1) && v1 > 0 && f.glow > 0);
    struct gb_glass_feedback before = f;
    CHECK(gb_glass_point(&m, t, 2, 1, 80, 50.f, 14.f, false));
    CHECK(gb_glass_sample(&m, t, &f, &v2) && fabsf(v1 - v2) < 1e-5f &&
          fabsf(f.lift - before.lift) < 1e-6f && fabsf(f.glow - before.glow) < 1e-6f);
    t += 10'000'000;
    CHECK(gb_glass_sample(&m, t, &before, &v1));
    CHECK(gb_glass_point(&m, t, 2, 1, 80, 45.f, 14.f, true));
    CHECK(gb_glass_sample(&m, t, &f, &v2) && fabsf(v1 - v2) < 1e-5f &&
          fabsf(f.lift - before.lift) < 1e-6f && f.press_x == 45.f);
    CHECK(gb_glass_point(&m, t, 2, 2, 60, 100.f, 14.f, false));
    CHECK(gb_glass_point(&m, t, 2, 2, 60, 100.f, 14.f, true));
    CHECK(gb_glass_sample(&m, t, &f, &v1) && f.lift == 0.f && f.glow == 0.f && v1 == 0.f);
    CHECK(gb_glass_point(&m, t, 3, 0, 0, 87.f, 14.f, true));
    CHECK(!m.pressed && m.primary);
    CHECK(gb_glass_point(&m, t, 4, 1, 80, 32.f, 14.f, true) && m.pressed == 1);
}

static void test_glass_cluster_identity(void)
{
    // Deliberately interleave spatially disjoint clusters. The shadow,
    // bridge, control masks and picking must agree on declaration order
    // even after clipping out an entire component and an off-target box.
    struct wm_panel_elem boxes[23] = {
        {-20000, 4, 10, 20, -1}, {1200, 4, 14, 36, -1}, {13, 4, 12, 36, -1}};
    for (unsigned i = 0; i < 10; ++i) {
        boxes[3 + 2 * i] = (struct wm_panel_elem){500. + 9. * i, 10, 32, 30, 8};
        boxes[4 + 2 * i] = (struct wm_panel_elem){23. + 9. * i, 10, 32, 30, 8};
    }
    struct wm_panel_plan plan = {};
    CHECK(wm_panel_field_bytes(&plan, 0) == SIZE_MAX);
    CHECK(wm_panel_plan_build(&plan, 800, 64, 3, 1.e250, 0.5f, boxes, 23, -1, 15, 1 << 20) ==
          -ERANGE);
    CHECK(wm_panel_plan_build(&plan, 800, 64, 3, 2, 0.5f, boxes, 23, -1, 1.e250, 1 << 20) ==
          -ERANGE);
    struct wm_panel_elem huge = {0, 0, 1.e250, 1.e250, -1};
    CHECK(wm_panel_plan_build(&plan, 800, 64, 3, 2, .5f, &huge, 1, -1, 0, 1 << 20) == -ERANGE);
    huge.h = 40;
    CHECK(!wm_panel_plan_build(&plan, 800, 64, 3, 2, .5f, &huge, 1, -1, 1.e250, 1 << 20));
    CHECK(plan.elem_count == 1 && isfinite(plan.elems[0].hw) && plan.u.smoothness == 0.f);
    wm_panel_plan_free(&plan);
    CHECK(wm_panel_plan_build(&plan, 800, 64, 3, 2, 0.5f, boxes, 23, -1, 15, 128) == -ENOSPC);
    CHECK(!plan.elems && !plan.clusters && !plan.elem_count);
    CHECK(!wm_panel_plan_build(&plan, 800, 64, 3, 2, 0.5f, boxes, 23, -1, 15, 1 << 20));
    CHECK(plan.cluster_count == 2 && plan.elem_count == 21 && plan.clusters[0].count == 11 &&
          plan.clusters[1].first == 11 && plan.clusters[1].count == 10);
    for (unsigned i = 0; i < 21; ++i) {
        unsigned original = i < 11 ? 2 + 2 * i : 3 + 2 * (i - 11);
        CHECK(plan.elems[i].ordinal == original &&
              (double)plan.elems[i].cx == boxes[original].x + 0.5 * boxes[original].w);
    }
    for (unsigned i = 0; i < 2; ++i) {
        size_t need = wm_panel_field_bytes(&plan, i), used = 0;
        int32_t origin[2];
        uint32_t size[2];
        uint16_t *field = nullptr;
        CHECK(need && need < 1 << 20);
        CHECK(wm_panel_cluster_raster_sdf(&plan, i, need - 1, nullptr, origin, size, &field,
                                          &used) == -ENOSPC);
        CHECK(!field && !used);
        CHECK(!wm_panel_cluster_raster_sdf(&plan, i, need, nullptr, origin, size, &field, &used));
        CHECK(used == need && used == (size_t)size[0] * size[1] * 8);
        // Compare the tiled producer with the ordered full union at every
        // pixel, including the guard pixels used by shadow and derivatives.
        const struct wm_panel_cluster *c = &plan.clusters[i];
        for (uint32_t y = 0; y < size[1]; ++y) {
            for (uint32_t x = 0; x < size[0]; ++x) {
                float result[3];
                wm_panel_sdf_eval(plan.elems + c->first, c->count, plan.u.smoothness,
                                  plan.u.ovalization, (float)plan.backing_scale,
                                  (float)(origin[0] + (int32_t)x) + 0.5f,
                                  (float)(origin[1] + (int32_t)y) + 0.5f, result);
                result[0] /= (float)plan.backing_scale;
                size_t idx = ((size_t)y * size[0] + x) * 4u;
                for (unsigned k = 0; k < 3; ++k)
                    CHECK(field[idx + k] == wm_half(result[k]));
                CHECK(field[idx + 3] == 0x3c00u);
            }
        }
        free_sized(field, used);
    }
    wm_panel_plan_free(&plan);
}

static void test_wave11_liquid_glass_merged_blur_region_and_placement(void)
{
    struct client_harness h = {};
    harness_start(&h);
    uint64_t end = test_deadline();
    while (gb_shell_require(h.shell, GB_SHELL_SOFTWARE | GB_SHELL_BACKGROUND_EFFECT) == -EAGAIN) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }
    uint32_t caps = 0;
    bool enumerated = false;
    CHECK(gb_shell_capabilities(h.shell, &caps, &enumerated) == 0 &&
          (caps & GB_SHELL_BACKGROUND_EFFECT) != 0);

    struct gb_output_info oi = {};
    CHECK(gb_shell_output(h.shell, 0, &oi) == 0);

    /* 1. Docked top bar with margins + exclusive_zone > 0: verify gb_surface_output_placement and
     * merged sdfUnion ext-background-effect-v1 blur region! */
    W.configure_w = 320;
    W.configure_h = 48;
    struct gb_surface_config cfg = {.color_policy = GB_COLOR_COMPOSITOR_DEFAULT,
                                    .ui_scale = 120u,
                                    .height = 48,
                                    .preferred_width = 320,
                                    .preferred_height = 48,
                                    .exclusive_zone = 48,
                                    .margin_top = 6,
                                    .margin_left = 10,
                                    .margin_right = 14,
                                    .anchors = 13u, /* TOP(1) | LEFT(4) | RIGHT(8) */
                                    .layer = 2,
                                    .native_face = true,
                                    .input_region_mode = GB_INPUT_REGION_FULL,
                                    .accepts_input = true,
                                    .namespace = "gaybar-glass-test"};
    struct gb_surface *surf = nullptr;
    unsigned sidx = W.surface_count;
    CHECK(gb_surface_create(&surf, h.shell, oi.identity, &cfg) == 0);
    struct gb_surface_status st = {};
    while (!gb_surface_get_status(surf, &st) && !st.configured) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }

    double wl_x = -1.0, wl_y = -1.0;
    bool docked = false;
    gb_surface_output_placement(surf, 1920, 1080, &wl_x, &wl_y, &docked);
    /* Anchored TOP|LEFT|RIGHT with width=320 on 1920px output, margin_left=10, margin_right=14:
     * avail_w = 1920 - 24 = 1896 -> centered x = 10 + (1896 - 320)*0.5 = 798.0, y = 6.0, docked! */
    CHECK(docked && wl_x == 798.0 && wl_y == 6.0);

    /* Build GGE1 group: spacing=40, Capsule 1=[16,8,48,32], Capsule 2=[82,8,48,32] (18px gap <
     * spacing=40 -> sdfUnion bridge at x=73, y=24!), Capsule 3=[260,8,40,32] (130px gap >
     * spacing=40 -> unmerged gap at x=195, y=24!). */
    uint8_t gge1[8 + 13 * 8];
    memcpy(gge1, "GGE1", 4);
    gb_put_u32(gge1 + 4, 3u);
    const double coords[13] = {
        40.0, 16.0, 8.0, 48.0, 32.0, 82.0, 8.0, 48.0, 32.0, 260.0, 8.0, 40.0, 32.0,
    };
    memcpy(gge1 + 8, coords, sizeof(coords));
    struct gb_bytes elems = {gge1, sizeof(gge1)};

    struct gb_surface_buffer *buf = nullptr;
    CHECK(gb_surface_buffer_create(&buf, surf, h.pool, 0, st.geometry.pixel_width,
                                   st.geometry.pixel_height, st.geometry.pixel_width * 4u) == 0);
    struct gb_frame frame = {};
    CHECK(gb_surface_begin_frame(surf, buf, &frame) == 0);
    uint32_t commits_before = W.surfaces[sidx].commits;
    CHECK(gb_surface_stage_blur(surf, &frame, 1, GB_MATERIAL_REGULAR_LIGHT, -1.0, elems,
                                (struct gb_glass_lift){}) == 0);
    /* Staging blur is double-buffered and MUST NOT emit a standalone wl_surface.commit! */
    for (unsigned k = 0; k < 3; ++k)
        harness_pump(&h, 1'000'000);
    CHECK(W.surfaces[sidx].commits == commits_before && !W.surfaces[sidx].has_committed_blur);

    CHECK(gb_surface_finish_frame(surf, &frame, buf, 0) == 0);
    while (!gb_surface_get_status(surf, &st) && (st.frame_pending || !st.releases)) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }
    CHECK(W.surfaces[sidx].commits == commits_before + 1 && W.surfaces[sidx].has_committed_blur &&
          W.surfaces[sidx].blur_region_requests == 1);
    const struct srv_region *blur = &W.surfaces[sidx].committed_blur;
    /* Interior of all 3 capsules AND the sdfUnion liquid bridge midpoint (73, 24) are blurred: */
    CHECK(srv_region_contains(blur, 40, 24) && srv_region_contains(blur, 106, 24) &&
          srv_region_contains(blur, 280, 24) && srv_region_contains(blur, 73, 24));
    /* Wide inter-capsule gap (195, 24) and rounded exterior corner (16, 8) are NOT blurred: */
    CHECK(!srv_region_contains(blur, 195, 24) && !srv_region_contains(blur, 16, 8) &&
          !srv_region_contains(blur, 4, 24));

    /* 2. Same revision & geometry reuses committed blur region with zero protocol traffic: */
    CHECK(gb_surface_invalidate(surf, 2) == 0);
    CHECK(gb_surface_begin_frame(surf, buf, &frame) == 0);
    CHECK(gb_surface_stage_blur(surf, &frame, 1, GB_MATERIAL_REGULAR_LIGHT, -1.0, elems,
                                (struct gb_glass_lift){}) == 0);
    CHECK(gb_surface_finish_frame(surf, &frame, buf, 0) == 0);
    while (!gb_surface_get_status(surf, &st) && (st.frame_pending || st.releases < 2)) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }
    CHECK(W.surfaces[sidx].blur_region_requests == 1 && W.surfaces[sidx].has_committed_blur);

    /* 3. Switching to wallpaper refraction calls gb_surface_stage_clear_blur, atomically destroying
     * ext_background_effect_surface_v1 on commit: */
    CHECK(gb_surface_invalidate(surf, 3) == 0);
    CHECK(gb_surface_begin_frame(surf, buf, &frame) == 0);
    CHECK(gb_surface_stage_clear_blur(surf, &frame) == 0);
    CHECK(gb_surface_finish_frame(surf, &frame, buf, 0) == 0);
    while (!gb_surface_get_status(surf, &st) && (st.frame_pending || st.releases < 3)) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }
    CHECK(!W.surfaces[sidx].bg_effect && !W.surfaces[sidx].has_committed_blur);

    /* 4. Switching back to compositor blur cleanly re-creates ext_background_effect_surface_v1: */
    CHECK(gb_surface_invalidate(surf, 4) == 0);
    CHECK(gb_surface_begin_frame(surf, buf, &frame) == 0);
    CHECK(gb_surface_stage_blur(surf, &frame, 2, GB_MATERIAL_REGULAR_LIGHT, -1.0, elems,
                                (struct gb_glass_lift){}) == 0);
    CHECK(gb_surface_finish_frame(surf, &frame, buf, 0) == 0);
    while (!gb_surface_get_status(surf, &st) && (st.frame_pending || st.releases < 4)) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }
    CHECK(W.surfaces[sidx].bg_effect && W.surfaces[sidx].has_committed_blur &&
          srv_region_contains(&W.surfaces[sidx].committed_blur, 73, 24));

    /* A press updates the blur shape even with unchanged layout.
     * Static hover keeps the region, release restores the resting width. */
    for (unsigned step = 0; step < 2; ++step) {
        CHECK(gb_surface_invalidate(surf, 5 + step) == 0);
        CHECK(gb_surface_begin_frame(surf, buf, &frame) == 0);
        struct gb_glass_lift lift =
            step ? (struct gb_glass_lift){} : (struct gb_glass_lift){1, gb_glass_zoom(48.f, 1.f)};
        CHECK(!gb_surface_stage_blur(surf, &frame, 2, GB_MATERIAL_REGULAR_LIGHT, -1., elems, lift));
        CHECK(!gb_surface_finish_frame(surf, &frame, buf, 0));
        while (!gb_surface_get_status(surf, &st) && (st.frame_pending || st.releases < 5 + step)) {
            CHECK(test_now() < end);
            harness_pump(&h, 1'000'000);
        }
        CHECK(srv_region_contains(&W.surfaces[sidx].committed_blur, 15, 24) == (step == 0));
        CHECK(!srv_region_contains(&W.surfaces[sidx].committed_blur, 305, 24));
    }

    // Check actual integer region membership for continuous corners.
    // There is no liquid bridge when spacing is zero.
    double zero = 0;
    memcpy(gge1 + 8, &zero, 8);
    CHECK(!gb_surface_invalidate(surf, 7));
    CHECK(!gb_surface_begin_frame(surf, buf, &frame));
    CHECK(!gb_surface_stage_blur(surf, &frame, 3, GB_MATERIAL_REGULAR_LIGHT, 9., elems,
                                 (struct gb_glass_lift){}));
    CHECK(!gb_surface_finish_frame(surf, &frame, buf, 0));
    while (!gb_surface_get_status(surf, &st) && (st.frame_pending || st.releases < 7)) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }
    for (int y = 0; y < 48; ++y) {
        for (int x = 0; x < 320; ++x) {
            double side;
            bool covered = gb_glass_hit(elems, 320, 48, 9., 0., x + .5, y + .5, &side) != 0;
            CHECK(srv_region_contains(&W.surfaces[sidx].committed_blur, x, y) == covered);
        }
    }

    // The same group can select a different distance field at rest.
    // Only active regular glass ovalizes these large elements. At the
    // top of this 18-point gap that changes coverage across zero.
    uint8_t large[16 + 2 * 32] = "GGE1";
    gb_put_u32(large + 4, 2);
    double rects[] = {40., 0., 0., 144., 96., 162., 0., 144., 96.};
    memcpy(large + 8, rects, sizeof(rects));
    struct gb_bytes group = {large, sizeof(large)};
    const enum gb_material_kind styles[] = {GB_MATERIAL_REGULAR_LIGHT, GB_MATERIAL_CLEAR_LIGHT,
                                            GB_MATERIAL_REGULAR_DARK_INACTIVE,
                                            GB_MATERIAL_REGULAR_LIGHT};
    for (unsigned i = 0; i < 4; ++i) {
        struct gb_glass_lift lift = {};
        if (i == 3) {
            rects[4] = rects[8] = 64.;
            memcpy(large + 8, rects, sizeof(rects));
            lift = (struct gb_glass_lift){1, gb_glass_zoom(144.f, 1.f)};
        }
        CHECK(!gb_surface_invalidate(surf, 8 + i));
        CHECK(!gb_surface_begin_frame(surf, buf, &frame));
        CHECK(!gb_surface_stage_blur(surf, &frame, i == 3 ? 5 : 4, styles[i], 0., group, lift));
        CHECK(!gb_surface_finish_frame(surf, &frame, buf, 0));
        while (!gb_surface_get_status(surf, &st) && (st.frame_pending || st.releases < 8 + i)) {
            CHECK(test_now() < end);
            harness_pump(&h, 1'000'000);
        }
        CHECK(srv_region_contains(&W.surfaces[sidx].committed_blur, 152, 3) == (i != 0));
    }

    CHECK(gb_surface_buffer_destroy(&buf) == 0);
    CHECK(gb_surface_close(surf) == 0);
    while (gb_surface_destroy(&surf) == -EBUSY) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }

    /* 5. Bottom-right anchored floating/autohide bar placement check: */
    struct gb_surface_config float_cfg = cfg;
    float_cfg.width = 320;
    float_cfg.exclusive_zone = 0;
    float_cfg.anchors = 10u; /* BOTTOM(2) | RIGHT(8) */
    float_cfg.margin_bottom = 12;
    float_cfg.margin_right = 20;
    CHECK(gb_surface_create(&surf, h.shell, oi.identity, &float_cfg) == 0);
    while (!gb_surface_get_status(surf, &st) && !st.configured) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }
    gb_surface_output_placement(surf, 1920, 1080, &wl_x, &wl_y, &docked);
    CHECK(!docked && wl_x == 1920.0 - 320.0 - 20.0 && wl_y == 1080.0 - 48.0 - 12.0);
    CHECK(gb_surface_close(surf) == 0);
    while (gb_surface_destroy(&surf) == -EBUSY) {
        CHECK(test_now() < end);
        harness_pump(&h, 1'000'000);
    }

    harness_stop(&h);
}

#include "helpers/surface_server.h"

static struct gb_reactor *reactor;
static struct gb_wayland *connection;
static struct gb_shell *shell;
static struct gb_shm_pool *pool;
static int pixel_fd;
static size_t pixel_offset;
static void turn(void)
{
    CHECK(gb_shell_progress(shell, 32) >= 0);
    int begun = gb_wayland_begin(connection, 32);
    CHECK(begun >= 0);
    CHECK(wl_event_loop_dispatch(wl_display_get_event_loop(server), 0) == 0);
    wl_display_flush_clients(server);
    struct gb_io_event events[32];
    size_t count;
    CHECK(gb_reactor_poll(reactor, events, 32, begun ? 0 : test_now() + 1'000'000, &count) == 0);
    for (size_t i = 0; i < count; ++i)
        CHECK(gb_event_dispatch(&events[i]) == 0);
    CHECK(gb_wayland_finish(connection) == 0);
}
static struct gb_surface_status status(struct gb_surface *surface)
{
    struct gb_surface_status result;
    CHECK(gb_surface_get_status(surface, &result) == 0);
    return result;
}
static void observe_pacing(void *surface, unsigned changes)
{
    (void)changes;
    struct gb_surface_status current = status(surface);
    CHECK(gb_surface_pace(surface, current.frames) == -EBUSY);
}
static void *foreign_pacing(void *surface)
{
    CHECK(gb_surface_pace(surface, 0) == -EXDEV);
    CHECK(gb_surface_set_raster_scale(surface, 150) == -EXDEV);
    struct gb_sp120_rect sr = {0, 0, 1200, 1200};
    CHECK(gb_surface_set_input_rects(surface, &sr, 1) == -EXDEV);
    CHECK(gb_surface_set_opaque_rects(surface, &sr, 1) == -EXDEV);
    CHECK(gb_surface_stage_frame_regions(surface, &sr, 1, &sr, 1) == -EXDEV);
    return nullptr;
}
static void configured_notice(void *data, unsigned changes)
{
    if (changes & GB_SURFACE_MAINTENANCE)
        ++*(unsigned *)data;
}
static void sync_done(void *owner, struct wl_callback *callback, uint32_t serial)
{
    (void)serial;
    *(bool *)owner = true;
    wl_callback_destroy(callback);
}
static void barrier(void)
{
    static const struct wl_callback_listener listener = {sync_done};
    bool done = false;
    struct wl_callback *sync = wl_display_sync(gb_wayland_display(connection));
    CHECK(sync && !wl_callback_add_listener(sync, &listener, &done));
    uint64_t until = test_deadline();
    while (!done) {
        CHECK(test_now() < until);
        turn();
    }
}
static void scale_policy(struct gb_surface *surface)
{
    unsigned notices = 0;
    CHECK(!gb_surface_observe(surface, configured_notice, &notices));
    uint64_t generation = status(surface).geometry.geometry;
    CHECK(!gb_surface_set_raster_scale(surface, 150) && notices == 1);
    for (uint32_t i = 151; i <= 175; ++i)
        wp_fractional_scale_v1_send_preferred_scale(views[0].fractional, i);
    barrier();
    CHECK(notices == 1 && status(surface).geometry.geometry == generation);
    CHECK(!gb_surface_set_raster_scale(surface, 0) && notices == 2 &&
          status(surface).geometry.scale == 175 &&
          status(surface).geometry.geometry == generation + 1);
    CHECK(gb_surface_set_raster_scale(surface, UINT64_MAX) == -EINVAL && notices == 2);
    CHECK(!gb_surface_set_raster_scale(surface, gb_scale_from_factor(1e300)) &&
          status(surface).error == -ERANGE && !status(surface).geometry.pixel_width &&
          !status(surface).geometry.pixel_height);
    uint64_t end = test_deadline();
    while (views[0].ack != views[0].serial) {
        CHECK(test_now() < end);
        turn();
    }
    zwlr_layer_surface_v1_send_configure(views[0].layer, ++views[0].serial, 5, 3);
    barrier();
    CHECK(status(surface).error == -ERANGE && status(surface).geometry.width == 5);
    while (views[0].ack != views[0].serial) {
        CHECK(test_now() < end);
        turn();
    }
    CHECK(!gb_surface_set_raster_scale(surface, 150) && !status(surface).error &&
          status(surface).geometry.pixel_width == 7 && status(surface).geometry.pixel_height == 4);
    wp_fractional_scale_v1_send_preferred_scale(views[0].fractional, 150);
    zwlr_layer_surface_v1_send_configure(views[0].layer, ++views[0].serial, 641, 31);
    barrier();
    CHECK(!gb_surface_set_raster_scale(surface, 0) &&
          !gb_surface_observe(surface, nullptr, nullptr));
}
static void await_configure(struct gb_surface *surface)
{
    uint64_t end = test_deadline();
    while (!status(surface).configured) {
        CHECK(test_now() < end);
        turn();
    }
}
static struct gb_surface_buffer *buffer(struct gb_surface *surface)
{
    struct gb_frame g = status(surface).geometry;
    size_t size = (size_t)g.pixel_width * 4 * g.pixel_height;
    void *pixels =
        mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, pixel_fd, (off_t)pixel_offset);
    CHECK(pixels != MAP_FAILED);
    for (size_t i = 0; i < size / 4; ++i)
        ((uint32_t *)pixels)[i] = 0xff203040;
    CHECK(munmap(pixels, size) == 0);
    struct gb_surface_buffer *b;
    CHECK(gb_surface_buffer_create(&b, surface, pool, pixel_offset, g.pixel_width, g.pixel_height,
                                   g.pixel_width * 4) == 0);
    long page = sysconf(_SC_PAGESIZE);
    CHECK(page > 0);
    pixel_offset += (size + (size_t)page - 1) / (size_t)page * (size_t)page;
    return b;
}
static unsigned pixel_mappings(void)
{
    FILE *maps = fopen("/proc/self/maps", "re");
    CHECK(maps);
    char *line = nullptr;
    size_t capacity = 0;
    unsigned count = 0;
    while (getline(&line, &capacity, maps) >= 0)
        if (strstr(line, "/memfd:surface-test"))
            ++count;
    CHECK(!ferror(maps) && !fclose(maps));
    free(line);
    return count;
}
static void await_commit(struct server_surface *view, uint32_t count)
{
    uint64_t end = test_deadline();
    while (view->commits < count) {
        CHECK(test_now() < end);
        turn();
    }
}
static void release_buffer(struct server_surface *v)
{
    release_oldest(v);
}
static void release_frame(struct server_surface *v)
{
    CHECK(v->frame);
    wl_callback_send_done(v->frame, 7);
    wl_resource_destroy(v->frame);
    v->frame = nullptr;
}
static void pace_progress(struct gb_pacing *r)
{
    for (unsigned i = 0;; ++i) {
        CHECK(i < 100);
        int work = gb_pacing_progress(r, 1);
        CHECK(work >= 0);
        if (!work)
            return;
    }
}
static void pace_update(struct gb_pacing_output *o, struct gb_surface *surface,
                        struct gb_surface_buffer *buffer_)
{
    struct gb_surface_status state = status(surface);
    CHECK(!gb_pacing_output_update(o, state.frames,
                                   state.configured && !state.closed && !state.error &&
                                       !state.dirty && !state.rendering && !state.frame_pending &&
                                       gb_surface_buffer_writable(buffer_)));
}
static void pacing_pipeline(struct gb_surface *surfaces[2], struct gb_surface_buffer *buffers[4])
{
    struct gb_pacing pacing = {};
    struct gb_pacing_source source = {};
    struct gb_pacing_output outputs[2] = {};
    struct gb_pacing_binding bindings[2] = {};
    struct gb_pacing_request request = {}, *received = nullptr;
    struct gb_pacing_grant grant;
    CHECK(!gb_pacing_init(&pacing, 99) && !gb_pacing_source_init(&source, &pacing));
    for (unsigned i = 0; i < 2; ++i) {
        CHECK(!gb_pacing_output_init(&outputs[i], &pacing) &&
              !gb_pacing_bind(&bindings[i], &source, &outputs[i]));
        struct gb_pacing_capture capture;
        CHECK(!gb_pacing_capture(&bindings[i], &capture) &&
              !gb_pacing_acknowledge(&bindings[i], capture));
        pace_update(&outputs[i], surfaces[i], buffers[i]);
    }
    CHECK(!gb_pacing_begin(&source, &request));
    pace_progress(&pacing);
    CHECK(gb_pacing_next(&pacing, 10, &received, &grant) == 1 && received == &request &&
          !grant.status && grant.output == outputs[1].identity);
    /* An unchanged producer reply needs a new compositor hint. No buffer work
     * is invented, and the blocked other output cannot supply a duplicate. */
    CHECK(!gb_pacing_begin(&source, &request));
    pace_progress(&pacing);
    struct gb_pacing_output *probe;
    CHECK(gb_pacing_probe(&pacing, 10, &probe) == 1 && probe == &outputs[1]);
    CHECK(gb_pacing_probe_validate(probe) == 1);
    uint64_t hint = status(surfaces[1]).frames;
    uint32_t empty = views[1].empty_commits;
    unsigned configured = 0;
    CHECK(!gb_surface_observe(surfaces[1], configured_notice, &configured));
    configured = 0;
    views[1].serial = 18;
    zwlr_layer_surface_v1_send_configure(views[1].layer, views[1].serial, 641, 31);
    uint64_t configured_by = test_deadline();
    while (!configured) {
        CHECK(test_now() < configured_by);
        turn();
    }
    CHECK(!gb_surface_observe(surfaces[1], nullptr, nullptr));
    CHECK(!gb_surface_pace(surfaces[1], hint));
    pace_update(probe, surfaces[1], buffers[1]);
    pace_progress(&pacing);
    CHECK(!gb_pacing_next(&pacing, 10, &received, &grant));
    uint64_t end = test_deadline();
    while (views[1].empty_commits == empty) {
        CHECK(test_now() < end);
        turn();
    }
    CHECK(views[1].commits == 1 && views[1].frame && views[1].ack == 18 &&
          views[1].empty_commits == empty + 1 && status(surfaces[0]).frame_pending);
    release_frame(&views[1]);
    while (status(surfaces[1]).frame_pending) {
        CHECK(test_now() < end);
        turn();
    }
    pace_update(probe, surfaces[1], buffers[1]);
    pace_progress(&pacing);
    CHECK(gb_pacing_next(&pacing, 10, &received, &grant) == 1 && !grant.status &&
          grant.output == outputs[1].identity && grant.frame == hint + 1);
    /* A newer callback alone cannot authorize a producer version that this
     * consumer has not finished preparing. */
    struct gb_pacing_source *batch[] = {&source};
    CHECK(!gb_pacing_publish(&pacing, batch, 1) && !gb_pacing_begin(&source, &request));
    struct gb_pacing_capture capture;
    CHECK(!gb_pacing_capture(&bindings[1], &capture));
    CHECK(!gb_surface_pace(surfaces[1], hint + 1));
    pace_update(&outputs[1], surfaces[1], buffers[1]);
    end = test_deadline();
    while (views[1].empty_commits < empty + 2) {
        CHECK(test_now() < end);
        turn();
    }
    release_frame(&views[1]);
    while (status(surfaces[1]).frame_pending) {
        CHECK(test_now() < end);
        turn();
    }
    pace_update(&outputs[1], surfaces[1], buffers[1]);
    pace_progress(&pacing);
    CHECK(!gb_pacing_next(&pacing, 10, &received, &grant));
    CHECK(!gb_pacing_acknowledge(&bindings[1], capture));
    CHECK(gb_pacing_next(&pacing, 10, &received, &grant) == 1 && !grant.status &&
          grant.model.version == capture.model.version && grant.frame == hint + 2);
    CHECK(status(surfaces[1]).commits == 1 && gb_surface_buffer_writable(buffers[1]));
    for (unsigned i = 0; i < 2; ++i)
        CHECK(!gb_pacing_unbind(&bindings[i]) && !gb_pacing_output_close(&outputs[i]) &&
              !gb_pacing_output_finish(&outputs[i]));
    CHECK(!gb_pacing_source_close(&source) && !gb_pacing_source_finish(&source) &&
          !gb_pacing_finish(&pacing));
}

#include "helpers/color_surface.h"
#include "helpers/gpu_surface.h"
static unsigned atomic_commit_observations;
static void check_atomic_region_commit(struct server_surface *v)
{
    if (!v->initial || !v->buffer)
        return;
    ++atomic_commit_observations;
    if (atomic_commit_observations == 1) {
        CHECK(v->committed_damage.count == 2 && v->has_committed_input &&
              v->committed_input.count == 1 && v->has_committed_opaque &&
              v->committed_opaque.count == 1);
    }
}
static void region_surface_checks(uint64_t output_id)
{
    struct gb_surface_config settings = {.color_policy = GB_COLOR_COMPOSITOR_DEFAULT,
                                         .height = 31,
                                         .preferred_width = 641,
                                         .preferred_height = 31,
                                         .anchors = 13,
                                         .layer = 2,
                                         .exclusive_zone = 31,
                                         .input_region_mode = GB_INPUT_REGION_INTERACTIVE,
                                         .accepts_input = true,
                                         .namespace = "gaybar-test"};
    struct gb_surface *surface = nullptr;
    CHECK(gb_surface_create(&surface, shell, output_id, &settings) == 0);
    await_configure(surface);
    barrier();

    /* Error / invalid argument validation */
    CHECK(gb_surface_set_input_rects(nullptr, nullptr, 0) == -EINVAL);
    CHECK(gb_surface_set_input_rects(surface, nullptr, 1) == -EINVAL);
    CHECK(gb_surface_set_opaque_rects(nullptr, nullptr, 0) == -EINVAL);
    CHECK(gb_surface_set_opaque_rects(surface, nullptr, 1) == -EINVAL);
    CHECK(gb_surface_stage_frame_regions(surface, nullptr, 1, nullptr, 0) == -EINVAL);
    CHECK(gb_surface_stage_frame_regions(surface, nullptr, 0, nullptr, 1) == -EINVAL);

    pixel_fd = memfd_create("surface-test", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    CHECK(pixel_fd >= 0 && ftruncate(pixel_fd, 4 * 1024 * 1024) == 0);
    CHECK(fcntl(pixel_fd, F_ADD_SEALS, F_SEAL_GROW | F_SEAL_SHRINK) == 0 &&
          gb_shm_pool_create(&pool, shell, pixel_fd) == 0);
    struct gb_surface_buffer *buf = buffer(surface);

    /* 1. Frame 1: stage sp120 input + opaque regions -> 0 standalone commits ->
     *    single atomic wl_surface.commit delivers attach + damage + input + opaque! */
    uint32_t total_before = views[0].total_commits;
    uint32_t empty_before = views[0].empty_commits;
    struct gb_sp120_rect in1 = {120 * 10 + 10, 120 * 2 + 10, 120 * 130 + 110, 120 * 28 + 110};
    struct gb_sp120_rect op1 = {120 * 10 + 10, 120 * 2 + 10, 120 * 130 + 110, 120 * 28 + 110};
    CHECK(gb_surface_stage_frame_regions(surface, &in1, 1, &op1, 1) == 0);
    barrier();
    CHECK(views[0].total_commits == total_before && views[0].empty_commits == empty_before &&
          views[0].input_region_requests == 0 && views[0].opaque_region_requests == 0);

    struct gb_frame frame = {};
    CHECK(gb_surface_begin_frame(surface, buf, &frame) == 0);
    CHECK(gb_surface_finish_frame(surface, &frame, buf, 0) == 0);
    await_commit(&views[0], 1);
    barrier();
    /* Commit delta == 1, zero empty commits, exact outward input & inward opaque! */
    CHECK(views[0].total_commits == total_before + 1 && views[0].empty_commits == empty_before);
    CHECK(views[0].input_region_requests == 1 && views[0].opaque_region_requests == 1);
    CHECK(views[0].has_committed_input && views[0].committed_input.count == 1 &&
          views[0].committed_input.rects[0].x == 10 && views[0].committed_input.rects[0].y == 2 &&
          views[0].committed_input.rects[0].width == 121 &&
          views[0].committed_input.rects[0].height == 27);
    CHECK(views[0].has_committed_opaque && views[0].committed_opaque.count == 1 &&
          views[0].committed_opaque.rects[0].x == 11 && views[0].committed_opaque.rects[0].y == 3 &&
          views[0].committed_opaque.rects[0].width == 119 &&
          views[0].committed_opaque.rects[0].height == 25);

    release_frame(&views[0]);
    release_buffer(&views[0]);
    uint64_t end = test_deadline();
    while (status(surface).frame_pending || !gb_surface_buffer_writable(buf)) {
        CHECK(test_now() < end);
        turn();
    }

    /* 2. Frame 2: stage DIFFERENT sp120 coords that round to IDENTICAL Wayland logical boxes ->
     *    deduplication emits 0 region requests! */
    struct gb_sp120_rect in_same = {120 * 10 + 90, 120 * 2 + 80, 120 * 130 + 1, 120 * 28 + 1};
    struct gb_sp120_rect op_same = {120 * 10 + 119, 120 * 2 + 119, 120 * 130 + 1, 120 * 28 + 1};
    CHECK(gb_surface_invalidate(surface, 2) == 0);
    CHECK(gb_surface_stage_frame_regions(surface, &in_same, 1, &op_same, 1) == 0);
    CHECK(gb_surface_begin_frame(surface, buf, &frame) == 0);
    const struct gb_damage sparse = {.count = 2, .rects = {{7, 2, 38, 13}, {100, 5, 160, 20}}};
    atomic_commit_observations = 0;
    inspect_commit = check_atomic_region_commit;
    CHECK(gb_surface_finish_text_frame(surface, &frame, buf, 0, (struct gb_text_target){},
                                       (struct gb_cursor_rect){}, (struct gb_bytes){},
                                       &sparse) == 0);
    await_commit(&views[0], 2);
    barrier();
    inspect_commit = nullptr;
    CHECK(atomic_commit_observations == 1);
    CHECK(views[0].total_commits == total_before + 2 && views[0].empty_commits == empty_before);
    CHECK(views[0].input_region_requests == 1 && views[0].opaque_region_requests == 1);

    release_frame(&views[0]);
    release_buffer(&views[0]);
    while (status(surface).frame_pending || !gb_surface_buffer_writable(buf)) {
        CHECK(test_now() < end);
        turn();
    }

    /* 3. Frame 3: sub-1px sp120 rect collapses inward opaque -> nullptr clear, while outward input
     *    expands to 1x1! Still exactly 1 commit! */
    struct gb_sp120_rect tiny = {130, 130, 200, 200};
    CHECK(gb_surface_invalidate(surface, 3) == 0);
    CHECK(gb_surface_stage_frame_regions(surface, &tiny, 1, &tiny, 1) == 0);
    CHECK(gb_surface_begin_frame(surface, buf, &frame) == 0);
    CHECK(gb_surface_finish_text_frame(surface, &frame, buf, 0, (struct gb_text_target){},
                                       (struct gb_cursor_rect){}, (struct gb_bytes){},
                                       &sparse) == 0);
    await_commit(&views[0], 3);
    barrier();
    CHECK(views[0].total_commits == total_before + 3 && views[0].empty_commits == empty_before);
    CHECK(views[0].input_region_requests == 2 && views[0].opaque_region_requests == 2);
    CHECK(!views[0].has_committed_opaque);
    CHECK(views[0].has_committed_input && views[0].committed_input.count == 1 &&
          views[0].committed_input.rects[0].x == 1 && views[0].committed_input.rects[0].y == 1 &&
          views[0].committed_input.rects[0].width == 1 &&
          views[0].committed_input.rects[0].height == 1);

    release_frame(&views[0]);
    release_buffer(&views[0]);
    while (status(surface).frame_pending || !gb_surface_buffer_writable(buf)) {
        CHECK(test_now() < end);
        turn();
    }

    /* 4. Frame 4: staging empty opaque again emits 0 opaque requests; empty input emits explicit
     *    empty wl_region (click-through, NOT nullptr!). */
    CHECK(gb_surface_invalidate(surface, 4) == 0);
    CHECK(gb_surface_stage_frame_regions(surface, nullptr, 0, nullptr, 0) == 0);
    CHECK(gb_surface_begin_frame(surface, buf, &frame) == 0);
    CHECK(gb_surface_finish_text_frame(surface, &frame, buf, 0, (struct gb_text_target){},
                                       (struct gb_cursor_rect){}, (struct gb_bytes){},
                                       &sparse) == 0);
    await_commit(&views[0], 4);
    barrier();
    CHECK(views[0].total_commits == total_before + 4 && views[0].empty_commits == empty_before);
    CHECK(views[0].opaque_region_requests == 2 && !views[0].has_committed_opaque);
    CHECK(views[0].input_region_requests == 3 && views[0].has_committed_input &&
          views[0].committed_input.count == 0);

    release_frame(&views[0]);
    release_buffer(&views[0]);
    while (status(surface).frame_pending || !gb_surface_buffer_writable(buf)) {
        CHECK(test_now() < end);
        turn();
    }

    /* 5. Standalone gb_surface_set_opaque_rects & set_input_rects while idle:
     *    commit once on change, 0 requests & 0 commits on duplicate, clear via nullptr! */
    struct gb_sp120_rect log_op = {4 * 120, 2 * 120, 104 * 120, 22 * 120};
    CHECK(gb_surface_set_opaque_rects(surface, &log_op, 1) == 0);
    while (views[0].empty_commits == empty_before) {
        CHECK(test_now() < end);
        turn();
    }
    barrier();
    CHECK(views[0].empty_commits == empty_before + 1 && views[0].opaque_region_requests == 3 &&
          views[0].has_committed_opaque && views[0].committed_opaque.count == 1 &&
          views[0].committed_opaque.rects[0].x == 4 && views[0].committed_opaque.rects[0].y == 2 &&
          views[0].committed_opaque.rects[0].width == 100 &&
          views[0].committed_opaque.rects[0].height == 20);
    /* Setting the exact same logical opaque rect again emits 0 requests and 0 commits! */
    CHECK(gb_surface_set_opaque_rects(surface, &log_op, 1) == 0);
    barrier();
    CHECK(views[0].empty_commits == empty_before + 1 && views[0].opaque_region_requests == 3);
    /* Standalone sp120 opaque update -> clear via empty -> repeat empty deduplicated! */
    CHECK(gb_surface_set_opaque_rects(surface, &op1, 1) == 0);
    while (views[0].empty_commits == empty_before + 1) {
        CHECK(test_now() < end);
        turn();
    }
    barrier();
    CHECK(views[0].opaque_region_requests == 4 && views[0].has_committed_opaque &&
          views[0].committed_opaque.rects[0].x == 11 &&
          views[0].committed_opaque.rects[0].width == 119);
    CHECK(gb_surface_set_opaque_rects(surface, nullptr, 0) == 0);
    while (views[0].empty_commits == empty_before + 2) {
        CHECK(test_now() < end);
        turn();
    }
    barrier();
    CHECK(views[0].opaque_region_requests == 5 && !views[0].has_committed_opaque);
    CHECK(gb_surface_set_opaque_rects(surface, nullptr, 0) == 0);
    barrier();
    CHECK(views[0].empty_commits == empty_before + 3 && views[0].opaque_region_requests == 5);
    /* Standalone sp120 input update + equivalent sp120 deduplication! */
    CHECK(gb_surface_set_input_rects(surface, &in1, 1) == 0);
    while (views[0].empty_commits == empty_before + 3) {
        CHECK(test_now() < end);
        turn();
    }
    barrier();
    CHECK(views[0].input_region_requests == 4 && views[0].has_committed_input &&
          views[0].committed_input.count == 1 && views[0].committed_input.rects[0].x == 10 &&
          views[0].committed_input.rects[0].width == 121);
    CHECK(gb_surface_set_input_rects(surface, &in_same, 1) == 0);
    barrier();
    CHECK(views[0].empty_commits == empty_before + 4 && views[0].input_region_requests == 4);
    /* Huge count rejected cleanly with -EOVERFLOW before allocating. */
    CHECK(gb_surface_set_opaque_rects(surface, &op1, (UINT32_MAX - 64u) / 24u + 1u) == -EOVERFLOW);

    /* 6. Click-through surface (GB_INPUT_REGION_NONE, accepts_input=false) preserves empty input
     *    region while still supporting atomic staged opaque_region! */
    struct gb_surface_config none_cfg = settings;
    none_cfg.input_region_mode = GB_INPUT_REGION_NONE;
    none_cfg.accepts_input = false;
    struct gb_surface *ct = nullptr;
    CHECK(gb_surface_create(&ct, shell, output_id, &none_cfg) == 0);
    await_configure(ct);
    barrier();
    CHECK(views[1].has_committed_input && views[1].committed_input.count == 0 &&
          views[1].input_region_requests == 1);
    struct gb_surface_buffer *ct_buf = buffer(ct);
    uint32_t ct_total = views[1].total_commits;
    CHECK(gb_surface_stage_frame_regions(ct, &in1, 1, &op1, 1) == 0);
    CHECK(gb_surface_begin_frame(ct, ct_buf, &frame) == 0);
    CHECK(gb_surface_finish_frame(ct, &frame, ct_buf, 0) == 0);
    await_commit(&views[1], 1);
    barrier();
    CHECK(views[1].total_commits == ct_total + 1 && views[1].input_region_requests == 1 &&
          views[1].has_committed_input && views[1].committed_input.count == 0 &&
          views[1].opaque_region_requests == 1 && views[1].has_committed_opaque &&
          views[1].committed_opaque.count == 1 && views[1].committed_opaque.rects[0].x == 11);
    release_frame(&views[1]);
    release_buffer(&views[1]);
    while (status(ct).frame_pending || !gb_surface_buffer_writable(ct_buf)) {
        CHECK(test_now() < end);
        turn();
    }
    CHECK(gb_surface_buffer_destroy(&ct_buf) == 0);
    CHECK(gb_surface_close(ct) == 0);
    while (gb_surface_destroy(&ct) == -EBUSY) {
        CHECK(test_now() < end);
        turn();
    }

    /* 7. GB_INPUT_REGION_FULL surface: staging opaque on frame 1 then (nullptr, 0, nullptr, 0) on
     *    frame 2 clears stale opaque_region to nullptr while leaving input_region untouched! */
    struct gb_surface_config full_cfg = settings;
    full_cfg.input_region_mode = GB_INPUT_REGION_FULL;
    struct gb_surface *full_s = nullptr;
    CHECK(gb_surface_create(&full_s, shell, output_id, &full_cfg) == 0);
    await_configure(full_s);
    barrier();
    struct gb_surface_buffer *full_buf = buffer(full_s);
    CHECK(gb_surface_stage_frame_regions(full_s, &in1, 1, &op1, 1) == 0);
    CHECK(gb_surface_begin_frame(full_s, full_buf, &frame) == 0);
    CHECK(gb_surface_finish_frame(full_s, &frame, full_buf, 0) == 0);
    await_commit(&views[2], 1);
    barrier();
    CHECK(views[2].input_region_requests == 0 && !views[2].has_committed_input &&
          views[2].opaque_region_requests == 1 && views[2].has_committed_opaque &&
          views[2].committed_opaque.count == 1);
    release_frame(&views[2]);
    release_buffer(&views[2]);
    while (status(full_s).frame_pending || !gb_surface_buffer_writable(full_buf)) {
        CHECK(test_now() < end);
        turn();
    }
    CHECK(gb_surface_invalidate(full_s, 2) == 0);
    CHECK(gb_surface_stage_frame_regions(full_s, nullptr, 0, nullptr, 0) == 0);
    CHECK(gb_surface_begin_frame(full_s, full_buf, &frame) == 0);
    CHECK(gb_surface_finish_frame(full_s, &frame, full_buf, 0) == 0);
    await_commit(&views[2], 2);
    barrier();
    CHECK(views[2].input_region_requests == 0 && !views[2].has_committed_input &&
          views[2].opaque_region_requests == 2 && !views[2].has_committed_opaque);
    release_frame(&views[2]);
    release_buffer(&views[2]);
    while (status(full_s).frame_pending || !gb_surface_buffer_writable(full_buf)) {
        CHECK(test_now() < end);
        turn();
    }
    CHECK(gb_surface_buffer_destroy(&full_buf) == 0);
    CHECK(gb_surface_close(full_s) == 0);
    while (gb_surface_destroy(&full_s) == -EBUSY) {
        CHECK(test_now() < end);
        turn();
    }

    CHECK(close(pixel_fd) == 0);
    CHECK(gb_surface_buffer_destroy(&buf) == 0);
    CHECK(gb_surface_close(surface) == 0);
    CHECK(gb_surface_set_opaque_rects(surface, &op1, 1) == -ESHUTDOWN);
    CHECK(gb_surface_stage_frame_regions(surface, nullptr, 0, nullptr, 0) == -ESHUTDOWN);
    while (gb_surface_destroy(&surface) == -EBUSY) {
        CHECK(test_now() < end);
        turn();
    }
    CHECK(gb_shm_pool_destroy(&pool) == 0 && !pool);
}
static void run_surface_mode(const char *mode_arg)
{
    int argc = mode_arg ? 2 : 1;
    const char *argv_local[] = {"wayland_input_suite_test", mode_arg, nullptr};
    const char **argv = argv_local;
    if (argc == 2) {
        const char *const cases[] = {"--gpu-loss-release", "--gpu-loss-both", "--gpu-loss-retry"};
        for (unsigned i = 0; i < sizeof(cases) / sizeof(*cases); ++i)
            if (!strcmp(argv[1], cases[i]))
                loss_release_case = i + 1;
    }
    testing_reuse = loss_release_case || (argc == 2 && !strcmp(argv[1], "--gpu-live"));
    bool gpu = testing_reuse || (argc == 2 && !strcmp(argv[1], "--gpu"));
    bool color = argc == 2 && !strcmp(argv[1], "--color");
    bool regions = argc == 2 && !strcmp(argv[1], "--regions");
    CHECK(gpu || color || regions || argc == 1);
    server = wl_display_create();
    CHECK(server && wl_display_init_shm(server) == 0);
    color_test.reject_parametric = color;
    color_test.hold = color;
    struct wl_global *color_manager = test_color_global();
    CHECK(color_manager);
    struct wl_protocol_logger *logger =
        wl_display_add_protocol_logger(server, record_protocol, nullptr);
    CHECK(logger);
    CHECK(wl_global_create(server, &wl_compositor_interface, 6, nullptr, bind_compositor));
    CHECK(wl_global_create(server, &zwlr_layer_shell_v1_interface, 5, nullptr, bind_layer));
    CHECK(wl_global_create(server, &wp_viewporter_interface, 1, nullptr, bind_viewporter));
    CHECK(wl_global_create(server, &wp_fractional_scale_manager_v1_interface, 1, nullptr,
                           bind_fractional));
    struct output_fixture a = {.name = "A"}, b = {.name = "B", .millimetres = (int32_t[]){-1, -1}};
    a.global = wl_global_create(server, &wl_output_interface, 4, &a, bind_output);
    b.global = wl_global_create(server, &wl_output_interface, 4, &b, bind_output);
    CHECK(a.global && b.global);
    int pair[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) == 0);
    struct wl_client *client = wl_client_create(server, pair[1]);
    CHECK(client);
    client_alive = true;
    client_death.notify = client_destroyed;
    wl_client_add_destroy_listener(client, &client_death);
    struct wl_display *display = wl_display_connect_to_fd(pair[0]);
    CHECK(display);
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(gb_reactor_create(&reactor, &config, &diagnostic) == 0 &&
          gb_wayland_attach(&connection, reactor, 1, display, 65536) == 0);
    CHECK(gb_shell_create(&shell, connection) == 0);
    uint64_t end = test_deadline(), ids[2] = {};
    for (;;) {
        uint32_t caps;
        bool enumerated;
        CHECK(gb_shell_capabilities(shell, &caps, &enumerated) == 0);
        if (enumerated && caps == GB_SHELL_SOFTWARE && gb_shell_output_count(shell) == 2) {
            struct gb_output_info x, y;
            CHECK(gb_shell_output(shell, 0, &x) == 0 && gb_shell_output(shell, 1, &y) == 0);
            if (x.ready && y.ready) {
                ids[!strcmp(x.name, "A") ? 0 : 1] = x.identity;
                ids[!strcmp(y.name, "A") ? 0 : 1] = y.identity;
                break;
            }
        }
        CHECK(test_now() < end);
        turn();
    }
    if (color) {
        color_checks(ids, color_manager);
        goto cleanup;
    }
    if (gpu) {
        gpu_checks(ids[0]);
        goto cleanup;
    }
    if (regions) {
        region_surface_checks(ids[0]);
        goto cleanup;
    }
    struct gb_output_info snapshot[2];
    memset(snapshot, 0xa5, sizeof(snapshot));
    uint32_t snapshot_count;
    uint64_t snapshot_revision;
    CHECK(gb_shell_outputs(shell, snapshot, 1, &snapshot_count, &snapshot_revision) == -ENOSPC &&
          snapshot_count == 2);
    for (size_t i = 0; i < sizeof(snapshot); ++i)
        CHECK(((const uint8_t *)snapshot)[i] == 0xa5);
    CHECK(gb_shell_outputs(shell, snapshot, 2, &snapshot_count, &snapshot_revision) == 0 &&
          snapshot[0].identity > snapshot[1].identity);
    unsigned virtual_index = snapshot[0].identity == ids[1] ? 0 : 1;
    CHECK(!snapshot[virtual_index].physical_width && !snapshot[virtual_index].physical_height &&
          snapshot[virtual_index].mode_width == 1920 &&
          snapshot[1 - virtual_index].physical_width == 600);
    uint64_t before_measurement = snapshot[virtual_index].revision;
    wl_output_send_geometry(b.resource, 0, 0, 410, -1, WL_OUTPUT_SUBPIXEL_UNKNOWN, "", "",
                            WL_OUTPUT_TRANSFORM_NORMAL);
    wl_output_send_done(b.resource);
    do {
        turn();
        CHECK(test_now() < end &&
              !gb_shell_outputs(shell, snapshot, 2, &snapshot_count, &snapshot_revision));
    } while (snapshot[virtual_index].revision == before_measurement);
    CHECK(snapshot[virtual_index].identity == ids[1] && snapshot[virtual_index].ready &&
          !snapshot[virtual_index].error && snapshot[virtual_index].physical_width == 410 &&
          !snapshot[virtual_index].physical_height && !*snapshot[virtual_index].make &&
          !*snapshot[virtual_index].model);
    struct gb_surface_config settings = {.color_policy = GB_COLOR_COMPOSITOR_DEFAULT,
                                         .height = 31,
                                         .preferred_width = 641,
                                         .preferred_height = 31,
                                         .anchors = 13,
                                         .layer = 2,
                                         .exclusive_zone = 31,
                                         .namespace = "gaybar-test"};
    struct gb_surface *surfaces[2];
    CHECK(gb_surface_create(&surfaces[0], shell, ids[0], &settings) == 0);
    CHECK(gb_surface_create(&surfaces[1], shell, ids[1], &settings) == 0);
    await_configure(surfaces[0]);
    await_configure(surfaces[1]);
    CHECK(status(surfaces[0]).dirty && status(surfaces[0]).output_ready &&
          gb_surface_pace(surfaces[0], 0) == -EINPROGRESS);
    CHECK(!gb_surface_observe(surfaces[0], observe_pacing, surfaces[0]) &&
          !gb_surface_observe(surfaces[0], nullptr, nullptr));
    pthread_t foreign;
    CHECK(!pthread_create(&foreign, nullptr, foreign_pacing, surfaces[0]) &&
          !pthread_join(foreign, nullptr));
    CHECK(status(surfaces[0]).geometry.pixel_width == 802 &&
          status(surfaces[0]).geometry.pixel_height == 39);
    scale_policy(surfaces[0]);
    pixel_fd = memfd_create("surface-test", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    CHECK(pixel_fd >= 0 && ftruncate(pixel_fd, 8 * 1024 * 1024) == 0);
    CHECK(gb_shm_pool_create(&pool, shell, pixel_fd) == -EPERM && !pool);
    CHECK(fcntl(pixel_fd, F_ADD_SEALS, F_SEAL_GROW | F_SEAL_SHRINK) == 0 &&
          gb_shm_pool_create(&pool, shell, pixel_fd) == 0);
    struct gb_surface_buffer *invalid;
    CHECK(gb_surface_buffer_create(&invalid, surfaces[0], pool, 8 * 1024 * 1024 - 4, 2, 1, 8) ==
              -EINVAL &&
          !invalid);
    struct gb_surface_buffer *buffers[4] = {buffer(surfaces[0]), buffer(surfaces[1]), nullptr,
                                            nullptr};
    struct gb_frame frames[2];
    CHECK(gb_surface_begin_frame(surfaces[0], buffers[0], &frames[0]) == 0);
    CHECK(!gb_surface_buffer_writable(buffers[0]) &&
          gb_surface_buffer_destroy(&buffers[0]) == -EBUSY);
    CHECK(gb_surface_begin_frame(surfaces[1], buffers[1], &frames[1]) == 0);
    CHECK(gb_surface_pace(surfaces[1], 0) == -EINPROGRESS);
    struct gb_wayland_stats credit;
    CHECK(gb_wayland_get_stats(connection, &credit) == 0 && credit.output_credit >= 92);
    CHECK(gb_wayland_reserve_output(connection, credit.output_credit - 91) == 0);
    CHECK(gb_surface_finish_frame(surfaces[0], &frames[0], buffers[0], 0) == -EAGAIN);
    CHECK(status(surfaces[0]).rendering && !status(surfaces[0]).commits);
    /* Same geometry, new serial (including wrap to zero): use the valid render
     * and acknowledge the newest configure, rather than invalidating its pixels. */
    views[0].serial = 0;
    zwlr_layer_surface_v1_send_configure(views[0].layer, 0, 641, 31);
    for (unsigned i = 0; i < 3; ++i)
        turn();
    CHECK(gb_surface_finish_frame(surfaces[0], &frames[0], buffers[0], 0) == 0);
    const struct gb_damage empty_damage = {};
    CHECK(gb_surface_finish_text_frame(surfaces[1], &frames[1], buffers[1], 0,
                                       (struct gb_text_target){}, (struct gb_cursor_rect){},
                                       (struct gb_bytes){}, &empty_damage) == 0);
    await_commit(&views[0], 1);
    await_commit(&views[1], 1);
    CHECK(views[1].committed_damage.count == 1 &&
          views[1].committed_damage.rects[0].r == (int32_t)frames[1].pixel_width &&
          views[1].committed_damage.rects[0].b == (int32_t)frames[1].pixel_height);
    CHECK(pools_created == 1 && !pools_destroyed && buffers_created == 2 && pixel_mappings() == 1);
    CHECK(gb_shm_pool_destroy(&pool) == -EBUSY && pool);
    release_frame(&views[1]);
    release_buffer(&views[1]);
    end = test_deadline();
    while (status(surfaces[1]).frame_pending || !gb_surface_buffer_writable(buffers[1])) {
        CHECK(test_now() < end);
        turn();
    }
    /* Reconfiguring an idle, unchanged surface still acknowledges and commits
     * the configure, without acquiring a render or a frame callback. */
    views[1].serial = 17;
    zwlr_layer_surface_v1_send_configure(views[1].layer, views[1].serial, 641, 31);
    end = test_deadline();
    while (!views[1].empty_commits) {
        CHECK(test_now() < end);
        turn();
    }
    CHECK(views[1].ack == 17 && views[1].commits == 1 && !views[1].frame &&
          !status(surfaces[1]).dirty && status(surfaces[1]).commits == 1);
    uint64_t hint = status(surfaces[1]).frames;
    uint32_t empty = views[1].empty_commits;
    CHECK(hint && gb_surface_pace(surfaces[1], hint - 1) == 1 &&
          gb_surface_pace(surfaces[1], hint + 1) == -ESTALE);
    CHECK(!gb_wayland_get_stats(connection, &credit) && credit.output_credit >= 20 &&
          !gb_wayland_reserve_output(connection, credit.output_credit - 19));
    CHECK(gb_surface_pace(surfaces[1], hint) == -EAGAIN && !status(surfaces[1]).frame_pending);
    for (unsigned i = 0; i < 3; ++i)
        turn();
    CHECK(!gb_surface_pace(surfaces[1], hint) && !gb_surface_pace(surfaces[1], hint));
    CHECK(!gb_surface_pace(surfaces[0], 0)); /* Reuse its already committed callback. */
    end = test_deadline();
    while (views[1].empty_commits == empty) {
        CHECK(test_now() < end);
        turn();
    }
    CHECK(views[1].empty_commits == empty + 1 && views[1].commits == 1 && views[1].frame &&
          status(surfaces[1]).commits == 1 && !status(surfaces[1]).dirty &&
          gb_surface_buffer_writable(buffers[1]) && status(surfaces[0]).frame_pending);
    release_frame(&views[1]);
    end = test_deadline();
    while (status(surfaces[1]).frame_pending) {
        CHECK(test_now() < end);
        turn();
    }
    CHECK(gb_surface_pace(surfaces[1], hint) == 1 && status(surfaces[1]).frames == hint + 1 &&
          status(surfaces[1]).commits == 1 && status(surfaces[0]).frames == 0);
    pacing_pipeline(surfaces, buffers);
    CHECK(gb_surface_invalidate(surfaces[0], 2) == 0 && gb_surface_invalidate(surfaces[1], 2) == 0);
    CHECK(gb_surface_pace(surfaces[1], status(surfaces[1]).frames) == -EINPROGRESS);
    CHECK(gb_surface_begin_frame(surfaces[0], buffers[0], &frames[0]) == -EAGAIN);
    CHECK(gb_surface_begin_frame(surfaces[1], buffers[1], &frames[1]) == 0);
    CHECK(gb_surface_finish_text_frame(surfaces[1], &frames[1], buffers[1], 0,
                                       (struct gb_text_target){}, (struct gb_cursor_rect){},
                                       (struct gb_bytes){}, &empty_damage) == 0);
    await_commit(&views[1], 2);
    CHECK(!views[1].committed_damage.count);
    release_frame(&views[0]);
    end = test_deadline();
    while (status(surfaces[0]).frame_pending) {
        CHECK(test_now() < end);
        turn();
    }
    CHECK(gb_surface_begin_frame(surfaces[0], buffers[0], &frames[0]) ==
          -EAGAIN); /* frame is not release */
    /* A second buffer can advance while the older storage remains borrowed.
     * Release the newer one first: releases identify storage, not frame order. */
    buffers[3] = buffer(surfaces[0]);
    CHECK(gb_surface_begin_frame(surfaces[0], buffers[3], &frames[0]) == 0);
    const struct gb_damage sparse_damage = {.count = 2,
                                            .rects = {{7, 2, 38, 13}, {379, 29, 391, 31}}};
    CHECK(gb_surface_finish_text_frame(surfaces[0], &frames[0], buffers[3], 0,
                                       (struct gb_text_target){}, (struct gb_cursor_rect){},
                                       (struct gb_bytes){}, &sparse_damage) == 0);
    await_commit(&views[0], 2);
    CHECK(views[0].committed_damage.count == 2 &&
          !memcmp(views[0].committed_damage.rects, sparse_damage.rects,
                  2 * sizeof(struct gb_damage_rect)));
    CHECK(views[0].destination_requests == 1 && views[0].source_requests == 1 &&
          views[0].source_width == 205120 && views[0].source_height == 9920);
    CHECK(status(surfaces[0]).attached_buffers == 2);
    struct held_buffer *newest = wl_container_of(views[0].held.prev, newest, link);
    wl_buffer_send_release(newest->resource);
    wl_list_remove(&newest->destroyed.link);
    wl_list_remove(&newest->link);
    free(newest);
    end = test_deadline();
    while (!gb_surface_buffer_writable(buffers[3])) {
        CHECK(test_now() < end);
        turn();
    }
    CHECK(!gb_surface_buffer_writable(buffers[0]) && status(surfaces[0]).attached_buffers == 1 &&
          status(surfaces[0]).frame_pending);
    CHECK(gb_surface_invalidate(surfaces[0], 3) == 0 &&
          gb_surface_begin_frame(surfaces[0], buffers[3], &frames[0]) == -EAGAIN);
    release_frame(&views[0]);
    release_buffer(&views[0]);
    end = test_deadline();
    while (status(surfaces[0]).frame_pending || !gb_surface_buffer_writable(buffers[0])) {
        CHECK(test_now() < end);
        turn();
    }
    CHECK(gb_surface_begin_frame(surfaces[0], buffers[0], &frames[0]) == 0);
    CHECK(!gb_surface_set_raster_scale(surfaces[0], gb_scale_from_factor(1.2500000000001)) &&
          status(surfaces[0]).geometry.pixel_width == frames[0].pixel_width &&
          status(surfaces[0]).geometry.pixel_height == frames[0].pixel_height &&
          gb_surface_finish_frame(surfaces[0], &frames[0], buffers[0], 0) == -ESTALE &&
          gb_surface_buffer_writable(buffers[0]));
    CHECK(!gb_surface_set_raster_scale(surfaces[0], 0) &&
          !gb_surface_begin_frame(surfaces[0], buffers[0], &frames[0]));
    wp_fractional_scale_v1_send_preferred_scale(views[0].fractional, 180);
    for (unsigned i = 0; i < 3; ++i)
        turn();
    CHECK(gb_surface_finish_frame(surfaces[0], &frames[0], buffers[0], 0) == -ESTALE);
    CHECK(gb_surface_buffer_writable(buffers[0]));
    buffers[2] = buffer(surfaces[0]);
    CHECK(gb_surface_begin_frame(surfaces[0], buffers[2], &frames[0]) == 0);
    CHECK(gb_surface_invalidate(surfaces[0], 4) == 0);
    CHECK(gb_surface_finish_frame(surfaces[0], &frames[0], buffers[2], 0) == 0);
    CHECK(status(surfaces[0]).dirty && status(surfaces[0]).committed_content == 3);
    await_commit(&views[0], 3);
    CHECK(pools_created == 1 && buffers_created == 4 && pixel_mappings() == 1);
    CHECK(close(pixel_fd) == 0); /* The protocol pool has its independent FD reference. */
    release_frame(&views[0]);
    release_buffer(&views[0]);
    end = test_deadline();
    while (status(surfaces[0]).frame_pending || !gb_surface_buffer_writable(buffers[2])) {
        CHECK(test_now() < end);
        turn();
    }
    CHECK(gb_surface_begin_frame(surfaces[0], buffers[2], &frames[0]) == 0);
    wl_global_destroy(a.global);
    a.global = nullptr;
    for (unsigned i = 0; i < 6; ++i)
        turn();
    CHECK(status(surfaces[0]).closed && a.binds == 1 && gb_shell_output_count(shell) == 1);
    CHECK(gb_surface_finish_frame(surfaces[0], &frames[0], buffers[2], 0) == -ESTALE);
    CHECK(gb_surface_destroy(&surfaces[0]) == -EBUSY);
    CHECK(gb_surface_buffer_destroy(&buffers[0]) == 0 &&
          gb_surface_buffer_destroy(&buffers[2]) == 0 &&
          gb_surface_buffer_destroy(&buffers[3]) == 0);
    CHECK(gb_surface_destroy(&surfaces[0]) == 0);
    CHECK(gb_surface_close(surfaces[1]) == 0);
    CHECK(gb_surface_pace(surfaces[1], 0) == -ESHUTDOWN);
    for (unsigned i = 0; i < 3; ++i)
        turn();
    CHECK(gb_surface_buffer_destroy(&buffers[1]) == -EBUSY);
    CHECK(gb_shm_pool_destroy(&pool) == -EBUSY);
    release_buffer(&views[1]); /* even after surface destruction, storage stays leased */
    end = test_deadline();
    while (!gb_surface_buffer_writable(buffers[1])) {
        CHECK(test_now() < end);
        turn();
    }
    CHECK(gb_surface_buffer_destroy(&buffers[1]) == 0 && gb_surface_destroy(&surfaces[1]) == 0);
    CHECK(gb_shm_pool_destroy(&pool) == 0 && !pool);
    for (unsigned i = 0; i < 3; ++i)
        turn();
    CHECK(pools_destroyed == 1 && pixel_mappings() == 0);
cleanup:
    CHECK(gb_shell_stop(shell) == 0);
    end = test_deadline();
    while (gb_shell_destroy(&shell) == -EBUSY) {
        CHECK(test_now() < end);
        turn();
    }
    CHECK(!shell && gb_wayland_stop(connection) == 0);
    while (gb_wayland_destroy(&connection) == -EBUSY) {
        struct gb_io_event events[16];
        size_t count;
        CHECK(gb_reactor_poll(reactor, events, 16, end, &count) == 0);
        for (size_t i = 0; i < count; ++i)
            CHECK(gb_event_dispatch(&events[i]) == 0);
    }
    CHECK(!connection && gb_reactor_destroy(&reactor) == 0);
    wl_display_destroy_clients(server);
    wl_protocol_logger_destroy(logger);
    wl_display_destroy(server);
    if (regions)
        puts("surface regions: exact sp120 inward opaque, outward input, atomic single-commit "
             "staging, deduplication and click-through preservation passed");
    else if (!gpu && !color)
        puts("layer surfaces: independent outputs, configure/scale generations, explicit idle "
             "hints, "
             "frame/release "
             "separation, stale jobs and teardown passed");
}

struct seat_fixture {
    struct wl_global *global;
    struct wl_resource *seat, *pointer, *cursor;
    const char *name;
    unsigned pointers, releases, shapes;
    uint32_t serial, shape;
};
struct semantic {
    unsigned references, acquisitions, releases;
    uint64_t content, geometry;
};
struct capture {
    struct gb_surface *surface;
    struct semantic *current;
    unsigned calls;
};
static struct gb_reactor *ptr_reactor;
static struct gb_wayland *ptr_connection;
static struct gb_shell *ptr_shell;
static struct gb_shm_pool *ptr_pool;
static struct gb_surface *ptr_surfaces[2];
static struct gb_surface_buffer *ptr_buffers[2];
static struct wl_protocol_logger *ptr_logger;
static struct wl_global *cursor_global;
static struct seat_fixture seats[3] = {{.name = "first"}, {.name = "second"}, {.name = "first"}};
static struct output_fixture ptr_output = {.name = "A"};
static struct semantic models[3];
static struct capture captures[2];
static int expected_error;
static int capture_error;
static bool incomplete_snapshot;

static void pointer_destroyed(struct wl_resource *resource)
{
    struct seat_fixture *seat = wl_resource_get_user_data(resource);
    CHECK(seat->pointer == resource);
    seat->pointer = nullptr;
    ++seat->releases;
}
static const struct wl_pointer_interface pointer_implementation = {.release = destroy_resource};
static void get_pointer(struct wl_client *client, struct wl_resource *resource, uint32_t id)
{
    struct seat_fixture *seat = wl_resource_get_user_data(resource);
    CHECK(!seat->pointer);
    seat->pointer = wl_resource_create(client, &wl_pointer_interface, 11, id);
    CHECK(seat->pointer);
    wl_resource_set_implementation(seat->pointer, &pointer_implementation, seat, pointer_destroyed);
    ++seat->pointers;
}
static void seat_destroyed(struct wl_resource *resource)
{
    struct seat_fixture *seat = wl_resource_get_user_data(resource);
    CHECK(!seat->pointer && !seat->cursor);
    seat->seat = nullptr;
}
static const struct wl_seat_interface seat_implementation = {.get_pointer = get_pointer,
                                                             .release = destroy_resource};
static void ptr_bind_seat(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    struct seat_fixture *seat = data;
    CHECK(version == 11 && !seat->seat);
    seat->seat = wl_resource_create(client, &wl_seat_interface, 11, id);
    CHECK(seat->seat);
    wl_resource_set_implementation(seat->seat, &seat_implementation, seat, seat_destroyed);
    wl_seat_send_capabilities(seat->seat, WL_SEAT_CAPABILITY_POINTER);
    wl_seat_send_name(seat->seat, seat->name);
}
static void cursor_destroyed(struct wl_resource *resource)
{
    struct seat_fixture *seat = wl_resource_get_user_data(resource);
    CHECK(seat->cursor == resource);
    seat->cursor = nullptr;
}
static void set_shape(struct wl_client *client, struct wl_resource *resource, uint32_t serial,
                      uint32_t shape)
{
    (void)client;
    struct seat_fixture *seat = wl_resource_get_user_data(resource);
    seat->serial = serial;
    seat->shape = shape;
    ++seat->shapes;
}
static const struct wp_cursor_shape_device_v1_interface cursor_implementation = {
    .destroy = destroy_resource, .set_shape = set_shape};
static void get_cursor(struct wl_client *client, struct wl_resource *resource, uint32_t id,
                       struct wl_resource *pointer)
{
    (void)resource;
    struct seat_fixture *seat = wl_resource_get_user_data(pointer);
    CHECK(seat && !seat->cursor);
    seat->cursor = wl_resource_create(client, &wp_cursor_shape_device_v1_interface, 2, id);
    CHECK(seat->cursor);
    wl_resource_set_implementation(seat->cursor, &cursor_implementation, seat, cursor_destroyed);
}
static const struct wp_cursor_shape_manager_v1_interface cursor_manager_implementation = {
    .destroy = destroy_resource, .get_pointer = get_cursor};
static void bind_cursor(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    (void)data;
    CHECK(version == 2);
    struct wl_resource *resource =
        wl_resource_create(client, &wp_cursor_shape_manager_v1_interface, 2, id);
    CHECK(resource);
    wl_resource_set_implementation(resource, &cursor_manager_implementation, nullptr, nullptr);
}
static void acquire(void *owner)
{
    struct semantic *model = owner;
    ++model->references;
    ++model->acquisitions;
}
static void release(void *owner)
{
    struct semantic *model = owner;
    CHECK(model->references);
    --model->references;
    ++model->releases;
}
static int capture(void *owner, uint64_t content, uint64_t geometry,
                   struct gb_pointer_snapshot *out)
{
    struct capture *source = owner;
    CHECK(content == source->current->content && geometry == source->current->geometry);
    CHECK(gb_surface_close(source->surface) == -EDEADLK);
    CHECK(gb_shell_progress(ptr_shell, 1) == -EDEADLK);
    ++source->calls;
    if (capture_error)
        return capture_error;
    *out = (struct gb_pointer_snapshot){source->current, acquire, release};
    if (incomplete_snapshot)
        out->release = nullptr;
    return 0;
}
static void ptr_turn(void)
{
    int result = gb_shell_progress(ptr_shell, 32);
    CHECK(result >= 0 || result == expected_error);
    int begun = gb_wayland_begin(ptr_connection, 64);
    CHECK(begun >= 0);
    CHECK(wl_event_loop_dispatch(wl_display_get_event_loop(server), 0) == 0);
    wl_display_flush_clients(server);
    struct gb_io_event events[32];
    size_t count;
    CHECK(gb_reactor_poll(ptr_reactor, events, 32, begun ? 0 : test_now() + 1'000'000, &count) ==
          0);
    for (size_t i = 0; i < count; ++i)
        CHECK(gb_event_dispatch(&events[i]) == 0);
    CHECK(gb_wayland_finish(ptr_connection) == 0);
}
static struct gb_surface_status ptr_status(unsigned index)
{
    struct gb_surface_status result;
    CHECK(gb_surface_get_status(ptr_surfaces[index], &result) == 0);
    return result;
}
static void commit_model(unsigned index, struct semantic *model)
{
    struct gb_frame frame;
    CHECK(gb_surface_invalidate(ptr_surfaces[index], model->content) == 0);
    uint64_t end = test_deadline();
    int result;
    while ((result = gb_surface_begin_frame(ptr_surfaces[index], ptr_buffers[index], &frame)) ==
           -EAGAIN) {
        CHECK(test_now() < end);
        ptr_turn();
    }
    CHECK(result == 0 &&
          gb_surface_finish_frame(ptr_surfaces[index], &frame, ptr_buffers[index], 0) == 0);
    model->geometry = frame.geometry;
    captures[index].current = model;
    while (ptr_status(index).frame_pending || !gb_surface_buffer_writable(ptr_buffers[index])) {
        CHECK(test_now() < end);
        ptr_turn();
    }
}
static void ptr_setup(size_t budget)
{
    automatic_server = true;
    server = wl_display_create();
    CHECK(server && wl_display_init_shm(server) == 0);
    CHECK(test_color_global());
    ptr_logger = wl_display_add_protocol_logger(server, record_protocol, nullptr);
    CHECK(ptr_logger);
    CHECK(wl_global_create(server, &wl_compositor_interface, 6, nullptr, bind_compositor));
    CHECK(wl_global_create(server, &zwlr_layer_shell_v1_interface, 5, nullptr, bind_layer));
    CHECK(wl_global_create(server, &wp_viewporter_interface, 1, nullptr, bind_viewporter));
    CHECK(wl_global_create(server, &wp_fractional_scale_manager_v1_interface, 1, nullptr,
                           bind_fractional));
    cursor_global =
        wl_global_create(server, &wp_cursor_shape_manager_v1_interface, 2, nullptr, bind_cursor);
    CHECK(cursor_global);
    ptr_output.global = wl_global_create(server, &wl_output_interface, 4, &ptr_output, bind_output);
    CHECK(ptr_output.global);
    for (unsigned i = 0; i < 2; ++i) {
        seats[i].global =
            wl_global_create(server, &wl_seat_interface, 11, &seats[i], ptr_bind_seat);
        CHECK(seats[i].global);
    }
    int pair[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) == 0);
    struct wl_client *client = wl_client_create(server, pair[1]);
    CHECK(client);
    client_alive = true;
    client_death.notify = client_destroyed;
    wl_client_add_destroy_listener(client, &client_death);
    struct wl_display *display = wl_display_connect_to_fd(pair[0]);
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    bool saved_track = ptr_fault_tracking;
    ptr_fault_tracking = false;
    CHECK(display && gb_reactor_create(&ptr_reactor, &config, &diagnostic) == 0 &&
          gb_wayland_attach(&ptr_connection, ptr_reactor, 1, display, 65536) == 0);
    ptr_fault_tracking = saved_track;
    CHECK(gb_shell_create(&ptr_shell, ptr_connection) == 0 &&
          gb_shell_pointer_start(ptr_shell, budget) == 0);
    uint64_t end = test_deadline();
    struct gb_output_info info;
    while (!seats[0].cursor || !seats[1].cursor || gb_shell_output(ptr_shell, 0, &info) ||
           !info.ready) {
        CHECK(test_now() < end);
        ptr_turn();
    }
    CHECK(gb_shell_require(ptr_shell, GB_SHELL_SOFTWARE | GB_SHELL_POINTER) == 0);
    struct gb_surface_config settings = {.color_policy = GB_COLOR_COMPOSITOR_DEFAULT,
                                         .height = 31,
                                         .preferred_width = 641,
                                         .preferred_height = 31,
                                         .anchors = 13,
                                         .layer = 2,
                                         .exclusive_zone = 31,
                                         .accepts_input = true,
                                         .namespace = "gaybar-test"};
    for (unsigned i = 0; i < 2; ++i) {
        CHECK(gb_surface_create(&ptr_surfaces[i], ptr_shell, info.identity, &settings) == 0);
        while (!ptr_status(i).configured) {
            CHECK(test_now() < end);
            ptr_turn();
        }
    }
    int fd = memfd_create("pointer-test", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    CHECK(fd >= 0 && ftruncate(fd, 2 * 1024 * 1024) == 0 &&
          fcntl(fd, F_ADD_SEALS, F_SEAL_GROW | F_SEAL_SHRINK) == 0 &&
          gb_shm_pool_create(&ptr_pool, ptr_shell, fd) == 0);
    void *pixels = mmap(nullptr, 2 * 1024 * 1024, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(pixels != MAP_FAILED);
    for (unsigned i = 0; i < 2; ++i) {
        size_t offset = (size_t)i * 1024 * 1024;
        *(uint32_t *)((uint8_t *)pixels + offset) = 0xff203040;
        struct gb_frame g = ptr_status(i).geometry;
        CHECK(gb_surface_buffer_create(&ptr_buffers[i], ptr_surfaces[i], ptr_pool, offset,
                                       g.pixel_width, g.pixel_height, g.pixel_width * 4) == 0);
        captures[i].surface = ptr_surfaces[i];
        models[i].content = 1;
        commit_model(i, &models[i]);
        struct gb_pointer_source source = {.owner = &captures[i], .capture = capture};
        CHECK(gb_surface_pointer_source(ptr_surfaces[i], &source) == 0);
    }
    CHECK(munmap(pixels, 2 * 1024 * 1024) == 0 && close(fd) == 0);
}
static struct gb_pointer_frame *ptr_next_frame(void)
{
    struct gb_pointer_frame *frame = nullptr;
    uint64_t end = test_deadline();
    int result;
    while (!(result = gb_shell_pointer_next(ptr_shell, &frame))) {
        CHECK(test_now() < end);
        ptr_turn();
    }
    CHECK(result == 1 && frame && gb_shell_pointer_owns_frame(ptr_shell, frame));
    return frame;
}
static void unexpected_activation(void *owner, int error, const char *token)
{
    (void)owner;
    (void)error;
    (void)token;
    CHECK(false);
}
static unsigned ptr_items(struct gb_pointer_frame *frame, struct gb_pointer_item *out,
                          unsigned capacity)
{
    struct gb_pointer_cursor cursor;
    gb_pointer_frame_begin(&cursor);
    unsigned count = 0;
    struct gb_pointer_item item;
    int result;
    while ((result = gb_pointer_frame_next(frame, &cursor, &item)) == 1) {
        CHECK(count < capacity);
        out[count++] = item;
    }
    CHECK(!result && count == gb_pointer_frame_info(frame).events);
    return count;
}
static void ptr_teardown(void)
{
    CHECK(gb_shell_stop(ptr_shell) == 0);
    uint64_t end = test_deadline();
    for (unsigned i = 0; i < 2; ++i) {
        while (ptr_surfaces[i]) {
            CHECK(test_now() < end);
            ptr_turn();
            if (ptr_buffers[i]) {
                int result = gb_surface_buffer_destroy(&ptr_buffers[i]);
                CHECK(result == 0 || result == -EBUSY);
            }
            if (!ptr_buffers[i]) {
                int result = gb_surface_destroy(&ptr_surfaces[i]);
                CHECK(result == 0 || result == -EBUSY);
            }
        }
    }
    CHECK(gb_shm_pool_destroy(&ptr_pool) == 0);
    while (gb_shell_destroy(&ptr_shell) == -EBUSY) {
        CHECK(test_now() < end);
        ptr_turn();
    }
    bool saved_track = ptr_fault_tracking;
    ptr_fault_tracking = false;
    CHECK(!ptr_shell && gb_wayland_stop(ptr_connection) == 0);
    while (gb_wayland_destroy(&ptr_connection) == -EBUSY) {
        CHECK(test_now() < end);
        struct gb_io_event events[16];
        size_t count;
        CHECK(gb_reactor_poll(ptr_reactor, events, 16, end, &count) == 0);
        for (size_t i = 0; i < count; ++i)
            CHECK(gb_event_dispatch(&events[i]) == 0);
    }
    CHECK(!ptr_connection && gb_reactor_destroy(&ptr_reactor) == 0);
    wl_display_destroy_clients(server);
    wl_protocol_logger_destroy(ptr_logger);
    wl_display_destroy(server);
    ptr_fault_tracking = saved_track;
}
static void test_glass_pointer_ownership(int arg)
{
    (void)arg;
    w2_mock_actions_enabled = true;
    ptr_setup(1024 * 1024);
    struct gb_input *input = nullptr;
    struct glass_point_log seen = {};
    struct gb_input_snapshot *none = nullptr;
    struct gb_pointer_source source = {.owner = &none, .capture = gb_input_capture};
    CHECK(!gb_surface_pointer_source(ptr_surfaces[0], &source));
    CHECK(!gb_input_create(&input, ptr_shell, (struct gb_dashboard *)&seen, 1 << 20, 1 << 22));
    gb_input_pointer_positions(input, glass_point_observe, &seen);
    uint64_t end = test_deadline();
    uint64_t devices[2] = {};
    for (unsigned step = 0; step < 6; ++step) {
        unsigned seat = (step == 1 || step == 3) ? 1 : 0;
        struct wl_resource *p = seats[seat].pointer;
        unsigned before = seen.count;
        if (step < 2) {
            wl_pointer_send_enter(p, 11 + step, views[0].resource, (step ? 24 : 87) * 256,
                                  12 * 256);
            wl_pointer_send_button(p, 20 + step, step, 0x110, WL_POINTER_BUTTON_STATE_PRESSED);
        } else if (step == 2 || step == 4) {
            wl_pointer_send_motion(p, step, (step == 2 ? 127 : 129) * 256, 12 * 256);
        } else {
            wl_pointer_send_button(p, 30 + step, step, 0x110, WL_POINTER_BUTTON_STATE_RELEASED);
        }
        wl_pointer_send_frame(p);
        while (seen.count == before) {
            CHECK(test_now() < end);
            ptr_turn();
            CHECK(pump_input(input) >= 0);
        }
        CHECK(seen.inside);
        if (step < 2) {
            devices[step] = seen.position.device;
            CHECK(seen.position.primary);
        } else if (step == 2) {
            CHECK(devices[0] != devices[1] && seen.position.device == devices[1] &&
                  seen.position.primary && seen.position.x == 24 * 256);
        } else {
            CHECK(!seen.position.primary);
            if (step == 4)
                CHECK(seen.position.device == devices[0] && seen.position.x == 129 * 256);
        }
    }
    gb_input_stop(input);
    while (!gb_input_closed(input))
        CHECK(pump_input(input) >= 0);
    CHECK(!gb_input_destroy(&input));
    ptr_teardown();
}

static void ptr_healthy(void)
{
    ptr_setup(1024 * 1024);
    struct gb_seat_info catalog[2];
    uint32_t count;
    CHECK(gb_shell_seats(ptr_shell, catalog, 1, &count) == -ENOSPC && count == 2);
    CHECK(gb_shell_seats(ptr_shell, catalog, 2, &count) == 0 && catalog[0].device &&
          catalog[1].device && catalog[0].identity != catalog[1].identity &&
          catalog[0].device != catalog[1].device);
    uint64_t revision = gb_shell_seat_revision(ptr_shell);
    struct wl_resource *p = seats[0].pointer;
    wl_pointer_send_enter(p, 0, views[0].resource, -129, 257);
    wl_pointer_send_motion(p, UINT32_MAX, 1, 2);
    wl_pointer_send_motion(p, 0, 3, 4);
    wl_pointer_send_button(p, 7, 0, 0x110, WL_POINTER_BUTTON_STATE_PRESSED);
    uint64_t end = test_deadline();
    while (captures[0].calls < 4) {
        CHECK(test_now() < end);
        ptr_turn();
    }
    struct gb_pointer_frame *empty = nullptr;
    CHECK(!gb_shell_pointer_next(ptr_shell, &empty) && !empty && models[0].references == 1);
    models[2].content = 2;
    commit_model(0, &models[2]);
    wl_pointer_send_motion(p, 1, 9, 10);
    wl_pointer_send_button(p, 8, 1, 0x110, WL_POINTER_BUTTON_STATE_RELEASED);
    wl_pointer_send_axis_value120(p, WL_POINTER_AXIS_VERTICAL_SCROLL, 30);
    wl_pointer_send_axis_relative_direction(p, WL_POINTER_AXIS_VERTICAL_SCROLL,
                                            WL_POINTER_AXIS_RELATIVE_DIRECTION_INVERTED);
    wl_pointer_send_axis(p, 2, WL_POINTER_AXIS_VERTICAL_SCROLL, -513);
    wl_pointer_send_axis_stop(p, 3, WL_POINTER_AXIS_VERTICAL_SCROLL);
    wl_pointer_send_axis_source(p, WL_POINTER_AXIS_SOURCE_WHEEL);
    wl_pointer_send_frame(p);
    struct gb_pointer_frame *old = ptr_next_frame();
    struct gb_pointer_item event[16];
    CHECK(ptr_items(old, event, 16) == 8);
    struct gb_button_activation *request = nullptr;
    CHECK(gb_shell_button_activation(ptr_shell, old, event[0].origin_index, event[1].event_index,
                                     unexpected_activation, nullptr, &request) == -EINVAL &&
          !request);
    /* Both origins are genuine, on the same seat, device, surface and focus.
     * Only the later origin owns the release record. */
    CHECK(gb_shell_button_activation(ptr_shell, old, event[0].origin_index, event[4].event_index,
                                     unexpected_activation, nullptr, &request) == -EINVAL &&
          !request);
    CHECK(gb_shell_button_activation(ptr_shell, old, event[4].origin_index, event[2].event_index,
                                     unexpected_activation, nullptr, &request) == -EINVAL &&
          !request);
    CHECK(!gb_shell_button_activation(ptr_shell, old, event[4].origin_index, event[4].event_index,
                                      unexpected_activation, nullptr, &request) &&
          request);
    gb_button_activation_cancel(&request);
    CHECK(!request);
    CHECK(gb_shell_progress(ptr_shell, 32) > 0);
    struct gb_pointer_frame_info info = gb_pointer_frame_info(old);
    CHECK(info.origins == 2 && info.axis_source == WL_POINTER_AXIS_SOURCE_WHEEL &&
          info.received_ns <= info.completed_ns && models[0].references == 1 &&
          models[2].references == 1);
    CHECK(event[0].event->kind == GB_POINTER_ENTER && event[0].event->serial == 0 &&
          event[0].event->x == -129 && event[0].event->y == 257);
    CHECK(event[1].event->kind == GB_POINTER_MOTION && event[1].event->time_ms == 0 &&
          event[1].event->x == 3 && event[2].event->x == 3 && event[2].event->value == 1);
    CHECK(event[3].event->kind == GB_POINTER_MOTION && event[3].event->x == 9 &&
          event[4].event->kind == GB_POINTER_BUTTON && !event[4].event->value);
    CHECK(event[0].origin->snapshot.owner == &models[0] &&
          event[3].origin->snapshot.owner == &models[2] &&
          event[0].origin->focus == event[3].origin->focus &&
          event[0].origin->surface == gb_surface_identity(ptr_surfaces[0]));
    CHECK(event[5].event->kind == GB_POINTER_VALUE120 && event[5].event->value == 30 &&
          event[6].event->kind == GB_POINTER_AXIS && event[6].event->value == -513 &&
          event[6].event->direction == WL_POINTER_AXIS_RELATIVE_DIRECTION_INVERTED &&
          event[7].event->kind == GB_POINTER_AXIS_STOP);
    CHECK(gb_shell_pointer_cursor(ptr_shell, old, event[0].origin_index, 4) == 0);
    struct gb_wayland_stats credit;
    CHECK(gb_wayland_get_stats(ptr_connection, &credit) == 0 &&
          gb_wayland_reserve_output(ptr_connection, credit.output_credit) == 0);
    unsigned shapes = seats[0].shapes;
    CHECK(gb_shell_progress(ptr_shell, 32) == 0 && seats[0].shapes == shapes);
    while (seats[0].shape != 4) {
        CHECK(test_now() < end);
        ptr_turn();
    }
    CHECK(seats[0].serial == 0);
    wl_pointer_send_leave(p, 9, views[0].resource);
    wl_pointer_send_enter(p, 0, views[0].resource, 20, 30);
    wl_pointer_send_frame(p);
    struct gb_pointer_frame *current = ptr_next_frame();
    CHECK(ptr_items(current, event, 16) == 2 && event[0].origin->focus != event[1].origin->focus);
    CHECK(gb_shell_pointer_cursor(ptr_shell, old, 0, 4) == -ESTALE &&
          gb_shell_pointer_cursor(ptr_shell, current, event[0].origin_index, 4) == -ESTALE &&
          gb_shell_pointer_cursor(ptr_shell, current, event[1].origin_index, 4) == 0);
    gb_pointer_frame_release(current);
    wl_pointer_send_enter(seats[1].pointer, 0, views[1].resource, 12, 13);
    wl_pointer_send_frame(seats[1].pointer);
    current = ptr_next_frame();
    CHECK(gb_pointer_frame_info(current).seat != info.seat && ptr_items(current, event, 16) == 1 &&
          gb_shell_pointer_cursor(ptr_shell, current, event[0].origin_index, 9) == 0);
    gb_pointer_frame_release(current);
    wl_pointer_send_warp(p, INT32_MIN, INT32_MAX);
    wl_pointer_send_frame(p);
    current = ptr_next_frame();
    CHECK(ptr_items(current, event, 16) == 1 && event[0].event->kind == GB_POINTER_WARP &&
          event[0].event->x == INT32_MIN && event[0].event->y == INT32_MAX);
    gb_pointer_frame_release(current);
    struct gb_pointer_stats before, after;
    CHECK(gb_shell_pointer_stats(ptr_shell, &before) == 0);
    for (unsigned i = 0; i < 64; ++i) {
        wl_pointer_send_motion(p, i, (int32_t)i, -1);
        wl_pointer_send_frame(p);
        current = ptr_next_frame();
        CHECK(ptr_items(current, event, 16) == 1 && event[0].event->x == (int32_t)i);
        gb_pointer_frame_release(current);
    }
    CHECK(gb_shell_pointer_stats(ptr_shell, &after) == 0 &&
          before.frame_allocations == after.frame_allocations &&
          before.buffer_growths == after.buffer_growths);
    /* Many origin changes in a single logical frame exercise both record
     * growth and the separate origin-retirement chain. */
    struct semantic many[128];
    for (unsigned i = 0; i < 128; ++i) {
        many[i] = (struct semantic){.content = models[2].content, .geometry = models[2].geometry};
        captures[0].current = &many[i];
        unsigned calls = captures[0].calls;
        wl_pointer_send_button(p, i, i, 0x110, i & 1);
        while (captures[0].calls == calls) {
            CHECK(test_now() < end);
            ptr_turn();
        }
        CHECK(many[i].references == 1);
    }
    wl_pointer_send_frame(p);
    current = ptr_next_frame();
    CHECK(gb_pointer_frame_info(current).origins == 128);
    struct gb_pointer_cursor cursor;
    gb_pointer_frame_begin(&cursor);
    for (unsigned i = 0; i < 128; ++i) {
        struct gb_pointer_item item;
        CHECK(gb_pointer_frame_next(current, &cursor, &item) == 1 &&
              item.origin->snapshot.owner == &many[i] && item.event->serial == i &&
              item.event->kind == GB_POINTER_BUTTON && item.event->value == (int32_t)(i & 1));
    }
    CHECK(gb_pointer_frame_next(current, &cursor, &event[0]) == 0);
    gb_pointer_frame_release(current);
    captures[0].current = &models[2];
    for (unsigned i = 0; i < 128; ++i)
        CHECK(!many[i].references && many[i].acquisitions == 1 && many[i].releases == 1);
    CHECK(gb_shell_pointer_stats(ptr_shell, &after) == 0 &&
          after.buffer_growths > before.buffer_growths);
    struct gb_shell *other = nullptr;
    CHECK(gb_shell_create(&other, ptr_connection) == 0 && gb_shell_pointer_start(other, 4096) == 0);
    CHECK(!gb_shell_pointer_owns_frame(other, old) &&
          gb_shell_pointer_cursor(other, old, 0, 4) == -EXDEV);
    CHECK(gb_shell_stop(other) == 0 && gb_shell_destroy(&other) == 0 && !other);
    wl_seat_send_capabilities(seats[0].seat, 0);
    wl_seat_send_capabilities(seats[0].seat, WL_SEAT_CAPABILITY_POINTER);
    current = ptr_next_frame();
    CHECK(ptr_items(current, event, 16) == 1 && !event[0].origin &&
          event[0].event->kind == GB_POINTER_CANCEL &&
          gb_pointer_frame_info(current).device == info.device);
    gb_pointer_frame_release(current);
    end = test_deadline();
    while (seats[0].pointers != 2 || !seats[0].cursor) {
        CHECK(test_now() < end);
        ptr_turn();
    }
    CHECK(seats[0].releases == 1 && gb_shell_seat_revision(ptr_shell) > revision);
    p = seats[0].pointer;
    wl_pointer_send_enter(p, 0, views[0].resource, 0, 0);
    wl_pointer_send_frame(p);
    current = ptr_next_frame();
    CHECK(gb_pointer_frame_info(current).device != info.device &&
          gb_pointer_frame_info(current).seat == info.seat);
    uint64_t current_device = gb_pointer_frame_info(current).device;
    /* Removing an advertised but unbound manager must not retire live devices. */
    revision = gb_shell_catalog_revision(ptr_shell);
    struct wl_global *alternate =
        wl_global_create(server, &wp_cursor_shape_manager_v1_interface, 2, nullptr, bind_cursor);
    CHECK(alternate);
    while (gb_shell_catalog_revision(ptr_shell) == revision) {
        CHECK(test_now() < end);
        ptr_turn();
    }
    revision = gb_shell_catalog_revision(ptr_shell);
    wl_global_destroy(alternate);
    while (gb_shell_catalog_revision(ptr_shell) == revision) {
        CHECK(test_now() < end);
        ptr_turn();
    }
    CHECK(gb_shell_pointer_next(ptr_shell, &empty) == 0 &&
          gb_shell_pointer_cursor(ptr_shell, current, 0, 4) == 0);
    wl_global_destroy(cursor_global);
    cursor_global = nullptr;
    for (unsigned i = 0; i < 2; ++i) {
        struct gb_pointer_frame *cancelled = ptr_next_frame();
        CHECK(ptr_items(cancelled, event, 16) == 1 && event[0].event->kind == GB_POINTER_CANCEL);
        gb_pointer_frame_release(cancelled);
    }
    CHECK(gb_shell_pointer_cursor(ptr_shell, current, 0, 4) == -ESTALE);
    cursor_global =
        wl_global_create(server, &wp_cursor_shape_manager_v1_interface, 2, nullptr, bind_cursor);
    CHECK(cursor_global);
    while (seats[0].pointers != 3 || seats[1].pointers != 2 || !seats[0].cursor ||
           !seats[1].cursor) {
        CHECK(test_now() < end);
        ptr_turn();
    }
    gb_pointer_frame_release(current);
    wl_pointer_send_enter(seats[0].pointer, 0, views[0].resource, 1, 2);
    wl_pointer_send_frame(seats[0].pointer);
    current = ptr_next_frame();
    CHECK(gb_pointer_frame_info(current).device != current_device);
    gb_pointer_frame_release(current);
    wl_global_destroy(seats[0].global);
    seats[0].global = nullptr;
    current = ptr_next_frame();
    CHECK(ptr_items(current, event, 16) == 1 && event[0].event->kind == GB_POINTER_CANCEL);
    gb_pointer_frame_release(current);
    seats[2].global = wl_global_create(server, &wl_seat_interface, 11, &seats[2], ptr_bind_seat);
    CHECK(seats[2].global);
    while (!seats[2].cursor || seats[0].seat) {
        CHECK(test_now() < end);
        ptr_turn();
    }
    wl_pointer_send_enter(seats[2].pointer, 0, views[0].resource, 0, 0);
    wl_pointer_send_frame(seats[2].pointer);
    current = ptr_next_frame();
    CHECK(gb_pointer_frame_info(current).seat != info.seat);
    gb_pointer_frame_release(current);
    CHECK(gb_surface_close(ptr_surfaces[0]) == 0);
    /* Queue a late surface argument before its server resource is destroyed. */
    wl_pointer_send_leave(seats[2].pointer, 0, views[0].resource);
    wl_pointer_send_enter(seats[2].pointer, 0, views[1].resource, 5, 6);
    wl_pointer_send_frame(seats[2].pointer);
    current = ptr_next_frame();
    CHECK(ptr_items(current, event, 16) == 1 && event[0].event->kind == GB_POINTER_CANCEL);
    gb_pointer_frame_release(current);
    current = ptr_next_frame();
    CHECK(ptr_items(current, event, 16) == 1 && event[0].event->kind == GB_POINTER_ENTER &&
          event[0].origin->surface == gb_surface_identity(ptr_surfaces[1]));
    gb_pointer_frame_release(current);
    gb_pointer_frame_acquire(old);
    ptr_teardown();
    CHECK(models[0].references == 1 && models[2].references == 1);
    gb_pointer_frame_release(old);
    CHECK(models[0].references == 1);
    CHECK(ptr_items(old, event, 16) == 8 && event[0].origin->snapshot.owner == &models[0]);
    gb_pointer_frame_release(old);
    for (unsigned i = 0; i < 3; ++i)
        CHECK(!models[i].references && models[i].acquisitions == models[i].releases);
}
static void ptr_malformed(unsigned scenario)
{
    ptr_setup(scenario == 7 ? 4096 : 1024 * 1024);
    struct wl_resource *p = seats[0].pointer;
    wl_pointer_send_enter(p, 0, views[0].resource, 1, 2);
    wl_pointer_send_frame(p);
    /* Keep a valid completed group queued before the invalid group. */
    uint64_t end = test_deadline();
    while (!captures[0].calls) {
        CHECK(test_now() < end);
        ptr_turn();
    }
    expected_error = scenario == 7   ? -ENOSPC
                     : scenario == 8 ? -ECANCELED
                     : scenario == 9 ? -EINVAL
                                     : -EPROTO;
    switch (scenario) {
    case 0:
        wl_pointer_send_axis_relative_direction(p, 0, 0);
        break;
    case 1:
        wl_pointer_send_axis_source(p, 0);
        wl_pointer_send_axis_source(p, 0);
        break;
    case 2:
        wl_pointer_send_axis_discrete(p, 0, 1);
        break;
    case 3:
        wl_pointer_send_motion(p, 1, 2, 3);
        wl_pointer_send_warp(p, 4, 5);
        break;
    case 4:
        wl_pointer_send_leave(p, 0, views[1].resource);
        break;
    case 5:
        wl_pointer_send_axis_value120(p, 0, 0);
        break;
    case 6:
        wl_pointer_send_button(p, 0, 0, 65536, 1);
        break;
    case 7:
        for (unsigned i = 0; i < 128; ++i)
            wl_pointer_send_button(p, i, i, 0x110, i & 1);
        break;
    case 8:
    case 10:
        capture_error = scenario == 8 ? -ECANCELED : 1;
        wl_pointer_send_motion(p, 0, 1, 2);
        break;
    case 9:
        incomplete_snapshot = true;
        wl_pointer_send_motion(p, 0, 1, 2);
        break;
    default:
        abort();
    }
    wl_pointer_send_frame(p);
    struct gb_pointer_frame *good = ptr_next_frame();
    struct gb_pointer_item event[2];
    CHECK(ptr_items(good, event, 2) == 1 && event[0].event->kind == GB_POINTER_ENTER);
    struct gb_pointer_frame *none = nullptr;
    int result;
    while (!(result = gb_shell_pointer_next(ptr_shell, &none))) {
        CHECK(test_now() < end);
        ptr_turn();
    }
    CHECK(result == expected_error && !none && models[0].references == 1);
    gb_pointer_frame_release(good);
    CHECK(!models[0].references && models[0].acquisitions == models[0].releases);
    ptr_teardown();
}

/* ---- pointer_fault_test --------------------------------------------------- */
static void ptr_start_faults(void)
{
    server = wl_display_create();
    CHECK(server && wl_display_init_shm(server) == 0);
    CHECK(wl_global_create(server, &wl_compositor_interface, 6, nullptr, bind_compositor) &&
          wl_global_create(server, &zwlr_layer_shell_v1_interface, 5, nullptr, bind_layer) &&
          wl_global_create(server, &wp_viewporter_interface, 1, nullptr, bind_viewporter) &&
          wl_global_create(server, &wp_fractional_scale_manager_v1_interface, 1, nullptr,
                           bind_fractional) &&
          wl_global_create(server, &wp_cursor_shape_manager_v1_interface, 2, nullptr, bind_cursor));
    seats[0].global = wl_global_create(server, &wl_seat_interface, 11, &seats[0], ptr_bind_seat);
    seats[1].global = wl_global_create(server, &wl_seat_interface, 11, &seats[1], ptr_bind_seat);
    CHECK(seats[0].global && seats[1].global);
    int pair[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) == 0);
    CHECK(wl_client_create(server, pair[1]));
    struct wl_display *display = wl_display_connect_to_fd(pair[0]);
    CHECK(display);
    struct gb_ring_config cfg = gb_ring_default_config();
    struct gb_ring_diagnostic diag;
    CHECK(!gb_reactor_create(&ptr_reactor, &cfg, &diag) &&
          !gb_wayland_attach(&ptr_connection, ptr_reactor, 1, display, 65536));
    ptr_fault_tracking = true;
    ptr_live_allocations = 0;
    CHECK(!gb_shell_create(&ptr_shell, ptr_connection));
    uint64_t end = test_deadline();
    for (;;) {
        uint32_t caps = 0;
        bool enumerated = false;
        CHECK(!gb_shell_capabilities(ptr_shell, &caps, &enumerated));
        if (enumerated)
            break;
        CHECK(test_now() < end);
        ptr_turn();
    }

    size_t base_allocs = ptr_live_allocations;
    for (size_t nth = 1; nth <= 3; ++nth) {
        ptr_fault_after = nth;
        ptr_faults = 0;
        CHECK(gb_shell_pointer_start(ptr_shell, 65536) == -ENOMEM);
        CHECK(ptr_faults == 1 && !ptr_fault_after && ptr_live_allocations == base_allocs);
    }

    /* Measure exact 2-seat pointer start footprint on a scratch start, then verify
     * `retained_bytes - 1` triggers partial-seat -ENOSPC rollback cleanly! */
    struct gb_pointer_stats pst = {};
    CHECK(!gb_shell_pointer_start(ptr_shell, 65536) && !gb_shell_pointer_stats(ptr_shell, &pst) &&
          pst.retained_bytes > 0);
    size_t two_seat_bytes = pst.retained_bytes;
    CHECK(!gb_shell_stop(ptr_shell));
    while (gb_shell_destroy(&ptr_shell) == -EBUSY) {
        CHECK(test_now() < end);
        ptr_turn();
    }
    ptr_fault_tracking = false;
    CHECK(!ptr_live_allocations);
    CHECK(!gb_wayland_stop(ptr_connection));
    while (gb_wayland_destroy(&ptr_connection) == -EBUSY) {
        struct gb_io_event ev[16];
        size_t n;
        CHECK(!gb_reactor_poll(ptr_reactor, ev, 16, end, &n));
        for (size_t i = 0; i < n; ++i)
            CHECK(!gb_event_dispatch(&ev[i]));
    }
    CHECK(!gb_reactor_destroy(&ptr_reactor));
    wl_display_destroy_clients(server);
    wl_display_destroy(server);
    server = nullptr;
    seats[0] = (struct seat_fixture){.name = "first"};
    seats[1] = (struct seat_fixture){.name = "second"};

    /* Fresh shell: verify `two_seat_bytes - 1` fails on the 2nd seat with -ENOSPC
     * and zero leaked allocations, then `two_seat_bytes` succeeds cleanly. */
    server = wl_display_create();
    CHECK(server && wl_display_init_shm(server) == 0);
    CHECK(wl_global_create(server, &wl_compositor_interface, 6, nullptr, bind_compositor) &&
          wl_global_create(server, &zwlr_layer_shell_v1_interface, 5, nullptr, bind_layer) &&
          wl_global_create(server, &wp_viewporter_interface, 1, nullptr, bind_viewporter) &&
          wl_global_create(server, &wp_fractional_scale_manager_v1_interface, 1, nullptr,
                           bind_fractional) &&
          wl_global_create(server, &wp_cursor_shape_manager_v1_interface, 2, nullptr, bind_cursor));
    seats[0].global = wl_global_create(server, &wl_seat_interface, 11, &seats[0], ptr_bind_seat);
    seats[1].global = wl_global_create(server, &wl_seat_interface, 11, &seats[1], ptr_bind_seat);
    CHECK(seats[0].global && seats[1].global);
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) == 0 &&
          wl_client_create(server, pair[1]));
    display = wl_display_connect_to_fd(pair[0]);
    CHECK(display && !gb_reactor_create(&ptr_reactor, &cfg, &diag) &&
          !gb_wayland_attach(&ptr_connection, ptr_reactor, 1, display, 65536));
    ptr_fault_tracking = true;
    ptr_live_allocations = 0;
    CHECK(!gb_shell_create(&ptr_shell, ptr_connection));
    end = test_deadline();
    for (;;) {
        uint32_t caps = 0;
        bool enumerated = false;
        CHECK(!gb_shell_capabilities(ptr_shell, &caps, &enumerated));
        if (enumerated)
            break;
        CHECK(test_now() < end);
        ptr_turn();
    }
    base_allocs = ptr_live_allocations;
    CHECK(gb_shell_pointer_start(ptr_shell, two_seat_bytes - 1) == -ENOSPC &&
          ptr_live_allocations == base_allocs);
    CHECK(gb_shell_pointer_start(ptr_shell, 65536) == 0 && ptr_live_allocations > base_allocs);
    CHECK(!gb_shell_stop(ptr_shell));
    while (gb_shell_destroy(&ptr_shell) == -EBUSY) {
        CHECK(test_now() < end);
        ptr_turn();
    }
    ptr_fault_tracking = false;
    CHECK(!ptr_live_allocations);
    CHECK(!gb_wayland_stop(ptr_connection));
    while (gb_wayland_destroy(&ptr_connection) == -EBUSY) {
        struct gb_io_event ev[16];
        size_t n;
        CHECK(!gb_reactor_poll(ptr_reactor, ev, 16, end, &n));
        for (size_t i = 0; i < n; ++i)
            CHECK(!gb_event_dispatch(&ev[i]));
    }
    CHECK(!gb_reactor_destroy(&ptr_reactor));
    wl_display_destroy_clients(server);
    wl_display_destroy(server);
}

static void ptr_input_fault(size_t nth)
{
    ptr_fault_tracking = true;
    ptr_live_allocations = 0;
    ptr_setup(1024 * 1024);
    wl_pointer_send_enter(seats[1].pointer, 0, views[1].resource, 1, 2);
    wl_pointer_send_frame(seats[1].pointer);
    struct gb_pointer_frame *good = ptr_next_frame();
    ptr_fault_after = nth;
    ptr_faults = 0;
    expected_error = -ENOMEM;
    struct wl_resource *p = seats[0].pointer;
    wl_pointer_send_enter(p, 0, views[0].resource, 1, 2);
    for (unsigned i = 0; i < 64; ++i)
        wl_pointer_send_button(p, i, i, 0x110, i & 1);
    wl_pointer_send_frame(p);
    struct gb_pointer_frame *none = nullptr;
    uint64_t end = test_deadline();
    int result;
    while (!(result = gb_shell_pointer_next(ptr_shell, &none))) {
        CHECK(test_now() < end);
        ptr_turn();
    }
    CHECK(result == -ENOMEM && !none && ptr_faults == 1 && !ptr_fault_after);
    CHECK(!models[0].references && models[0].acquisitions == models[0].releases);
    struct gb_pointer_item event[1];
    CHECK(ptr_items(good, event, 1) == 1 && event[0].origin->snapshot.owner == &models[1]);
    ptr_teardown();
    CHECK(models[1].references == 1 && ptr_live_allocations);
    gb_pointer_frame_release(good);
    CHECK(!models[1].references && !ptr_live_allocations);
    ptr_fault_tracking = false;
}

static void ptr_proxy_fault(bool cursor)
{
    ptr_fault_tracking = true;
    ptr_live_allocations = 0;
    ptr_setup(1024 * 1024);
    expected_error = -ENOMEM;
    ptr_fail_cursor_proxy = cursor;
    ptr_fail_pointer_proxy = !cursor;
    wl_seat_send_capabilities(seats[0].seat, 0);
    wl_seat_send_capabilities(seats[0].seat, WL_SEAT_CAPABILITY_POINTER);
    struct gb_pointer_frame *cancelled = ptr_next_frame();
    struct gb_pointer_item event[1];
    CHECK(ptr_items(cancelled, event, 1) == 1 && event[0].event->kind == GB_POINTER_CANCEL);
    gb_pointer_frame_release(cancelled);
    struct gb_pointer_frame *none = nullptr;
    uint64_t end = test_deadline();
    int result;
    while (!(result = gb_shell_pointer_next(ptr_shell, &none))) {
        CHECK(test_now() < end);
        ptr_turn();
    }
    CHECK(result == -ENOMEM && !none && !ptr_fail_pointer_proxy && !ptr_fail_cursor_proxy);
    if (cursor) {
        while (seats[0].pointers != 2) {
            CHECK(test_now() < end);
            ptr_turn();
        }
        unsigned calls = captures[0].calls;
        wl_pointer_send_enter(seats[0].pointer, 0, views[0].resource, 1, 2);
        wl_pointer_send_frame(seats[0].pointer);
        for (unsigned i = 0; i < 4; ++i)
            ptr_turn();
        CHECK(captures[0].calls == calls && gb_shell_pointer_next(ptr_shell, &none) == -ENOMEM);
    }
    ptr_teardown();
    CHECK(!ptr_live_allocations);
    ptr_fault_tracking = false;
}

static int ptr_hint_capture(void *o, uint64_t c, uint64_t g, struct gb_pointer_snapshot *s)
{
    (void)o;
    (void)c;
    (void)g;
    *s = (struct gb_pointer_snapshot){};
    return 0;
}

static void ptr_screen_hints(void)
{
    /* Exercise all 5 screen_hints button_coordinate cases end-to-end over Wayland
     * (logical top-left, logical bottom-right, logical centered, rotated 90 physical
     * fallback at scale 2, and INT32_MAX / INT32_MIN saturation). */
    w2_mock_actions_enabled = false;
    static unsigned dummy_snap;
    struct gb_pointer_source src = {
        .owner = &dummy_snap,
        .capture = ptr_hint_capture,
    };

    struct {
        uint32_t anchors;
        int32_t margins[4];
        bool physical_only;
        int32_t ox, oy, mw, mh, transform, scale;
        wl_fixed_t fx, fy;
        int32_t ex, ey;
    } cases[] = {
        {4u | 1u, {8, 15, -2, 6}, false, 0, 0, 0, 0, 0, 1, -1, 255, -314, 51},
        {8u | 2u, {8, 15, -2, 6}, false, 0, 0, 0, 0, 0, 1, 256, 0, -173, 515},
        {12u, {8, 15, -2, 6}, false, 0, 0, 0, 0, 0, 1, 255, 0, -244, 278},
        {8u | 2u,
         {8, 15, -2, 6},
         true,
         500,
         -100,
         2001,
         1001,
         WL_OUTPUT_TRANSFORM_90,
         2,
         0,
         0,
         346,
         872},
        {4u | 1u,
         {-100, 15, -2, 6},
         true,
         INT32_MAX,
         INT32_MIN,
         2001,
         1001,
         WL_OUTPUT_TRANSFORM_NORMAL,
         2,
         INT32_MAX,
         INT32_MIN,
         INT32_MAX,
         INT32_MIN},
    };

    for (unsigned pass = 0; pass < 2; ++pass) {
        omit_xdg_output_mgr = (pass == 1);
        struct client_harness h = {};
        harness_start(&h);
        W.configure_w = 640;
        W.configure_h = 31;
        uint64_t end = test_deadline();
        struct gb_output_info oi = {};
        if (pass == 0) {
            gb_shell_request_output_layout(h.shell);
            while (!W.xdg_output) {
                CHECK(test_now() < end);
                harness_pump(&h, 1'000'000);
            }
            zxdg_output_v1_send_logical_position(W.xdg_output, -319, 43);
            zxdg_output_v1_send_logical_size(W.xdg_output, 800, 501);
            wl_output_send_done(W.output);
            while (gb_shell_output(h.shell, 0, &oi) == 0 &&
                   (!oi.logical_position || oi.logical_width != 800 || oi.logical_height != 501)) {
                CHECK(test_now() < end);
                harness_pump(&h, 1'000'000);
            }
        } else {
            CHECK(gb_shell_output(h.shell, 0, &oi) == 0 && !oi.logical_position &&
                  !oi.logical_size);
        }
        CHECK(!gb_shell_pointer_start(h.shell, 1 << 20));
        while (!W.pointer) {
            CHECK(test_now() < end);
            harness_pump(&h, 1'000'000);
        }

        for (unsigned i = 0; i < sizeof(cases) / sizeof(*cases); ++i) {
            if (cases[i].physical_only != (pass == 1))
                continue;
            if (pass == 1) {
                wl_output_send_geometry(W.output, cases[i].ox, cases[i].oy, 600, 340,
                                        WL_OUTPUT_SUBPIXEL_UNKNOWN, "m", "d", cases[i].transform);
                wl_output_send_mode(W.output, WL_OUTPUT_MODE_CURRENT, cases[i].mw, cases[i].mh,
                                    60000);
                wl_output_send_scale(W.output, cases[i].scale);
                wl_output_send_done(W.output);
                uint64_t prev_rev = oi.revision;
                while (gb_shell_output(h.shell, 0, &oi) == 0 && oi.revision == prev_rev) {
                    CHECK(test_now() < end);
                    harness_pump(&h, 1'000'000);
                }
            }
            struct gb_surface_config scfg = {
                .width = 640,
                .height = 31,
                .preferred_width = 640,
                .preferred_height = 31,
                .anchors = cases[i].anchors,
                .layer = 2,
                .margin_top = cases[i].margins[0],
                .margin_right = cases[i].margins[1],
                .margin_bottom = cases[i].margins[2],
                .margin_left = cases[i].margins[3],
                .namespace = "gaybar-test",
                .accepts_input = true,
                .screen_hints = true,
                .color_policy = GB_COLOR_COMPOSITOR_DEFAULT,
            };
            struct gb_surface *surf = nullptr;
            unsigned idx = W.surface_count;
            CHECK(!gb_surface_create(&surf, h.shell, oi.identity, &scfg));
            CHECK(!gb_surface_pointer_source(surf, &src));
            struct gb_surface_status sst = {};
            while (!gb_surface_get_status(surf, &sst) && !sst.configured) {
                CHECK(test_now() < end);
                harness_pump(&h, 1'000'000);
            }
            struct gb_surface_buffer *buf = commit_solid_frame(&h, surf, 256 * 1024);
            wl_pointer_send_enter(W.pointer, 10 + i * 4, W.surfaces[idx].res, cases[i].fx,
                                  cases[i].fy);
            wl_pointer_send_button(W.pointer, 11 + i * 4, 1, BTN_LEFT,
                                   WL_POINTER_BUTTON_STATE_PRESSED);
            wl_pointer_send_button(W.pointer, 12 + i * 4, 2, BTN_LEFT,
                                   WL_POINTER_BUTTON_STATE_RELEASED);
            wl_pointer_send_leave(W.pointer, 13 + i * 4, W.surfaces[idx].res);
            wl_pointer_send_frame(W.pointer);
            struct gb_pointer_frame *pf = nullptr;
            int pr = 0;
            while (!(pr = gb_shell_pointer_next(h.shell, &pf))) {
                CHECK(test_now() < end);
                harness_pump(&h, 1'000'000);
            }
            CHECK(pr == 1 && pf != nullptr);
            struct gb_pointer_cursor cur = {};
            gb_pointer_frame_begin(&cur);
            struct gb_pointer_item item = {};
            bool checked_btn = false;
            while (gb_pointer_frame_next(pf, &cur, &item) == 1) {
                if (item.event->kind == GB_POINTER_BUTTON && item.event->value == 1) {
                    CHECK(item.screen_position && item.screen_x == cases[i].ex &&
                          item.screen_y == cases[i].ey);
                    checked_btn = true;
                }
            }
            CHECK(checked_btn);
            gb_pointer_frame_release(pf);
            CHECK(!gb_surface_pointer_source(surf, nullptr));
            CHECK(!gb_surface_buffer_destroy(&buf));
            CHECK(!gb_surface_close(surf));
            while (gb_surface_destroy(&surf) == -EBUSY) {
                CHECK(test_now() < end);
                harness_pump(&h, 1'000'000);
            }
        }
        harness_stop(&h);
    }
    omit_xdg_output_mgr = false;
}

/* ---- Parallel Forked Subsuite Orchestrator -------------------------------- */
struct suite_task {
    const char *name;
    void (*fn)(int arg);
    int arg;
};

static void task_wayland(int arg)
{
    (void)arg;
    run_wayland_test();
}
static void task_wayland_arg(int arg)
{
    (void)arg;
    run_wayland_argument_test();
}
static void task_wayland_fault(int arg)
{
    (void)arg;
    run_wayland_fault_test();
}
static void task_keyboard_service(int arg)
{
    (void)arg;
    run_keyboard_service_test();
}
static void task_surface(int arg)
{
    static const char *const modes[] = {
        nullptr,           "--gpu",
        "--gpu-live",      "--gpu-loss-release",
        "--gpu-loss-both", "--gpu-loss-retry",
        "--color",         "--regions",
    };
    run_surface_mode(modes[arg]);
}
static void task_pointer(int arg)
{
    if (arg == 0)
        ptr_healthy();
    else
        ptr_malformed((unsigned)(arg - 1));
}
static void task_pointer_fault(int arg)
{
    if (arg == 0)
        ptr_screen_hints();
    else if (arg == 1)
        ptr_start_faults();
    else if (arg <= 4)
        ptr_input_fault((size_t)(arg - 1));
    else
        ptr_proxy_fault(arg == 6);
}
static void task_wave2(int arg)
{
    w2_mock_actions_enabled = (arg != 3);
    switch (arg) {
    case 0:
        test_subpixel_transforms();
        break;
    case 1:
        test_layer_autohide_and_presentation();
        break;
    case 2:
        test_input_devices_drag_resize_and_clipboard();
        break;
    case 3:
        test_seat_scope_and_gwp1();
        break;
    case 4:
        test_wave3_color_auto_xdg_output_and_scroll();
        break;
    case 5:
        test_dmabuf_v5_feedback();
        break;
    case 6:
        test_wave5_conditional_actions_and_popup_lifecycle();
        break;
    case 7:
        test_wave6_popup_resize_hover_state_and_ready_when();
        break;
    case 8:
        test_wave8_ui_scale_hidpi_surface_popup_and_input();
        break;
    case 9:
        test_wave9_sp120_regions_opaque_and_atomic_commit();
        break;
    case 10:
        test_wave10_gsp2_patch_semantics_and_sp120_popup_anchors();
        break;
    case 11:
        test_glass_backdrop_recovery();
        test_glass_feedback();
        test_glass_cluster_identity();
        test_wave11_liquid_glass_merged_blur_region_and_placement();
        break;
    default:
        abort();
    }
}

int main(int argc, char **argv)
{
    if (argc == 3)
        return keyboard_cost(argv[1], argv[2]);
    CHECK(argc == 1);

    /* Pure in-process deterministic unit checks */
    run_output_test();
    run_reload_values_test();
    run_configure_wait_test();
    run_composition_test();

    /* Isolated Wayland / io_uring / fault-injection subsuites */
    struct suite_task tasks[64];
    size_t ntasks = 0;
    tasks[ntasks++] = (struct suite_task){"glass_pointer_owner", test_glass_pointer_ownership, 0};
    tasks[ntasks++] = (struct suite_task){"wayland_test", task_wayland, 0};
    tasks[ntasks++] = (struct suite_task){"wayland_argument_test", task_wayland_arg, 0};
    tasks[ntasks++] = (struct suite_task){"wayland_fault_test", task_wayland_fault, 0};
    tasks[ntasks++] = (struct suite_task){"keyboard_service_test", task_keyboard_service, 0};
    for (int i = 0; i < 8; ++i)
        tasks[ntasks++] = (struct suite_task){"surface_test", task_surface, i};
    for (int i = 0; i < 12; ++i)
        tasks[ntasks++] = (struct suite_task){"pointer_test", task_pointer, i};
    for (int i = 0; i < 7; ++i)
        tasks[ntasks++] = (struct suite_task){"pointer_fault_test", task_pointer_fault, i};
    for (int i = 0; i < 12; ++i)
        tasks[ntasks++] = (struct suite_task){"shell_wave2_test", task_wave2, i};

    enum { MAX_JOBS = 8 };
    pid_t pids[64] = {};
    size_t active = 0, next = 0;
    while (next < ntasks || active > 0) {
        while (next < ntasks && active < MAX_JOBS) {
            fflush(stdout);
            fflush(stderr);
            pid_t child = fork();
            CHECK(child >= 0);
            if (!child) {
                tasks[next].fn(tasks[next].arg);
                exit(0);
            }
            pids[next++] = child;
            ++active;
        }
        int st = 0;
        pid_t done = waitpid(-1, &st, 0);
        CHECK(done > 0);
        --active;
        size_t idx = SIZE_MAX;
        for (size_t i = 0; i < next; ++i)
            if (pids[i] == done) {
                idx = i;
                break;
            }
        if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
            fprintf(stderr, "wayland_input_suite_test: subsuite %s[%d] failed (status=%d)\n",
                    idx < ntasks ? tasks[idx].name : "?", idx < ntasks ? tasks[idx].arg : -1, st);
            CHECK(false);
        }
    }
    puts("wayland_input_suite_test: all 12 consolidated Wayland/input/shell suites passed");
    return 0;
}
