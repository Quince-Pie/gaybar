#include "app/configuration.h"
#include "app/inspect.h"
#include "app/preview.h"
#include "app/run.h"
#include "cli/args.h"
#include "cli/color.h"
#include "cli/completions.h"
#include "cli/diag.h"
#include "cli/help.h"
#include "cli/init.h"
#include "cli/suggest.h"
#include "protocol/configuration.h"
#include "system/paths.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <signal.h>
#include <stdckdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool has_kdl_suffix(const char *path)
{
    const char *ext = path ? strrchr(path, '.') : nullptr;
    return ext && !strcasecmp(ext, ".kdl");
}

static int report_command_failure(const char *cmd_name, const char *fallback_domain, int result)
{
    if (!gb_diag_was_emitted()) {
        fprintf(stderr, "gaybar: %s: %s (%d)\n", cmd_name,
                result >= -4095 ? strerror(-result) : fallback_domain, result);
    }
    return 1;
}

static int resolve_default_config(char **out_owned_path, const char **out_display_path,
                                  bool *out_builtin)
{
    *out_owned_path = nullptr;
    *out_display_path = nullptr;
    *out_builtin = false;
    char *discovered = nullptr;
    int r = gb_xdg_config_discover(&discovered);
    if (r == 0) {
        *out_owned_path = discovered;
        *out_display_path = discovered;
        return 0;
    }
    if (r != -ENOENT) {
        gb_diag_error("invalid XDG configuration candidate: %s (%d)",
                      r >= -4095 ? strerror(-r) : "path error", r);
        gb_diag_tip("ensure ~/.config/gaybar/config.kdl is a readable regular file, or pass "
                    "'-c <FILE>'");
        return r;
    }
    r = gb_builtin_config_path(&discovered);
    if (r < 0) {
        gb_diag_error("cannot materialize built-in default configuration in runtime directory: "
                      "%s (%d)",
                      r >= -4095 ? strerror(-r) : "runtime directory error", r);
        return r;
    }
    *out_owned_path = discovered;
    *out_display_path = "<builtin:default>";
    *out_builtin = true;
    return 0;
}

enum {
    RUN_OPT_CONFIG = 1,
    RUN_OPT_OUTPUT,
    RUN_OPT_BAR,
    RUN_OPT_RENDERER,
    RUN_OPT_GRAPHITE,
    RUN_OPT_SOFTWARE,
    RUN_OPT_DURATION,
    RUN_OPT_SECONDS,
    RUN_OPT_BUFFERS,
    RUN_OPT_ARENA,
    RUN_OPT_GPU,
    RUN_OPT_CACHE,
    RUN_OPT_VERBOSE
};

static bool parse_run_renderer_mode(const char *val, enum gb_run_renderer *out)
{
    if (!strcmp(val, "auto")) {
        *out = GB_RUN_AUTO;
        return true;
    }
    if (!strcmp(val, "graphite-vulkan") || !strcmp(val, "skia-graphite-vulkan") ||
        !strcmp(val, "graphite") || !strcmp(val, "vulkan")) {
        *out = GB_RUN_GRAPHITE;
        return true;
    }
    if (!strcmp(val, "software-sdr") || !strcmp(val, "skia-software-sdr") ||
        !strcmp(val, "software")) {
        *out = GB_RUN_SOFTWARE;
        return true;
    }
    return false;
}

