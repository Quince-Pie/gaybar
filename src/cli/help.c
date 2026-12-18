#include "help.h"
#include "color.h"
#include <string.h>

void gb_cli_print_version(FILE *out)
{
    fputs("gaybar 0.1.0 (Wayland bars, wallpapers and WAMR providers)\n", out);
}

bool gb_cli_find_command(const char *name, enum gb_cli_cmd *out)
{
    if (!name || !out)
        return false;
    if (!strcmp(name, "run")) {
        *out = GB_CMD_RUN;
        return true;
    }
    if (!strcmp(name, "check") || !strcmp(name, "check-config")) {
        *out = GB_CMD_CHECK;
        return true;
    }
    if (!strcmp(name, "wallpaper")) {
        *out = GB_CMD_WALLPAPER;
        return true;
    }
    if (!strcmp(name, "reload")) {
        *out = GB_CMD_RELOAD;
        return true;
    }
    if (!strcmp(name, "inspect")) {
        *out = GB_CMD_INSPECT;
        return true;
    }
    if (!strcmp(name, "init")) {
        *out = GB_CMD_INIT;
        return true;
    }
    if (!strcmp(name, "preview")) {
        *out = GB_CMD_PREVIEW;
        return true;
    }
    if (!strcmp(name, "completions")) {
        *out = GB_CMD_COMPLETIONS;
        return true;
    }
    return false;
}

static void print_root_help(FILE *out, bool long_help, bool c)
{
    const char *B = gb_ansi_bold(c), *C = gb_ansi_note(c), *R = gb_ansi_reset(c);
    fprintf(
        out,
        "%sGaybar 0.1.0%s — Wayland bars and wallpapers with capability-scoped WAMR providers\n\n"
        "%sUsage:%s %sgaybar%s [OPTIONS] [COMMAND]\n\n"
        "%sCommands:%s\n"
        "  %srun%s          Start the configured bars and wallpapers (default command)\n"
        "  %scheck%s        Validate config, selector winners, and AOT/scene preflight\n"
        "  %sreload%s       Reload the running session through its control socket\n"
        "  wallpaper    Advance the wallpaper playlists of the running session\n"
        "  %sinspect%s      Query a live bar or stream standalone WAMR provider models\n"
        "  %sinit%s         Create a starter configuration file in ~/.config/gaybar/\n"
        "  %spreview%s      Display a lightweight diagnostic Wayland layer surface\n"
        "  %scompletions%s  Print shell completion script (bash, zsh, fish)\n\n"
        "%sOptions:%s\n"
        "  %s-c, --config%s <FILE>     Configuration file [default: XDG config or built-in]\n"
        "  %s-o, --output%s <NAME>     Restrict to matching Wayland output (e.g. DP-1)\n"
        "  %s-b, --bar%s <NAME>        Restrict to named bar declaration\n"
        "      %s--renderer%s <MODE>   Renderer override [auto, graphite-vulkan, "
        "software-sdr]\n"
        "      %s--color%s <WHEN>      Colorize terminal output [default: auto] [auto, "
        "always, never]\n"
        "  %s-v, --verbose%s           Show startup config resolution and renderer notes\n"
        "  %s-h, --help%s              Print help (see %s with '%s')\n"
        "  %s-V, --version%s           Print version\n",
        B, R, B, R, C, R, B, R, C, R, C, R, C, R, C, R, C, R, C, R, C, R, B, R, C, R, C, R, C, R, C,
        R, C, R, C, R, C, R, long_help ? "a summary" : "more", long_help ? "-h" : "--help", C, R);

    if (!long_help) {
        fprintf(out,
                "\nRun '%sgaybar --help%s' or '%sgaybar <COMMAND> --help%s' for more details and "
                "examples.\n",
                B, R, B, R);
        return;
    }

    fprintf(out,
            "\n%sRuntime Budgets (gaybar / gaybar run):%s\n"
            "      %s--duration%s <DUR>        Bound session duration (e.g. 5s, 500ms; 0 = "
            "continuous)\n"
            "      %s--buffers%s <N>           Swapchain buffers per surface [default: 2]\n"
            "      %s--arena-bytes%s <SIZE>    Shared software raster arena [default: 64 MiB]\n"
            "      %s--gpu-bytes%s <SIZE>      Vulkan/DMA-BUF device memory cap [default: 64 MiB]\n"
            "      %s--cache-bytes%s <SIZE>    Glyph and scene cache cap [default: 32 MiB]\n\n"
            "%sConfiguration Discovery:%s\n"
            "  When running '%sgaybar%s', '%sgaybar run%s', or '%sgaybar check%s' without a file:\n"
            "    1. $XDG_CONFIG_HOME/gaybar/config.kdl\n"
            "    2. $HOME/.config/gaybar/config.kdl\n"
            "    3. $XDG_CONFIG_DIRS/gaybar/config.kdl (/etc/xdg/gaybar/config.kdl)\n"
            "    4. Built-in default (CPU, memory, ambient clock + calendar popup, SNI tray)\n"
            "       auto-selecting Skia Graphite Vulkan with seamless Software F16 fallback.\n\n"
            "%sEnvironment:%s\n"
            "  GAYBAR_CONTROL_SOCKET  Override UNIX control socket [$XDG_RUNTIME_DIR/gaybar/"
            "control.sock]\n"
            "  XDG_CACHE_HOME         Private AOT cache root [$HOME/.cache/gaybar/aot]\n"
            "  NO_COLOR               Disable ANSI color output when set and non-empty\n\n"
            "%sExamples:%s\n"
            "  gaybar                                    Launch immediately (XDG or built-in "
            "default)\n"
            "  gaybar init                               Write starter ~/.config/gaybar/"
            "config.kdl\n"
            "  gaybar check --output DP-1 --winners      Inspect resolved output cascade & "
            "preflight\n"
            "  gaybar reload                             Hot-reload a running bar "
            "transactionally\n"
            "  gaybar inspect status                     Inspect live bar uptime, outputs & "
            "reloads\n"
            "  gaybar completions zsh > ~/.zfunc/_gaybar Generate shell tab completions\n",
            B, R, C, R, C, R, C, R, C, R, C, R, B, R, C, R, C, R, C, R, B, R, B, R);
}

