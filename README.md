# Gaybar

A Wayland status bar and wallpaper presenter in C23 targeting **Linux 6.18+**, raw `io_uring` without `liburing`, capability-scoped **WAMR** WebAssembly providers (`ABI 15`), and **Skia Graphite Vulkan** / **Software F16** rendering with managed SDR/HDR color. Even the bundled interactive **RV64GC Linux 6.18.60** terminal workspace (`linux-rv64.wasm`) runs its CPU, MMU, NVMe controller and Ghostty 1.4.0 VT inside WAMR over generic block, asset and clock grants.

## Highlights

- **Liquid Glass.** Use `interactive=view` for a continuous bar with independently responsive controls. Gaybar can refract its own wallpaper. The [opt-in niri build](integrations/niri/README.md) also refracts live windows under popups. Try `nix run .#glass-live-check -- --demo` in a Wayland session. [Material options and macOS 27 measurements](docs/liquid-glass.md).
- **Zero-config launch & transactional live reload**: Running `gaybar` discovers `$XDG_CONFIG_HOME/gaybar/config.kdl` (`~/.config/gaybar/config.kdl` -> `$XDG_CONFIG_DIRS/gaybar/config.kdl`) or launches a self-contained `<builtin:default>` bar (`renderer = "auto"`, `color_policy = "auto"`). Run `gaybar init`, validate with `gaybar check --output DP-1 --winners` (`rustc`-style `file:line:col` carets + AOT/style preflight), and apply live edits with `gaybar reload` (`SIGHUP`) with `.save`/`.restore` provider state handoff and zero blank frames.
- **Desktop-grade Wayland popups & `:hover` / `:active` styling**: Supports `row`, `column`, `grid`, `overlay`, smooth/discrete/touch `scroll`, and seat-grabbed `xdg_popup` views, conditional view-node `when` predicates, CSS Color 4 (`oklch`, `display-p3`, `rec2020`, linear HDR), `linear-gradient(...)`, borders, `box_shadow`, `:hover` & `:active` visual state overrides (with O(depth) ancestor propagation and zero-dirty pointer motion on static nodes), and cubic-bezier transitions.
- **Bundled WAMR providers (`libexec/gaybar/modules/`)**:
  - **`tray.wasm`**: `StatusNotifierWatcher` / `StatusNotifierHost` + XDG SVG/PNG icon themes (`IconPixmap` fallback) + bar-owned `com.canonical.dbusmenu` popups (`size = "auto"` intrinsic sizing via `GB_RENDER_SCENE_MEASURE` + zero-flash `ready_when`, `1px` separators, hover/active highlights, dimmed disabled items, conditional icon gutters, and right-aligned `▸`/`▾` submenus that resize live via `xdg_popup.reposition`).
  - **`mpd.wasm`**: Zero-config Unix/TCP auto-discovery (`$MPD_HOST` -> `$XDG_RUNTIME_DIR/mpd/socket` -> `~/.config/mpd/socket` -> `/run/mpd/socket` -> `localhost:6600`, plus `socket = "~/.config/mpd/socket"` without `port`), untagged URI basename fallback, visible-frame progress, playback controls, and 3rd-connection album artwork.
  - **`datetime.wasm`**: Bounded ICU 79.1 `bar.calendar` formatting, exact civil-boundary forecasting, `inotify`-backed `/etc/localtime` & `/etc/locale.conf` tracking, and a 42-cell month `calendar_popup` highlighting `is_today` in `${accent}`.
  - **`cpu.wasm` & `memory.wasm`**: Sparse multi-core `/proc/stat` utilization and `/proc/meminfo` + PSI/cgroup-v2 telemetry.
  - **`linux-rv64.wasm`**: Bundled OpenSBI `fw_jump.bin`, `tinyconfig` RV64 Linux 6.18.60 `Image`, and sparse-seeded 64 MiB `guest/workspace.ext4` with Ghostty 24-bit SGR `console_spans` (`GWP1`), `zwp_text_input_v3` inline IME, `TIOCSWINSZ` resize, Wayland clipboard, and power-loss-safe NVMe block I/O.