static int dispatch_run(int argc, char **argv, int start_index)
{
    static const struct gb_cli_opt_spec specs[] = {
        {RUN_OPT_CONFIG, 'c', "--config", "<FILE>", true},
        {RUN_OPT_OUTPUT, 'o', "--output", "<NAME>", true},
        {RUN_OPT_BAR, 'b', "--bar", "<NAME>", true},
        {RUN_OPT_RENDERER, 0, "--renderer", "<MODE>", true},
        {RUN_OPT_GRAPHITE, 0, "--graphite-vulkan", nullptr, false},
        {RUN_OPT_SOFTWARE, 0, "--software-sdr", nullptr, false},
        {RUN_OPT_DURATION, 0, "--duration", "<DUR>", true},
        {RUN_OPT_SECONDS, 0, "--seconds", "<N>", true},
        {RUN_OPT_BUFFERS, 0, "--buffers", "<N>", true},
        {RUN_OPT_ARENA, 0, "--arena-bytes", "<SIZE>", true},
        {RUN_OPT_ARENA, 0, "--arena", "<SIZE>", true},
        {RUN_OPT_GPU, 0, "--gpu-bytes", "<SIZE>", true},
        {RUN_OPT_GPU, 0, "--gpu", "<SIZE>", true},
        {RUN_OPT_CACHE, 0, "--cache-bytes", "<SIZE>", true},
        {RUN_OPT_CACHE, 0, "--cache", "<SIZE>", true},
        {RUN_OPT_VERBOSE, 'v', "--verbose", nullptr, false},
    };
    enum gb_cli_cmd help_cmd = start_index == 1 ? GB_CMD_ROOT : GB_CMD_RUN;
    const char *label = start_index == 1 ? "gaybar" : "gaybar run";
    const char *usage_line =
        start_index == 1 ? "gaybar [OPTIONS] [COMMAND]" : "gaybar run [OPTIONS] [FILE]";

    struct gb_cli_cursor cur;
    gb_cli_cursor_init(&cur, argc, argv, start_index, help_cmd, label, usage_line, specs,
                       sizeof(specs) / sizeof(specs[0]));

    struct gb_run_options options = {.requested = GB_RUN_DECLARED,
                                     .arena_bytes = UINT64_C(64) << 20,
                                     .gpu_bytes = UINT64_C(64) << 20,
                                     .cache_bytes = UINT64_C(32) << 20,
                                     .buffers = 2};
    const char *explicit_path = nullptr;

    for (;;) {
        uint16_t id = 0;
        const char *opt = nullptr, *val = nullptr;
        enum gb_cli_step st = gb_cli_next(&cur, &id, &opt, &val);
        if (st == GB_CLI_END)
            break;
        if (st == GB_CLI_ERR)
            return 2;
        if (st == GB_CLI_HELP_SHORT || st == GB_CLI_HELP_LONG) {
            gb_cli_print_help(stdout, help_cmd, st == GB_CLI_HELP_LONG);
            return 0;
        }
        if (st == GB_CLI_VERSION) {
            gb_cli_print_version(stdout);
            return 0;
        }
        if (st == GB_CLI_POS) {
            if (explicit_path) {
                gb_diag_error("unexpected extra argument '%s' for '%s'", val, label);
                return 2;
            }
            if (!*val) {
                gb_diag_error("configuration file path must not be empty");
                return 2;
            }
            explicit_path = val;
            continue;
        }
        uint64_t n = 0;
        switch (id) {
        case RUN_OPT_CONFIG:
            if (!*val) {
                gb_diag_error("option '%s' requires a non-empty file path", opt);
                return 2;
            }
            explicit_path = val;
            break;
        case RUN_OPT_OUTPUT:
            if (!*val) {
                gb_diag_error("option '%s' requires a non-empty Wayland output name", opt);
                return 2;
            }
            options.output = val;
            break;
        case RUN_OPT_BAR:
            if (!*val) {
                gb_diag_error("option '%s' requires a non-empty bar name", opt);
                return 2;
            }
            options.bar = val;
            break;
        case RUN_OPT_RENDERER:
            if (!parse_run_renderer_mode(val, &options.requested)) {
                static const char *const modes[] = {"auto", "graphite-vulkan", "software-sdr"};
                const char *hint = gb_cli_suggest(val, modes, 3);
                gb_diag_error("invalid renderer '%s' for '--renderer' [possible values: auto, "
                              "graphite-vulkan, software-sdr]",
                              val);
                if (hint)
                    gb_diag_tip("did you mean '%s'?", hint);
                return 2;
            }
            break;
        case RUN_OPT_GRAPHITE:
            options.requested = GB_RUN_GRAPHITE;
            break;
        case RUN_OPT_SOFTWARE:
            options.requested = GB_RUN_SOFTWARE;
            break;
        case RUN_OPT_DURATION:
        case RUN_OPT_SECONDS:
            if (!gb_cli_parse_duration_unit(opt, val, UINT64_C(1'000'000'000), true,
                                            &options.duration_ns))
                return 2;
            break;
        case RUN_OPT_BUFFERS:
            if (!gb_cli_parse_u64(opt, val, false, UINT32_MAX, &n))
                return 2;
            options.buffers = (uint32_t)n;
            options.explicit_buffers = true;
            break;
        case RUN_OPT_ARENA:
            if (!gb_cli_parse_bytes(opt, val, false, 1, INT32_MAX, &options.arena_bytes))
                return 2;
            options.explicit_arena = true;
            break;
        case RUN_OPT_GPU:
            if (!gb_cli_parse_bytes(opt, val, false, 1, UINT64_MAX, &options.gpu_bytes))
                return 2;
            options.explicit_gpu = true;
            break;
        case RUN_OPT_CACHE:
            if (!gb_cli_parse_bytes(opt, val, false, 1, SIZE_MAX, &options.cache_bytes))
                return 2;
            options.explicit_cache = true;
            break;
        case RUN_OPT_VERBOSE:
            options.verbose = true;
            break;
        }
    }

    char *owned_path = nullptr;
    if (explicit_path) {
        options.path = explicit_path;
        options.display_path = explicit_path;
    } else {
        int r =
            resolve_default_config(&owned_path, &options.display_path, &options.builtin_default);
        if (r < 0)
            return 1;
        options.path = owned_path;
    }

    int result = gb_run(&options);
    free(owned_path);
    if (result < 0)
        return report_command_failure("run", "native error", result);
    return result;
}

enum {
    CHK_OPT_CONFIG = 1,
    CHK_OPT_OUTPUT,
    CHK_OPT_BAR,
    CHK_OPT_WINNERS,
    CHK_OPT_NO_WINNERS,
    CHK_OPT_PREFLIGHT,
    CHK_OPT_NO_PREFLIGHT,
    CHK_OPT_ALLOW_MISSING,
    CHK_OPT_GPU_BUFFERS,
    CHK_OPT_PRESENT_FRAME,
    CHK_OPT_RENDER_NODE,
    CHK_OPT_SAMPLE_NODE,
    CHK_OPT_DESC,
    CHK_OPT_MAKE,
    CHK_OPT_MODEL,
    CHK_OPT_GPU_BYTES,
    CHK_OPT_BUDGET_BYTES,
    CHK_OPT_INPUT_BYTES,
    CHK_OPT_TIMEOUT_MS,
    CHK_OPT_TIMEOUT
};

static int dispatch_check(int argc, char **argv, const char *invoked_name)
{
    static const struct gb_cli_opt_spec specs[] = {
        {CHK_OPT_CONFIG, 'c', "--config", "<FILE>", true},
        {CHK_OPT_OUTPUT, 'o', "--output", "<NAME>", true},
        {CHK_OPT_BAR, 'b', "--bar", "<NAME>", true},
        {CHK_OPT_WINNERS, 0, "--winners", nullptr, false},
        {CHK_OPT_NO_WINNERS, 0, "--no-winners", nullptr, false},
        {CHK_OPT_PREFLIGHT, 0, "--preflight", nullptr, false},
        {CHK_OPT_NO_PREFLIGHT, 0, "--no-preflight", nullptr, false},
        {CHK_OPT_ALLOW_MISSING, 0, "--allow-missing-files", nullptr, false},
        {CHK_OPT_GPU_BUFFERS, 0, "--gpu-buffers", nullptr, false},
        {CHK_OPT_PRESENT_FRAME, 0, "--present-test-frame", nullptr, false},
        {CHK_OPT_RENDER_NODE, 0, "--render-node", "<PATH>", true},
        {CHK_OPT_SAMPLE_NODE, 0, "--sample-node", "<PATH>", true},
        {CHK_OPT_DESC, 0, "--description", "<TEXT>", true},
        {CHK_OPT_MAKE, 0, "--make", "<TEXT>", true},
        {CHK_OPT_MODEL, 0, "--model", "<TEXT>", true},
        {CHK_OPT_GPU_BYTES, 0, "--gpu-bytes", "<SIZE>", true},
        {CHK_OPT_BUDGET_BYTES, 0, "--budget-bytes", "<SIZE>", true},
        {CHK_OPT_INPUT_BYTES, 0, "--input-bytes", "<SIZE>", true},
        {CHK_OPT_TIMEOUT_MS, 0, "--timeout-ms", "<DUR>", true},
        {CHK_OPT_TIMEOUT, 0, "--timeout", "<DUR>", true},
    };
    struct gb_cli_cursor cur;
    gb_cli_cursor_init(&cur, argc, argv, 2, GB_CMD_CHECK, "gaybar check",
                       "gaybar check [OPTIONS] [FILE]", specs, sizeof(specs) / sizeof(specs[0]));

    struct gb_configuration_options options = {.budget = 1 << 28,
                                               .gpu_bytes = 64 << 20,
                                               .input_limit = 1 << 24,
                                               .timeout_ns = 5'000'000'000,
                                               .bar = GB_BYTES_LITERAL("main")};
    const char *explicit_path = nullptr;
    const char *gpu_dependent_flag = nullptr;

    for (;;) {
        uint16_t id = 0;
        const char *opt = nullptr, *val = nullptr;
        enum gb_cli_step st = gb_cli_next(&cur, &id, &opt, &val);
        if (st == GB_CLI_END)
            break;
        if (st == GB_CLI_ERR)
            return 2;
        if (st == GB_CLI_HELP_SHORT || st == GB_CLI_HELP_LONG) {
            gb_cli_print_help(stdout, GB_CMD_CHECK, st == GB_CLI_HELP_LONG);
            return 0;
        }
        if (st == GB_CLI_POS) {
            if (explicit_path) {
                gb_diag_error("unexpected extra argument '%s' for 'gaybar %s'", val, invoked_name);
                return 2;
            }
            if (!*val) {
                gb_diag_error("configuration file path must not be empty");
                return 2;
            }
            explicit_path = val;
            continue;
        }

        size_t len = val ? strlen(val) : 0;
        if (len > UINT32_MAX) {
            gb_diag_error("value for '%s' is too long", opt);
            return 2;
        }
        struct gb_bytes bytes = {(const uint8_t *)val, (uint32_t)len};
        uint64_t n = 0;

        switch (id) {
        case CHK_OPT_CONFIG:
            if (!len) {
                gb_diag_error("option '%s' requires a non-empty file path", opt);
                return 2;
            }
            explicit_path = val;
            break;
        case CHK_OPT_OUTPUT:
            options.output.name = bytes;
            options.resolve = true;
            break;
        case CHK_OPT_DESC:
            options.output.description = bytes;
            options.resolve = true;
            break;
        case CHK_OPT_MAKE:
            options.output.make = bytes;
            options.resolve = true;
            break;
        case CHK_OPT_MODEL:
            options.output.model = bytes;
            options.resolve = true;
            break;
        case CHK_OPT_BAR:
            options.bar = bytes;
            options.bar_filter = val;
            break;
        case CHK_OPT_WINNERS:
            options.winners = true;
            options.no_winners = false;
            break;
        case CHK_OPT_NO_WINNERS:
            options.no_winners = true;
            options.winners = false;
            break;
        case CHK_OPT_PREFLIGHT:
            options.no_preflight = false;
            break;
        case CHK_OPT_NO_PREFLIGHT:
            options.no_preflight = true;
            break;
        case CHK_OPT_ALLOW_MISSING:
            options.allow_missing_files = true;
            break;
        case CHK_OPT_GPU_BUFFERS:
            options.gpu_buffers = true;
            break;
        case CHK_OPT_PRESENT_FRAME:
            options.present_test_frame = true;
            gpu_dependent_flag = opt;
            break;
        case CHK_OPT_RENDER_NODE:
        case CHK_OPT_SAMPLE_NODE:
            if (!len) {
                gb_diag_error("option '%s' requires a non-empty DRM device path", opt);
                return 2;
            }
            if (id == CHK_OPT_SAMPLE_NODE)
                options.sample_node = val;
            else
                options.render_node = val;
            gpu_dependent_flag = opt;
            break;
        case CHK_OPT_GPU_BYTES:
            if (!gb_cli_parse_bytes(opt, val, false, 1, UINT64_MAX, &options.gpu_bytes))
                return 2;
            gpu_dependent_flag = opt;
            break;
        case CHK_OPT_BUDGET_BYTES:
            if (!gb_cli_parse_bytes(opt, val, false, 1, SIZE_MAX, &n))
                return 2;
            options.budget = (size_t)n;
            break;
        case CHK_OPT_INPUT_BYTES:
            if (!gb_cli_parse_bytes(opt, val, false, 1, UINT32_MAX - 8u, &n))
                return 2;
            options.input_limit = (uint32_t)n;
            break;
        case CHK_OPT_TIMEOUT_MS:
            if (!gb_cli_parse_duration_unit(opt, val, UINT64_C(1'000'000), false,
                                            &options.timeout_ns))
                return 2;
            options.timeout_explicit = true;
            break;
        case CHK_OPT_TIMEOUT:
            if (!gb_cli_parse_duration_unit(opt, val, UINT64_C(1'000'000'000), false,
                                            &options.timeout_ns))
                return 2;
            options.timeout_explicit = true;
            break;
        }
    }

    if (gpu_dependent_flag && !options.gpu_buffers) {
        gb_diag_error("option '%s' requires '--gpu-buffers'", gpu_dependent_flag);
        gb_diag_tip("add '--gpu-buffers' to run live Wayland DMA-BUF & Graphite verification");
        return 2;
    }

    char *owned_path = nullptr;
    if (explicit_path) {
        options.path = explicit_path;
        options.display_path = explicit_path;
    } else {
        int r =
            resolve_default_config(&owned_path, &options.display_path, &options.builtin_default);
        if (r < 0)
            return 1;
        options.path = owned_path;
    }

    int result = gb_check_configuration(&options);
    free(owned_path);
    if (result < 0)
        return report_command_failure(invoked_name, "native error", result);
    return result;
}

enum {
    RLD_OPT_SOCKET = 1,
    RLD_OPT_WAIT,
    RLD_OPT_ASYNC,
    RLD_OPT_JSON,
    RLD_OPT_TIMEOUT,
    RLD_OPT_TIMEOUT_MS
};

static int dispatch_reload(int argc, char **argv)
{
    static const struct gb_cli_opt_spec specs[] = {
        {RLD_OPT_SOCKET, 's', "--socket", "<PATH>", true},
        {RLD_OPT_WAIT, 0, "--wait", nullptr, false},
        {RLD_OPT_ASYNC, 0, "--async", nullptr, false},
        {RLD_OPT_JSON, 'j', "--json", nullptr, false},
        {RLD_OPT_TIMEOUT, 0, "--timeout", "<DUR>", true},
        {RLD_OPT_TIMEOUT_MS, 0, "--timeout-ms", "<DUR>", true},
    };
    struct gb_cli_cursor cur;
    gb_cli_cursor_init(&cur, argc, argv, 2, GB_CMD_RELOAD, "gaybar reload",
                       "gaybar reload [OPTIONS]", specs, sizeof(specs) / sizeof(specs[0]));

    struct gb_inspect_options options = {
        .live_bar = true, .reload_bar = true, .timeout_ns = 15'000'000'000};

    for (;;) {
        uint16_t id = 0;
        const char *opt = nullptr, *val = nullptr;
        enum gb_cli_step st = gb_cli_next(&cur, &id, &opt, &val);
        if (st == GB_CLI_END)
            break;
        if (st == GB_CLI_ERR)
            return 2;
        if (st == GB_CLI_HELP_SHORT || st == GB_CLI_HELP_LONG) {
            gb_cli_print_help(stdout, GB_CMD_RELOAD, st == GB_CLI_HELP_LONG);
            return 0;
        }
        if (st == GB_CLI_POS) {
            gb_diag_error("unexpected argument '%s' for 'gaybar reload'", val);
            gb_diag_tip("to validate a specific file offline, run 'gaybar check %s'", val);
            return 2;
        }
        switch (id) {
        case RLD_OPT_SOCKET:
            if (!*val) {
                gb_diag_error("option '%s' requires a non-empty socket path", opt);
                return 2;
            }
            options.socket_path = val;
            break;
        case RLD_OPT_WAIT:
            options.reload_async = false;
            break;
        case RLD_OPT_ASYNC:
            options.reload_async = true;
            break;
        case RLD_OPT_JSON:
            options.json = true;
            break;
        case RLD_OPT_TIMEOUT:
            if (!gb_cli_parse_duration_unit(opt, val, UINT64_C(1'000'000'000), false,
                                            &options.timeout_ns))
                return 2;
            break;
        case RLD_OPT_TIMEOUT_MS:
            if (!gb_cli_parse_duration_unit(opt, val, UINT64_C(1'000'000), false,
                                            &options.timeout_ns))
                return 2;
            break;
        }
    }

    int result = gb_inspect(&options);
    if (result < 0)
        return report_command_failure("reload", "module error", result);
    return result;
}

static bool parse_inspect_topic(const char *arg, uint32_t *topics)
{
    if (!strcmp(arg, "status"))
        *topics |= GB_INSPECT_STATUS;
    else if (!strcmp(arg, "outputs"))
        *topics |= GB_INSPECT_OUTPUTS;
    else if (!strcmp(arg, "providers"))
        *topics |= GB_INSPECT_PROVIDERS;
    else if (!strcmp(arg, "frames"))
        *topics |= GB_INSPECT_FRAMES;
    else if (!strcmp(arg, "ring"))
        *topics |= GB_INSPECT_RING;
    else if (!strcmp(arg, "semantics"))
        *topics |= GB_INSPECT_SEMANTICS;
    else if (!strcmp(arg, "all"))
        *topics |= GB_INSPECT_ALL;
    else
        return false;
    return true;
}

enum {
    INS_OPT_JSON = 1,
    INS_OPT_SOCKET,
    INS_OPT_BAR,
    INS_OPT_OUTPUT,
    INS_OPT_TIMEOUT_MS,
    INS_OPT_TIMEOUT
};

static int inspect_live_command(int argc, char **argv)
{
    static const struct gb_cli_opt_spec specs[] = {
        {INS_OPT_JSON, 'j', "--json", nullptr, false},
        {INS_OPT_SOCKET, 's', "--socket", "<PATH>", true},
        {INS_OPT_BAR, 'b', "--bar", "<NAME>", true},
        {INS_OPT_OUTPUT, 'o', "--output", "<NAME>", true},
        {INS_OPT_TIMEOUT_MS, 0, "--timeout-ms", "<DUR>", true},
        {INS_OPT_TIMEOUT, 0, "--timeout", "<DUR>", true},
    };
    struct gb_cli_cursor cur;
    gb_cli_cursor_init(&cur, argc, argv, 2, GB_CMD_INSPECT, "gaybar inspect",
                       "gaybar inspect [OPTIONS] [TOPIC]...", specs,
                       sizeof(specs) / sizeof(specs[0]));

    struct gb_inspect_options options = {.live_bar = true, .timeout_ns = 5'000'000'000};
    for (;;) {
        uint16_t id = 0;
        const char *opt = nullptr, *val = nullptr;
        enum gb_cli_step st = gb_cli_next(&cur, &id, &opt, &val);
        if (st == GB_CLI_END)
            break;
        if (st == GB_CLI_ERR)
            return 2;
        if (st == GB_CLI_HELP_SHORT || st == GB_CLI_HELP_LONG) {
            gb_cli_print_help(stdout, GB_CMD_INSPECT, st == GB_CLI_HELP_LONG);
            return 0;
        }
        if (st == GB_CLI_POS) {
            if (!parse_inspect_topic(val, &options.topics)) {
                static const char *const valid_topics[] = {"status", "outputs", "providers",
                                                           "frames", "ring",    "semantics",
                                                           "all",    "cpu",     "memory"};
                const char *hint = gb_cli_suggest(val, valid_topics,
                                                  sizeof(valid_topics) / sizeof(valid_topics[0]));
                gb_diag_error("unknown inspection topic '%s' [possible values: status, outputs, "
                              "providers, frames, ring, semantics, all]",
                              val);
                if (hint)
                    gb_diag_tip("did you mean '%s'?", hint);
                return 2;
            }
            continue;
        }
        switch (id) {
        case INS_OPT_JSON:
            options.json = true;
            break;
        case INS_OPT_SOCKET:
            if (!*val) {
                gb_diag_error("option '%s' requires a non-empty socket path", opt);
                return 2;
            }
            options.socket_path = val;
            break;
        case INS_OPT_BAR:
            if (!*val) {
                gb_diag_error("option '%s' requires a non-empty bar name", opt);
                return 2;
            }
            options.bar_filter = val;
            break;
        case INS_OPT_OUTPUT:
            if (!*val) {
                gb_diag_error("option '%s' requires a non-empty output name", opt);
                return 2;
            }
            options.output_filter = val;
            break;
        case INS_OPT_TIMEOUT_MS:
            if (!gb_cli_parse_duration_unit(opt, val, UINT64_C(1'000'000), false,
                                            &options.timeout_ns))
                return 2;
            break;
        case INS_OPT_TIMEOUT:
            if (!gb_cli_parse_duration_unit(opt, val, UINT64_C(1'000'000'000), false,
                                            &options.timeout_ns))
                return 2;
            break;
        }
    }
    if (!options.topics)
        options.topics = GB_INSPECT_ALL;
    int result = gb_inspect(&options);
    if (result < 0)
        return report_command_failure("inspect", "module error", result);
    return result;
}

enum {
    MOD_OPT_INTERVAL = 1,
    MOD_OPT_TIMEOUT,
    MOD_OPT_MODEL_BYTES,
    MOD_OPT_SNAPSHOT_BYTES,
    MOD_OPT_OUTPUT_BYTES,
    MOD_OPT_MEMORY_PAGES
};

static int dispatch_inspect(int argc, char **argv)
{
    if (argc < 3 || (strcmp(argv[2], "cpu") && strcmp(argv[2], "memory")))
        return inspect_live_command(argc, argv);

    bool cpu = !strcmp(argv[2], "cpu");
    static const struct gb_cli_opt_spec specs[] = {
        {MOD_OPT_INTERVAL, 0, "--interval-ms", "<DUR>", true},
        {MOD_OPT_TIMEOUT, 0, "--timeout-ms", "<DUR>", true},
        {MOD_OPT_MODEL_BYTES, 0, "--model-bytes", "<SIZE>", true},
        {MOD_OPT_SNAPSHOT_BYTES, 0, "--snapshot-bytes", "<SIZE>", true},
        {MOD_OPT_OUTPUT_BYTES, 0, "--output-bytes", "<SIZE>", true},
        {MOD_OPT_MEMORY_PAGES, 0, "--memory-pages", "<N>", true},
    };
    struct gb_cli_cursor cur;
    gb_cli_cursor_init(&cur, argc, argv, 3, GB_CMD_INSPECT, "gaybar inspect",
                       "gaybar inspect <cpu|memory> [SAMPLES] [OPTIONS]", specs,
                       sizeof(specs) / sizeof(specs[0]));

    struct gb_inspect_options options = {.module = cpu ? "modules/cpu.wasm" : "modules/memory.wasm",
                                         .snapshot = cpu ? "/proc/stat" : "/proc/meminfo",
                                         .samples = 2,
                                         .interval_ns = 1'000'000'000,
                                         .snapshot_bytes = 1 << 20,
                                         .limits = {.wasm = {.stack_bytes = 65536,
                                                             .max_memory_pages = 4096,
                                                             .max_output_bytes = 1 << 24,
                                                             .capabilities = GB_WASM_CAP_MONOTONIC},
                                                    .call_timeout_ns = 5'000'000'000,
                                                    .model_bytes = 1 << 26,
                                                    .pending_events = 64}};
    bool have_samples = false;

    for (;;) {
        uint16_t id = 0;
        const char *opt = nullptr, *val = nullptr;
        enum gb_cli_step st = gb_cli_next(&cur, &id, &opt, &val);
        if (st == GB_CLI_END)
            break;
        if (st == GB_CLI_ERR)
            return 2;
        if (st == GB_CLI_HELP_SHORT || st == GB_CLI_HELP_LONG) {
            gb_cli_print_help(stdout, GB_CMD_INSPECT, st == GB_CLI_HELP_LONG);
            return 0;
        }
        if (st == GB_CLI_POS) {
            if (have_samples) {
                gb_diag_error("unexpected extra argument '%s' for 'gaybar inspect %s'", val,
                              argv[2]);
                return 2;
            }
            if (!gb_cli_parse_u64("SAMPLES", val, false, UINT64_MAX, &options.samples))
                return 2;
            have_samples = true;
            continue;
        }
        uint64_t n = 0;
        switch (id) {
        case MOD_OPT_INTERVAL:
            if (!gb_cli_parse_duration_unit(opt, val, UINT64_C(1'000'000), false,
                                            &options.interval_ns))
                return 2;
            break;
        case MOD_OPT_TIMEOUT:
            if (!gb_cli_parse_duration_unit(opt, val, UINT64_C(1'000'000), false,
                                            &options.limits.call_timeout_ns))
                return 2;
            break;
        case MOD_OPT_MODEL_BYTES:
            if (!gb_cli_parse_bytes(opt, val, false, 1, SIZE_MAX, &n))
                return 2;
            options.limits.model_bytes = (size_t)n;
            break;
        case MOD_OPT_SNAPSHOT_BYTES:
            if (!gb_cli_parse_bytes(opt, val, false, 1, UINT32_MAX - 256u, &n))
                return 2;
            options.snapshot_bytes = (uint32_t)n;
            break;
        case MOD_OPT_OUTPUT_BYTES:
            if (!gb_cli_parse_bytes(opt, val, false, 92, UINT32_MAX, &n))
                return 2;
            options.limits.wasm.max_output_bytes = (uint32_t)n;
            break;
        case MOD_OPT_MEMORY_PAGES:
            if (!gb_cli_parse_u64(opt, val, false, 65536, &n))
                return 2;
            options.limits.wasm.max_memory_pages = (uint32_t)n;
            break;
        }
    }

    options.limits.wasm.max_input_bytes = options.snapshot_bytes + 256;
    uint32_t initial = GB_PROVIDER_HEADER + GB_PROVIDER_LIMITS_RECORD + GB_RECORD_HEADER +
                       GB_CONFIG_HEADER + 2 * GB_CONFIG_NODE + sizeof("interval") - 1 +
                       GB_RECORD_HEADER + 32 + sizeof("stats") - 1 + GB_RECORD_HEADER + 32 +
                       sizeof("schedule") - 1;
    if (options.limits.wasm.max_input_bytes < initial)
        options.limits.wasm.max_input_bytes = initial;
    int result = gb_inspect(&options);
    if (result < 0)
        return report_command_failure("inspect", "module error", result);
    return result;
}

enum {
    PRV_OPT_SOFTWARE = 1,
    PRV_OPT_LIVE,
    PRV_OPT_TEXT,
    PRV_OPT_CPU_SRC,
    PRV_OPT_MEM_SRC,
    PRV_OPT_FAMILY,
    PRV_OPT_LOCALE,
    PRV_OPT_OUTPUT,
    PRV_OPT_FONT_SIZE,
    PRV_OPT_FG,
    PRV_OPT_BG,
    PRV_OPT_SECONDS,
    PRV_OPT_INTERVAL,
    PRV_OPT_HEIGHT,
    PRV_OPT_BUFFERS,
    PRV_OPT_ARENA,
    PRV_OPT_CACHE
};

static int dispatch_preview(int argc, char **argv)
{
    static const struct gb_cli_opt_spec specs[] = {
        {PRV_OPT_SOFTWARE, 0, "--software-sdr", nullptr, false},
        {PRV_OPT_LIVE, 0, "--live", nullptr, false},
        {PRV_OPT_TEXT, 0, "--text", "<TEXT>", true},
        {PRV_OPT_CPU_SRC, 0, "--cpu-source", "<PATH>", true},
        {PRV_OPT_MEM_SRC, 0, "--memory-source", "<PATH>", true},
        {PRV_OPT_FAMILY, 0, "--family", "<FONT>", true},
        {PRV_OPT_LOCALE, 0, "--locale", "<TAG>", true},
        {PRV_OPT_OUTPUT, 'o', "--output", "<NAME>", true},
        {PRV_OPT_FONT_SIZE, 0, "--font-size", "<PT>", true},
        {PRV_OPT_FG, 0, "--foreground", "<ARGB_HEX>", true},
        {PRV_OPT_BG, 0, "--background", "<ARGB_HEX>", true},
        {PRV_OPT_SECONDS, 0, "--seconds", "<DUR>", true},
        {PRV_OPT_SECONDS, 0, "--duration", "<DUR>", true},
        {PRV_OPT_INTERVAL, 0, "--interval-ms", "<DUR>", true},
        {PRV_OPT_HEIGHT, 0, "--height", "<PX>", true},
        {PRV_OPT_BUFFERS, 0, "--buffers", "<N>", true},
        {PRV_OPT_ARENA, 0, "--arena-bytes", "<SIZE>", true},
        {PRV_OPT_CACHE, 0, "--cache-bytes", "<SIZE>", true},
    };
    struct gb_cli_cursor cur;
    gb_cli_cursor_init(&cur, argc, argv, 2, GB_CMD_PREVIEW, "gaybar preview",
                       "gaybar preview [OPTIONS]", specs, sizeof(specs) / sizeof(specs[0]));

    struct gb_preview_options options = {.text = "Gaybar — Wayland · WAMR",
                                         .family = "sans-serif",
                                         .locale = "en",
                                         .duration_ns = 5'000'000'000,
                                         .arena_bytes = 64 * 1024 * 1024,
                                         .cache_bytes = 32 * 1024 * 1024,
                                         .height = 32,
                                         .buffers = 2,
                                         .foreground = 0xffeaf0f8,
                                         .background = 0xff161a22,
                                         .font_size = 14,
                                         .padding = 12,
                                         .cpu_source = "/proc/stat",
                                         .memory_source = "/proc/meminfo",
                                         .interval_ns = 1'000'000'000};
    bool explicit_text = false;

    for (;;) {
        uint16_t id = 0;
        const char *opt = nullptr, *val = nullptr;
        enum gb_cli_step st = gb_cli_next(&cur, &id, &opt, &val);
        if (st == GB_CLI_END)
            break;
        if (st == GB_CLI_ERR)
            return 2;
        if (st == GB_CLI_HELP_SHORT || st == GB_CLI_HELP_LONG) {
            gb_cli_print_help(stdout, GB_CMD_PREVIEW, st == GB_CLI_HELP_LONG);
            return 0;
        }
        if (st == GB_CLI_POS) {
            gb_diag_error("unexpected positional argument '%s' for 'gaybar preview'", val);
            return 2;
        }
        uint64_t n = 0;
        switch (id) {
        case PRV_OPT_SOFTWARE:
            break;
        case PRV_OPT_LIVE:
            options.live = true;
            break;
        case PRV_OPT_TEXT:
            options.text = val;
            explicit_text = true;
            break;
        case PRV_OPT_CPU_SRC:
            if (!*val) {
                gb_diag_error("option '%s' requires a non-empty file path", opt);
                return 2;
            }
            options.cpu_source = val;
            break;
        case PRV_OPT_MEM_SRC:
            if (!*val) {
                gb_diag_error("option '%s' requires a non-empty file path", opt);
                return 2;
            }
            options.memory_source = val;
            break;
        case PRV_OPT_FAMILY:
            if (!*val) {
                gb_diag_error("option '%s' requires a non-empty font family", opt);
                return 2;
            }
            options.family = val;
            break;
        case PRV_OPT_LOCALE:
            options.locale = val;
            break;
        case PRV_OPT_OUTPUT:
            options.output = val;
            break;
        case PRV_OPT_FONT_SIZE: {
            char *end = nullptr;
            errno = 0;
            float size = strtof(val, &end);
            if (errno || end == val || *end || !isfinite(size) || size <= 0.0f) {
                gb_diag_error("invalid font size '%s' for '--font-size' (expected positive number)",
                              val);
                return 2;
            }
            options.font_size = size;
            break;
        }
        case PRV_OPT_FG:
        case PRV_OPT_BG: {
            const char *hex = (val[0] == '#') ? val + 1 : val;
            char *end = nullptr;
            errno = 0;
            unsigned long color = strtoul(hex, &end, 16);
            if (errno || end == hex || *end || color > UINT32_MAX) {
                gb_diag_error("invalid ARGB hex color '%s' for '%s' (example: 'ffeaf0f8')", val,
                              opt);
                return 2;
            }
            if (id == PRV_OPT_FG)
                options.foreground = (uint32_t)color;
            else
                options.background = (uint32_t)color;
            break;
        }
        case PRV_OPT_SECONDS:
            if (!gb_cli_parse_duration_unit(opt, val, UINT64_C(1'000'000'000), true,
                                            &options.duration_ns))
                return 2;
            break;
        case PRV_OPT_INTERVAL:
            if (!gb_cli_parse_duration_unit(opt, val, UINT64_C(1'000'000), false,
                                            &options.interval_ns))
                return 2;
            break;
        case PRV_OPT_HEIGHT:
            if (!gb_cli_parse_u64(opt, val, false, INT32_MAX, &n))
                return 2;
            options.height = (uint32_t)n;
            break;
        case PRV_OPT_BUFFERS:
            if (!gb_cli_parse_u64(opt, val, false, UINT32_MAX, &n))
                return 2;
            options.buffers = (uint32_t)n;
            break;
        case PRV_OPT_ARENA:
            if (!gb_cli_parse_bytes(opt, val, false, 1, INT32_MAX, &options.arena_bytes))
                return 2;
            break;
        case PRV_OPT_CACHE:
            if (!gb_cli_parse_bytes(opt, val, false, 1, SIZE_MAX, &options.cache_bytes))
                return 2;
            break;
        }
    }

    if (options.live && explicit_text) {
        gb_diag_error("'--live' and '--text' cannot be used together in 'gaybar preview'");
        return 2;
    }

    int result = gb_preview(&options);
    if (result < 0)
        return report_command_failure("preview", "renderer error", result);
    return result;
}

static int dispatch_help_subcommand(int argc, char **argv)
{
    if (argc == 2) {
        gb_cli_print_help(stdout, GB_CMD_ROOT, true);
        return 0;
    }
    if (argc > 3) {
        gb_diag_error("unexpected extra argument '%s' for 'gaybar help'", argv[3]);
        return 2;
    }
    enum gb_cli_cmd target = GB_CMD_ROOT;
    if (!gb_cli_find_command(argv[2], &target)) {
        static const char *const cmds[] = {"run",  "check",   "reload",     "inspect",
                                           "init", "preview", "completions"};
        const char *hint = gb_cli_suggest(argv[2], cmds, sizeof(cmds) / sizeof(cmds[0]));
        gb_diag_error("unknown subcommand '%s' for 'gaybar help'", argv[2]);
        if (hint)
            gb_diag_tip("did you mean '%s'?", hint);
        return 2;
    }
    gb_cli_print_help(stdout, target, true);
    return 0;
}

int main(int argc, char **argv)
{
    gb_diag_reset();
    gb_cli_detect_color_argv(argc, argv);

    int shift = 0;
    while (1 + shift < argc && argv[1 + shift]) {
        const char *a = argv[1 + shift];
        if (!strcmp(a, "--no-color")) {
            gb_cli_set_color_when(GB_COLOR_WHEN_NEVER);
            ++shift;
        } else if (!strncmp(a, "--color=", 8)) {
            enum gb_color_when w;
            if (!gb_cli_parse_color_when(a + 8, &w)) {
                gb_diag_error("invalid value '%s' for '--color' [possible values: auto, always, "
                              "never]",
                              a + 8);
                return 2;
            }
            gb_cli_set_color_when(w);
            ++shift;
        } else if (!strcmp(a, "--color")) {
            if (2 + shift >= argc || !argv[2 + shift]) {
                gb_diag_error("option '--color' requires a value (<auto|always|never>)");
                return 2;
            }
            enum gb_color_when w;
            if (!gb_cli_parse_color_when(argv[2 + shift], &w)) {
                gb_diag_error("invalid value '%s' for '--color' [possible values: auto, always, "
                              "never]",
                              argv[2 + shift]);
                return 2;
            }
            gb_cli_set_color_when(w);
            shift += 2;
        } else {
            break;
        }
    }
    argc -= shift;
    argv += shift;

    if (argc == 2) {
        if (!strcmp(argv[1], "-h")) {
            gb_cli_print_help(stdout, GB_CMD_ROOT, false);
            return 0;
        }
        if (!strcmp(argv[1], "--help")) {
            gb_cli_print_help(stdout, GB_CMD_ROOT, true);
            return 0;
        }
        if (!strcmp(argv[1], "--version") || !strcmp(argv[1], "-V") ||
            !strcmp(argv[1], "version")) {
            gb_cli_print_version(stdout);
            return 0;
        }
    }

    struct sigaction pipe = {.sa_handler = SIG_IGN};
    sigemptyset(&pipe.sa_mask);
    if (sigaction(SIGPIPE, &pipe, nullptr) < 0) {
        gb_diag_error("failed to configure SIGPIPE handler: %s", strerror(errno));
        return 1;
    }

    if (argc <= 1 || argv[1][0] == '-')
        return dispatch_run(argc, argv, 1);

    const char *sub = argv[1];
    if (!strcmp(sub, "run"))
        return dispatch_run(argc, argv, 2);
    if (!strcmp(sub, "check") || !strcmp(sub, "check-config"))
        return dispatch_check(argc, argv, sub);
    if (!strcmp(sub, "wallpaper")) {
        if (argc == 3 && (!strcmp(argv[2], "-h") || !strcmp(argv[2], "--help"))) {
            gb_cli_print_help(stdout, GB_CMD_WALLPAPER, true);
            return 0;
        }
        if ((argc != 3 && argc != 5) || strcmp(argv[2], "next") ||
            (argc == 5 && strcmp(argv[3], "-s") && strcmp(argv[3], "--socket"))) {
            gb_cli_print_help(stderr, GB_CMD_WALLPAPER, false);
            return 2;
        }
        const struct gb_inspect_options options = {
            .wallpaper_next = true, .live_bar = true, .socket_path = argc == 5 ? argv[4] : nullptr};
        int result = gb_inspect(&options);
        return result < 0 ? report_command_failure("wallpaper next", "control error", result)
                          : result;
    }
    if (!strcmp(sub, "reload"))
        return dispatch_reload(argc, argv);
    if (!strcmp(sub, "inspect"))
        return dispatch_inspect(argc, argv);
    if (!strcmp(sub, "init"))
        return gb_cli_init_command(argc, argv);
    if (!strcmp(sub, "completions"))
        return gb_cli_completions_command(argc, argv);
    if (!strcmp(sub, "preview"))
        return dispatch_preview(argc, argv);
    if (!strcmp(sub, "help"))
        return dispatch_help_subcommand(argc, argv);

    if (has_kdl_suffix(sub)) {
        gb_diag_error("unrecognized subcommand '%s'", sub);
        gb_diag_tip("to launch Gaybar with this configuration file, run 'gaybar run %s' or "
                    "'gaybar -c %s'",
                    sub, sub);
        return 2;
    }

    static const char *const cmds[] = {"run",     "check",       "reload", "inspect",     "init",
                                       "preview", "completions", "help",   "check-config"};
    const char *hint = gb_cli_suggest(sub, cmds, sizeof(cmds) / sizeof(cmds[0]));
    gb_diag_error("unrecognized subcommand '%s'", sub);
    if (hint)
        gb_diag_tip("a similar subcommand exists: '%s'", hint);
    else
        gb_diag_tip("run 'gaybar -h' for a summary of available commands");
    return 2;
}