static void print_run_help(FILE *out, bool long_help, bool c)
{
    const char *B = gb_ansi_bold(c), *C = gb_ansi_note(c), *R = gb_ansi_reset(c);
    fprintf(out,
            "%sUsage:%s %sgaybar run%s [OPTIONS] [FILE]\n\n"
            "Activate a configured Wayland bar session across matching outputs.\n\n"
            "%sArguments:%s\n"
            "  [FILE]  Path to KDL configuration [default: XDG config or built-in default]\n\n"
            "%sOptions:%s\n"
            "  %s-c, --config%s <FILE>       Configuration file path\n"
            "  %s-o, --output%s <NAME>       Restrict to matching Wayland output (e.g. DP-1)\n"
            "  %s-b, --bar%s <NAME>          Restrict to named bar declaration\n"
            "      %s--renderer%s <MODE>     Renderer override [auto, graphite-vulkan, "
            "software-sdr]\n"
            "      %s--graphite-vulkan%s     Alias for '--renderer graphite-vulkan'\n"
            "      %s--software-sdr%s        Alias for '--renderer software-sdr'\n"
            "      %s--duration%s <DUR>      Bound session duration (e.g. 10s, 500ms; 0 = "
            "continuous)\n"
            "  %s-v, --verbose%s             Print resolved configuration path and renderer "
            "notes\n"
            "      %s--color%s <WHEN>        Colorize diagnostics [default: auto]\n"
            "  %s-h, --help%s                Print help (see %s with '%s')\n",
            B, R, C, R, B, R, B, R, C, R, C, R, C, R, C, R, C, R, C, R, C, R, C, R, C, R, C, R,
            long_help ? "a summary" : "more", long_help ? "-h" : "--help");
    if (!long_help)
        return;
    fprintf(out,
            "\n%sResource Budgets:%s\n"
            "      %s--seconds%s <N>         Bound session in whole seconds [default: 0 "
            "(continuous)]\n"
            "      %s--buffers%s <N>         Swapchain buffers per surface [default: 2]\n"
            "      %s--arena-bytes%s <SIZE>  Shared software raster arena [default: 64 MiB]\n"
            "      %s--gpu-bytes%s <SIZE>    Vulkan/DMA-BUF device memory cap [default: 64 MiB]\n"
            "      %s--cache-bytes%s <SIZE>  Glyph and scene cache cap [default: 32 MiB]\n\n"
            "Size options accept plain bytes or SI/IEC suffixes (e.g. 64MiB, 512KiB, 32MB).\n"
            "Options may appear in any order before or after [FILE].\n\n"
            "%sExamples:%s\n"
            "  gaybar run\n"
            "  gaybar run ~/.config/gaybar/config.kdl -o DP-1\n"
            "  gaybar run --software-sdr examples/software.kdl --arena-bytes 64MiB\n",
            B, R, C, R, C, R, C, R, C, R, C, R, B, R);
}

