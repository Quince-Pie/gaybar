#include "run.h"
#include "cli/diag.h"
#include "config/load.h"
#include "configuration.h"
#include "dashboard.h"
#include "preview.h"
#include "system/paths.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static size_t clamp_size_u64(uint64_t val, size_t fallback)
{
    if (!val)
        return fallback;
    return val > SIZE_MAX ? SIZE_MAX : (size_t)val;
}

int gb_run(const struct gb_run_options *options)
{
    if (!options || !options->path || !*options->path)
        return -EINVAL;
    const char *shown =
        (options->display_path && *options->display_path) ? options->display_path : options->path;
    struct gb_declarations *d = nullptr;
    struct gb_configuration_options config = {.path = options->path,
                                              .display_path = shown,
                                              .timeout_ns = 5'000'000'000,
                                              .budget = 1 << 28,
                                              .input_limit = 1 << 24,
                                              .builtin_default = options->builtin_default};
    struct gb_config_origin origin = {};
    int r = gb_config_origin_open(&origin, options->path);
    if (r < 0) {
        gb_diag_error("cannot open configuration file '%s': %s (%d)", shown,
                      r >= -4095 ? strerror(-r) : "path error", r);
        return r;
    }
    r = gb_load_configuration_at(&config, &origin, &d);
    if (r) {
        gb_config_origin_close(&origin);
        return r;
    }

    const struct gb_decl_runtime *rt = gb_declarations_runtime(d);
    enum gb_runtime_renderer effective_mode = rt->renderer;
    if (options->requested == GB_RUN_SOFTWARE)
        effective_mode = GB_RENDERER_SOFTWARE_SDR;
    else if (options->requested == GB_RUN_GRAPHITE)
        effective_mode = GB_RENDERER_GRAPHITE_VULKAN;
    else if (options->requested == GB_RUN_AUTO)
        effective_mode = GB_RENDERER_AUTO;

    uint64_t arena_bytes = options->explicit_arena
                               ? options->arena_bytes
                               : (rt->arena_bytes ? rt->arena_bytes : (UINT64_C(64) << 20));
    uint64_t cache_bytes = options->explicit_cache
                               ? options->cache_bytes
                               : (rt->cache_bytes ? rt->cache_bytes : (UINT64_C(32) << 20));
    uint64_t gpu_bytes = options->explicit_gpu
                             ? options->gpu_bytes
                             : (rt->gpu_bytes ? rt->gpu_bytes : (UINT64_C(64) << 20));
    uint32_t buffers =
        options->explicit_buffers ? options->buffers : (rt->buffers ? rt->buffers : 2u);

    if (options->verbose) {
        if (options->builtin_default) {
            gb_diag_note("no user config found in XDG paths; launching built-in default "
                         "(run 'gaybar init' to customize)");
        } else {
            gb_diag_note("loaded configuration '%s'", shown);
        }
    }

    char *compiler = nullptr, *worker = nullptr, *preparer = nullptr, *bundle = nullptr,
         *resolver = nullptr, *pixels = nullptr;
    int modules = -1;
    r = gb_bundle_path("gaybar-compiler", &compiler);
    if (!r)
        r = gb_bundle_path("gaybar-worker", &worker);
    if (!r)
        r = gb_bundle_path("gaybar-prepare", &preparer);
    if (!r)
        r = gb_bundle_path("gaybar-resolve", &resolver);
    if (!r)
        r = gb_bundle_path("gaybar-pixels", &pixels);
    if (!r)
        r = gb_bundle_path(".", &bundle);
    if (r)
        goto done;
    modules = open(bundle, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (modules < 0) {
        r = -errno;
        goto done;
    }
    struct gb_dashboard_options dashboard = {
        .modules = {.compiler = compiler,
                    .worker = worker,
                    .preparer = preparer,
                    .resolver = resolver,
                    .pixels = pixels,
                    .config_directory = origin.directory,
                    .bundle_directory = modules,
                    .immutable_bundle = gb_bundle_immutable(bundle),
                    .cache_directory = -1,
                    .file_parallelism = 8,
                    .allocation_budget = clamp_size_u64(rt->wasm_bytes, 1u << 28),
                    .service_budget = clamp_size_u64(rt->service_bytes, 1u << 26)},
        .user_cache = true,
        .module_budget = {rt->max_instances ? rt->max_instances : 256u,
                          clamp_size_u64(rt->wasm_bytes, 1u << 28), UINT64_C(4) << 30},
        .registry_bytes = clamp_size_u64(rt->registry_bytes, 1u << 26),
        .view_bytes = clamp_size_u64(rt->view_bytes, 1u << 26),
        .text_bytes = clamp_size_u64(rt->text_bytes, 1u << 26),
        .output_bytes = 1 << 20,
        .starting_limit = rt->starting_limit ? rt->starting_limit : 8u,
        .timeout_ns = 10'000'000'000};
    struct gb_preview_options session = {.output = options->output,
                                         .graphite = effective_mode == GB_RENDERER_GRAPHITE_VULKAN,
                                         .auto_renderer = effective_mode == GB_RENDERER_AUTO,
                                         .switch_renderer = options->requested == GB_RUN_DECLARED ||
                                                            options->requested == GB_RUN_AUTO,
                                         .builtin_default = options->builtin_default,
                                         .verbose = options->verbose,
                                         .gpu_bytes = gpu_bytes,
                                         .duration_ns = options->duration_ns,
                                         .arena_bytes = arena_bytes,
                                         .cache_bytes = cache_bytes,
                                         .buffers = buffers,
                                         .configuration = d,
                                         .dashboard = &dashboard,
                                         .origin = &origin,
                                         .reload = &config,
                                         .bar = options->bar};
    r = gb_preview(&session);
done:
    gb_config_origin_close(&origin);
    if (modules >= 0)
        (void)close(modules);
    free(bundle);
    free(preparer);
    free(resolver);
    free(pixels);
    free(worker);
    free(compiler);
    gb_declarations_destroy(&d);
    return r;
}