Gaybar can also run as a wallpaper-only client. Each output has its own playlist, timer and transition. [Wallpaper configuration](docs/wallpaper.md).

## Quick start

```sh
# Fast production build (defaults to gcc-mold, ~3.5s incremental):
nix build

# Launch immediately (uses ~/.config/gaybar/config.kdl or <builtin:default>):
./result/bin/gaybar

# Initialize a starter config (default | minimal | mpd | workspace), check, and hot-reload:
gaybar init
gaybar check --output DP-1 --winners
gaybar reload
gaybar inspect status

# Zero-setup status bar + auto-booted RV64 Linux 6.18 terminal popup:
gaybar init -t workspace && gaybar

# Run shipped examples directly:
gaybar run examples/gaybar.kdl
gaybar run examples/mpd.kdl
gaybar run examples/tray.kdl
gaybar run examples/datetime.kdl
gaybar run examples/graphite.kdl
gaybar run examples/wallpaper.kdl
gaybar run --software-sdr examples/software.kdl
gaybar run examples/workspace-popup.kdl
```

## Development, toolchains and verification

| Package / Shell | Compiler | Linker |
|---|---|---|
| `gcc-mold` (`default`) | GCC 16 | mold |
| `gcc` | GCC 16 | GNU ld |
| `gcc-wild` | GCC 16 | wild |
| `clang` | Clang 21 | GNU ld |
| `clang-mold` | Clang 21 | mold |
| `clang-wild` | Clang 21 | wild |

```sh
# Local incremental build & parallel zero-arg test suites:
nix develop .#gcc-mold --command make -j"$(nproc)" all check

# AddressSanitizer + UndefinedBehaviorSanitizer + LeakSanitizer:
nix develop .#clang --command make -j"$(nproc)" SANITIZE=address,undefined check

# Tracy profiler build & shell completions:
nix develop .#gcc-mold --command make -j"$(nproc)" PROFILE=release TRACY=1
nix fmt

# Full hermetic Nix flake check + Linux 6.18.60 x86_64 & AArch64 VM qualification:
nix flake check -L
nix develop .#kernel-test --command bash scripts/vm/check-linux618.sh linux618
bash scripts/vm/aarch64-run.sh aarch64
```

## Documentation

- [Architecture & wire artifacts](docs/architecture.md)
- [Linux 6.18 raw `io_uring` reactor](docs/reactor.md)
- [Configuration, CLI, `GDC1` v37 & live reload](docs/configuration.md)
- [WAMR worker runtime, AOT `.gba` cache & ABI 15 broker](docs/runtime-abi.md)
- [Retained view snapshots, layout geometry & visual styling](docs/scene-and-styling.md)
- [Measured layout, text, configuration and material results](docs/qualification.md)
- [Skia Graphite Vulkan, Software F16, damage & HDR color](docs/rendering-and-color.md)
- [Per-output wallpapers, image preparation and transitions](docs/wallpaper.md)
- [Liquid Glass for bars and popups](docs/liquid-glass.md)
- [Wayland layer surfaces, auto-sized popups, keyboard & IME](docs/wayland-and-popups.md)
- [System (`cpu`, `memory`) & `datetime` providers](docs/providers-system-datetime.md)
- [MPD playback, Unix sockets, controls & cover art (`mpd.wasm`)](docs/providers-mpd.md)
- [StatusNotifier tray, XDG icon themes & `DBusMenu` (`tray.wasm`)](docs/providers-tray.md)
- [RV64GC Linux 6.18.60 WAMR workspace (`linux-rv64.wasm`)](docs/providers-workspace.md)
- [Verification matrix, sanitizers & binary closure gates](docs/verification.md)