static void print_check_help(FILE *out, bool long_help, bool c)
{
    const char *B = gb_ansi_bold(c), *C = gb_ansi_note(c), *R = gb_ansi_reset(c);
    fprintf(out,
            "%sUsage:%s %sgaybar check%s [OPTIONS] [FILE]\n"
            "       %sgaybar check-config%s [OPTIONS] [FILE]\n\n"
            "Compile configuration and check wallpaper sources, providers and bar scenes.\n\n"
            "%sArguments:%s\n"
            "  [FILE]  Path to KDL configuration [default: XDG config or built-in default]\n\n"
            "%sOptions:%s\n"
            "  %s-c, --config%s <FILE>       Configuration file path\n"
            "  %s-o, --output%s <NAME>       Resolve output rules for monitor name (e.g. DP-1)\n"
            "  %s-b, --bar%s <NAME>          Target bar name [default: main]\n"
            "      %s--winners%s             Print winning rule provenance (line:col) per field\n"
            "      %s--no-winners%s          Suppress winning declarations table\n"
            "      %s--no-preflight%s        Validate KDL/schema structure only (skip AOT/grants)\n"
            "      %s--allow-missing-files%s Allow uncreated relative snapshot/block/asset files\n"
            "      %s--gpu-buffers%s         Verify live Wayland DMA-BUF & Graphite frame import\n"
            "      %s--color%s <WHEN>        Colorize diagnostics [default: auto]\n"
            "  %s-h, --help%s                Print help (see %s with '%s')\n",
            B, R, C, R, C, R, B, R, B, R, C, R, C, R, C, R, C, R, C, R, C, R, C, R, C, R, C, R, C,
            R, long_help ? "a summary" : "more", long_help ? "-h" : "--help");
    if (!long_help)
        return;
    fprintf(out,
            "\n%sSelector Simulation & GPU Preflight:%s\n"
            "      %s--preflight%s           Enable AOT, grant & cascade preflight (default)\n"
            "      %s--description%s <TEXT>  Simulate output description metadata\n"
            "      %s--make%s <TEXT>         Simulate output manufacturer metadata\n"
            "      %s--model%s <TEXT>        Simulate output model metadata\n"
            "      %s--render-node%s <PATH>  Override DRM render node (requires --gpu-buffers)\n"
            "      %s--sample-node%s <PATH>  Override DRM sample node (requires --gpu-buffers)\n"
            "      %s--present-test-frame%s  Collect compositor presentation & release witness\n"
            "      %s--gpu-bytes%s <SIZE>    GPU preflight budget [default: 64 MiB]\n"
            "      %s--budget-bytes%s <SIZE> Compiler/scene memory budget [default: 256 MiB]\n"
            "      %s--input-bytes%s <SIZE>  Maximum KDL file size [default: 16 MiB]\n"
            "      %s--timeout%s <DUR>       Override each preflight worker deadline\n"
            "                            [default: provider startup_timeout or 5s]\n\n"
            "%sExamples:%s\n"
            "  gaybar check\n"
            "  gaybar check examples/gaybar.kdl -o DP-1 --winners\n"
            "  gaybar check examples/graphite.kdl --gpu-buffers --present-test-frame\n",
            B, R, C, R, C, R, C, R, C, R, C, R, C, R, C, R, C, R, C, R, C, R, C, R, B, R);
}

static void print_reload_help(FILE *out, bool long_help, bool c)
{
    const char *B = gb_ansi_bold(c), *C = gb_ansi_note(c), *R = gb_ansi_reset(c);
    fprintf(out,
            "%sUsage:%s %sgaybar reload%s [OPTIONS]\n\n"
            "Trigger a transactional configuration reload on a running Gaybar instance.\n\n"
            "%sOptions:%s\n"
            "  %s-s, --socket%s <PATH>   Control socket [$XDG_RUNTIME_DIR/gaybar/control.sock]\n"
            "      %s--wait%s            Wait for candidate publication or rollback (default)\n"
            "      %s--async%s           Queue reload and return immediately without waiting\n"
            "  %s-j, --json%s            Emit machine-readable JSON outcome\n"
            "      %s--timeout%s <DUR>   Control deadline [default: 15s]\n"
            "      %s--color%s <WHEN>    Colorize output [default: auto]\n"
            "  %s-h, --help%s            Print help\n",
            B, R, C, R, B, R, C, R, C, R, C, R, C, R, C, R, C, R, C, R);
    if (long_help) {
        fprintf(
            out,
            "\nOn failure, the running bar preserves its active generation and 'gaybar reload'\n"
            "prints the candidate configuration error and exits with status 1.\n"
            "If Gaybar was started without a config file, creating ~/.config/gaybar/config.kdl\n"
            "(e.g. via 'gaybar init') and running 'gaybar reload' switches to the new file.\n");
    }
}

static void print_inspect_help(FILE *out, bool long_help, bool c)
{
    const char *B = gb_ansi_bold(c), *C = gb_ansi_note(c), *R = gb_ansi_reset(c);
    fprintf(out,
            "%sUsage:%s %sgaybar inspect%s [OPTIONS] [TOPIC]...\n"
            "       %sgaybar inspect%s <cpu|memory> [SAMPLES] [MODULE_OPTIONS]\n\n"
            "Inspect a live running bar over its UNIX control socket, or stream standalone WAMR "
            "models.\n\n"
            "%sLive Topics:%s\n"
            "  status     Active config path, renderer, PID, uptime, and reload counters\n"
            "  outputs    Connected monitors, geometry, scale, and winning rule provenance\n"
            "  providers  WAMR provider scopes, revisions, memory/model budgets, and health\n"
            "  frames     Presentation p50/p95/p99 latency, frame intervals, and damage stats\n"
            "  ring       Raw Linux 6.18 io_uring SQ/CQ occupancy and registered storage\n"
            "  semantics  Accessibility semantic role and label nodes per output\n"
            "  all        Query all live topics (default when TOPIC is omitted)\n\n"
            "%sLive Options:%s\n"
            "  %s-j, --json%s            Emit canonical machine-readable JSON\n"
            "  %s-s, --socket%s <PATH>   Control socket [$XDG_RUNTIME_DIR/gaybar/control.sock]\n"
            "  %s-o, --output%s <NAME>   Filter outputs/frames/semantics by monitor name\n"
            "  %s-b, --bar%s <NAME>      Filter outputs/frames/semantics by bar name\n"
            "      %s--timeout%s <DUR>   Control request deadline [default: 5s]\n"
            "  %s-h, --help%s            Print help (see %s with '%s')\n",
            B, R, C, R, C, R, B, R, B, R, C, R, C, R, C, R, C, R, C, R, C, R,
            long_help ? "a summary" : "more", long_help ? "-h" : "--help");
    if (!long_help)
        return;
    fprintf(out,
            "\n%sStandalone Provider Harness (cpu | memory):%s\n"
            "  Compiles bundled cpu.wasm or memory.wasm via AOT and streams GBM2 JSON lines.\n"
            "      %s--interval-ms%s <DUR>     Sampling cadence [default: 1s]\n"
            "      %s--snapshot-bytes%s <SIZE> Kernel snapshot read quota [default: 1 MiB]\n"
            "      %s--output-bytes%s <SIZE>   Per-call Wasm output quota [default: 16 MiB]\n"
            "      %s--model-bytes%s <SIZE>    Prepared model quota [default: 64 MiB]\n"
            "      %s--memory-pages%s <N>      Wasm 64 KiB linear memory cap [default: 4096 "
            "(256 MiB)]\n"
            "      %s--timeout-ms%s <DUR>      Worker call deadline [default: 5s]\n\n"
            "%sExamples:%s\n"
            "  gaybar inspect\n"
            "  gaybar inspect status frames -o DP-1\n"
            "  gaybar inspect --json all\n"
            "  gaybar inspect cpu 3 --interval-ms 500ms\n",
            B, R, C, R, C, R, C, R, C, R, C, R, C, R, B, R);
}

static void print_init_help(FILE *out, bool long_help, bool c)
{
    const char *B = gb_ansi_bold(c), *C = gb_ansi_note(c), *R = gb_ansi_reset(c);
    fprintf(out,
            "%sUsage:%s %sgaybar init%s [OPTIONS] [PATH]\n\n"
            "Create a starter configuration file safely (refuses to overwrite unless --force).\n\n"
            "%sArguments:%s\n"
            "  [PATH]  Destination path [default: $XDG_CONFIG_HOME/gaybar/config.kdl]\n\n"
            "%sOptions:%s\n"
            "  %s-t, --template%s <NAME>  Starter template [default: default]\n"
            "                         [possible values: default, mpd, workspace, minimal]\n"
            "  %s-f, --force%s            Atomically overwrite destination if it already exists\n"
            "  %s-p, --print%s            Print template to stdout without writing a file\n"
            "  %s-h, --help%s             Print help\n",
            B, R, C, R, B, R, B, R, C, R, C, R, C, R, C, R);
    if (long_help) {
        fprintf(
            out,
            "\n%sTemplates:%s\n"
            "  default    CPU, memory, ambient clock + calendar popup, and SNI tray + DBusMenu\n"
            "  mpd        CPU, memory, ambient clock, and MPD playback + cover art popup\n"
            "  workspace  32px bar + grabbed resizable RV64GC Linux 6.18 WAMR terminal popup\n"
            "  minimal    Compact CPU, memory, and ambient clock bar\n\n"
            "%sExamples:%s\n"
            "  gaybar init\n"
            "  gaybar init --template mpd\n"
            "  gaybar init --print --template minimal\n",
            B, R, B, R);
    }
}

static void print_preview_help(FILE *out, bool long_help, bool c)
{
    const char *B = gb_ansi_bold(c), *C = gb_ansi_note(c), *R = gb_ansi_reset(c);
    fprintf(out,
            "%sUsage:%s %sgaybar preview%s [OPTIONS]\n\n"
            "Display a lightweight input-passthrough diagnostic Wayland layer surface.\n\n"
            "%sOptions:%s\n"
            "      %s--software-sdr%s         Select Skia/Fontations software renderer (default)\n"
            "      %s--live%s                 Stream live WAMR CPU & memory utilization\n"
            "      %s--text%s <TEXT>          Static text (incompatible with --live)\n"
            "  %s-o, --output%s <NAME>        Restrict to matching Wayland output\n"
            "      %s--seconds%s <DUR>        Preview duration [default: 5s; 0 = continuous]\n"
            "      %s--height%s <PX>          Surface height in logical pixels [default: 32]\n"
            "      %s--family%s <FONT>        Font family [default: sans-serif]\n"
            "      %s--font-size%s <PT>       Font size [default: 14]\n"
            "  %s-h, --help%s                 Print help (see %s with '%s')\n",
            B, R, C, R, B, R, C, R, C, R, C, R, C, R, C, R, C, R, C, R, C, R, C, R,
            long_help ? "a summary" : "more", long_help ? "-h" : "--help");
    if (!long_help)
        return;
    fprintf(out,
            "\n%sAdditional Preview Options:%s\n"
            "      %s--locale%s <TAG>         BCP-47 text shaping locale [default: en]\n"
            "      %s--foreground%s <ARGB>    8-digit hex ARGB foreground [default: ffeaf0f8]\n"
            "      %s--background%s <ARGB>    8-digit hex ARGB background [default: ff161a22]\n"
            "      %s--interval-ms%s <DUR>    Live WAMR sampling interval [default: 1s]\n"
            "      %s--cpu-source%s <PATH>    CPU snapshot path [default: /proc/stat]\n"
            "      %s--memory-source%s <PATH> Memory snapshot path [default: /proc/meminfo]\n"
            "      %s--buffers%s <N>          Swapchain buffers per surface [default: 2]\n"
            "      %s--arena-bytes%s <SIZE>   Shared software raster arena [default: 64 MiB]\n"
            "      %s--cache-bytes%s <SIZE>   Glyph cache budget [default: 32 MiB]\n",
            B, R, C, R, C, R, C, R, C, R, C, R, C, R, C, R, C, R, C, R);
}

static void print_completions_help(FILE *out, bool long_help, bool c)
{
    const char *B = gb_ansi_bold(c), *C = gb_ansi_note(c), *R = gb_ansi_reset(c);
    fprintf(out,
            "%sUsage:%s %sgaybar completions%s <SHELL>\n\n"
            "Print shell tab-completion script to stdout.\n\n"
            "%sArguments:%s\n"
            "  <SHELL>  Target shell [possible values: bash, zsh, fish]\n\n"
            "%sOptions:%s\n"
            "  %s-h, --help%s  Print help\n",
            B, R, C, R, B, R, B, R, C, R);
    if (long_help) {
        fprintf(out,
                "\n%sInstallation:%s\n"
                "  gaybar completions bash > ~/.local/share/bash-completion/completions/gaybar\n"
                "  gaybar completions zsh  > ~/.zfunc/_gaybar\n"
                "  gaybar completions fish > ~/.config/fish/completions/gaybar.fish\n",
                B, R);
    }
}

void gb_cli_print_help(FILE *out, enum gb_cli_cmd cmd, bool long_help)
{
    bool c = gb_cli_use_color(out);
    switch (cmd) {
    case GB_CMD_ROOT:
        print_root_help(out, long_help, c);
        return;
    case GB_CMD_RUN:
        print_run_help(out, long_help, c);
        return;
    case GB_CMD_CHECK:
        print_check_help(out, long_help, c);
        return;
    case GB_CMD_WALLPAPER:
        fputs("Usage: gaybar wallpaper next [-s|--socket PATH]\nAdvance each active output "
              "playlist once. A busy transition coalesces repeated requests.\n",
              out);
        return;
    case GB_CMD_RELOAD:
        print_reload_help(out, long_help, c);
        return;
    case GB_CMD_INSPECT:
        print_inspect_help(out, long_help, c);
        return;
    case GB_CMD_INIT:
        print_init_help(out, long_help, c);
        return;
    case GB_CMD_PREVIEW:
        print_preview_help(out, long_help, c);
        return;
    case GB_CMD_COMPLETIONS:
        print_completions_help(out, long_help, c);
        return;
    }
}
