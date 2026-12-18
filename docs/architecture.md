# Gaybar architecture

Gaybar is a Wayland-only desktop shell bar built in C23 around three strict architectural boundaries: a single-owner Linux 6.18+ raw `io_uring` reactor, capability-scoped WebAssembly (`WAMR`) provider workers compiled ahead of time via a lazy LLVM 21 backend, and an isolated native layout/render pipeline targeting both Software F16 and Skia Graphite Vulkan with explicit DRM timeline synchronization. Even the interactive RV64GC Linux 6.18.60 workspace (`linux-rv64.wasm`) runs its CPU, supervisor MMU, NVMe controller and Ghostty 1.4.0 terminal inside an ordinary WAMR worker over generic block, asset and clock grants.

## Hard platform contracts

- **Linux 6.18+ raw `io_uring` only**: Compiled against the Linux 6.18 UAPI; startup probes required `IORING_FEAT_*` flags and `IORING_OP_*` opcodes and formats pinpoint sysctl/seccomp/kernel diagnostics on mismatch. Zero `liburing`, zero `epoll` fallback, and zero legacy kernel shims in production code.
- **Pure Wayland**: Zero X11, XCB, GLX, XEmbed, EWMH or Xwayland dependencies. Layer surfaces use `zwlr_layer_shell_v1` v4+, `wp_viewporter`, `wp_fractional_scale_v1`, `xdg_wm_base` + `xdg_popup`, `wl_seat` v8+, `wp_cursor_shape_manager_v1`, `zwp_text_input_v3`, `xdg_activation_v1`, `wp_color_manager_v1`, `zwp_linux_dmabuf_feedback_v1` v5+, and `wp_linux_drm_syncobj_manager_v1`.
- **Single schema and module ABI**: Configuration `schema 1` (`GDC1` native artifact **version 37**) and portable Wasm **ABI 15** (`GBP1`). Older versions reject immediately without compatibility adapters.
- **Dual-architecture native hosts**: First-class `x86_64-linux` and `aarch64-linux` support across GCC 16 and Clang 21 with GNU `ld`, `mold`, and `wild`. Bundled `.wasm` providers are architecture-neutral; content-addressed `.gba` AOT capsules are compiled and CPU-feature-certified locally per host.

## Process topology and failure isolation

```mermaid
flowchart LR
  K["Linux 6.18 io_uring"] <--> R["Reactor & Capability Broker (gaybar)"]
  W["Wayland Compositor"] <--> R
  D["Session D-Bus / MPD Sockets"] <--> R
  R <--> C["Config & AOT Helpers (gaybar-configure, gaybar-compiler)"]
  R <--> P["WAMR Provider Workers (gaybar-worker)"]
  R <--> M["Model & Media Helpers (gaybar-prepare, gaybar-pixels, gaybar-resolve, gaybar-keyboard)"]
  P --> S["Retained Scene & Style Engine (GSI4 / GSP2 / GHI2 / GTP1 / GWP1)"]
  S --> G["Render & GPU Services (gaybar-render, gaybar-gpu-prepare)"]
  G --> R
```

| Candidate boundary | Advantage | Decisive reason for selection or rejection |
|---|---|---|
| Native callbacks on UI thread | Zero IPC overhead | Fault, infinite loop, or blocking I/O freezes the shell; lacks sandboxed Wasm modularity |
| WAMR instances on UI or shared threads | Cheap in-process calls | Unshared-memory WAMR AOT infinite loops skip `check_suspend_flags()` and did not terminate within a 2 s timeout (`termination.jsonl`); an instance stuck in AOT code cannot be safely freed from another thread |
| **Supervised `pidfd` WAMR workers + batched `GBW4` IPC** | **Selected**: hard preemption via `pidfd`, isolated `RLIMIT_AS`, zero UI stalls | Amortizes IPC via batched `GBP1` records, `sendmsg` scatter/gather above 4 KiB, and sealed `memfd` bulk assets; optional `share_worker_group=#true` groups trusted lightweight providers (`cpu`, `memory`) while keeping heavy providers (`linux-rv64.wasm`) isolated |

The reactor thread owns the `io_uring` instance, descriptor table, deadline heap, and `libwayland-client` connection. It never executes Wasm instructions, decodes images, shapes cold fonts, compiles AOT code, or blocks on GPU fences. Helper processes (`gaybar-worker`, `gaybar-compiler`, `gaybar-configure`, `gaybar-prepare`, `gaybar-pixels`, `gaybar-resolve`, `gaybar-keyboard`, `gaybar-render`, `gaybar-gpu-prepare`) are spawned via `pidfd_spawn` with control stream FD 3, `/dev/null` stdio, `PR_SET_NO_NEW_PRIVS`, core dumps disabled, parent-death signals, and bounded per-call watchdogs.

## End-to-end data flow and wire artifacts

Every phase boundary validates structure once and exports pointer-free, immutable or reference-counted representations so downstream consumers never reparse or repair damaged input:

| Artifact | Magic / Version | Producer -> Consumer | Role |
|---|---|---|---|
| `GBC1` | `0x31434247` | `kdl.c` -> `schema.c`, Wasm SDK | Breadth-first typed configuration image (`24 B` records) with `O(1)`-space subtree projection |
| `GDC1` | `0x31434447` v37 | `gaybar-configure` -> `gaybar` | Sealed `memfd` carrying compiled views (`40 B` nodes), NFA output selectors, `when` plans, bindings, actions, popup plans and provenance |
| `GBW4` | `0x34574247` v4 | Supervisor <-> Workers | `32 B`-header framed Unix-socket RPC with epoch/sequence matching and `SCM_RIGHTS` resource transfer |
| `GBP1` | `0x31504247` ABI 15 | Broker <-> Wasm SDK | `32 B`-header batched provider events (`1..16`) and commands (`256..275`) |
| `GBM2` | `0x324d4247` | Wasm SDK -> `gaybar-prepare` -> Views | Typed relational table (`40 B` header, sorted unique `u64` row IDs, nullable bitmaps, image catalog, validated UTF-8 arena) |
| `GPI1` | `0x31495047` | `gaybar-pixels` -> Renderers | Sealed multi-representation raster family (`ARGB8`, `RGBA8`, `RGBA16` sRGB, `RGBA16` BT.2020/PQ) |
| `GTP1` / `GRT3` | `160 B` header | `typography.c` -> Renderers | Canonical OpenType features, variation axes, COLR palette overrides, locale and font family cascade |
| `GWP1` | `0x31505747` | Wasm / `console_spans` -> `paint.c` | Validated `56 B`-header custom widget subtree (`40 B` nodes, `56 B` rect/line/text commands, optional `16 B` IME caret) |
| `GSI4` / `GHI2` | Scene / Hit | `presentation.c` -> Renderers / Input | Immutable sealed scene image (`192 B` box styles + `EXT1`) / paint-order draw commands (`CLIP`/`RCLIP`/`BOX`/`SHADOW`/`LAYER`/`TEXT_EXT`/`IMAGE`/`PROVIDER`) and reverse-paint hit bounds |
| `GSP2` | `0x32505347` | `presentation.c` -> Render / GPU worker | `40 B`-header inline same-topology incremental scene patch (`TEXT`/`BG`/`VISUAL`/`SCROLL`/`FOLLOWER` ops) bypassing full `GSI4` `memfd` rebuilds on both CPU Skia and Graphite Vulkan |
| `GSM1` | `0x314d5347` | `gaybar` -> Render / GPU worker | `40 B` layout-only pre-surface intrinsic measurement for `size = "auto"` popups (zero pixel allocation) |
| `GSB1` | `0x31425347` | `gaybar` -> Render / GPU worker | `64 B` output-aligned `gb_wall_cache` descriptor bind, exact 24.8 `wp_viewport` scale & placement update, or detach for zero-subsurface wallpaper Liquid Glass refraction |
| `GSF6` / `GGF4` | `160 B` header | `gaybar` to render / GPU worker | CPU or DMA-BUF frame, glass tint and contact, original press location, spring and glow sample, and current pressed source identity. For view-based glass, the scale word carries the UI factor. The worker composes it with the separate backing factor. For moving wallpaper, a 32-byte extension before the IME overlays carries the bound and frame revisions plus the crop bounds. One descriptor supplies the packed pixels for this draw. The reply carries damage and `sp120` input and opaque regions. |
| Wallpaper `GWR1` | `64 B` | Host to wallpaper worker | The render step includes a physical capture rectangle and a writable slot. An empty rectangle requests no bar pixels. |
| Wallpaper `GWP2` / `GWR2` / `GWT3` | `40 B` per planned or resolved output, `88 B` transition request | Configuration to wallpaper workers | The presenter receives the configured duration for the material spring and the appearance slider independently of the optional sRGB tint. The Wasm subtree format remains `GWP1`. |
| [Live popup glass](../protocol/gaybar-live-glass-v2.xml) | Wayland private v2 | Gaybar to the optional niri build | Immutable lens group and double-buffered material state. A delegated frame keeps the foreground lift and sends its distance-field phase in the renderer reply. Backdrop textures stay with the compositor. |
| `GBI1` | Control IPC | `gaybar inspect` / `reload` <-> `gaybar` | `0600` `SO_PEERCRED`-authenticated non-blocking inspection and transactional reload protocol |

## Summary of decisive empirical selections

Key mechanism choices were confirmed with rotating multi-process runs on pinned Ryzen 9 9950X3D CPUs before retiring losing contenders from `src/`:

- **Reactor policy (`reactor.md`)**: `SINGLE_ISSUER | DEFER_TASKRUN | TASKRUN_FLAG | NO_SQARRAY | CQSIZE` with registered ring FD (`261 ns` 8×NOP batch p50, `8.48 µs` wake p99, `4.36 ms` CPU vs `1.064 s` for `SQPOLL` over a `1.057 s` sparse desktop trace).
- **Snapshot I/O (`runtime-abi.md`)**: `IORING_OP_READ` with `IOSQE_ASYNC` cuts reactor-thread CPU **2.35×–2.77×** vs inline ring reads under 240 Hz desktop pacing without extra helper processes.
- **Lazy AOT compiler (`runtime-abi.md`)**: Loading `libgaybar-codegen.so` (LLVM 21 + `wamrc`) only on `.gba` cache misses cuts cache-hit preparation from `7.87 ms` / `39.1 MiB` RSS to **`3.01–3.23 ms` / `8.0–8.3 MiB` RSS**.
- **Retained view, style & unified native layout (`scene-and-styling.md`)**: `32 B` compact view nodes with membership-based topology reuse (`17.5 µs` vs `101.7 µs` rebuild at 1,024 rows, `-50%` metadata), shared style contexts with in-place alias memoization (`175 KiB` / `3` contexts vs `17.86 MiB` / `20,481` per-node contexts at 4,096 items), implicit preorder box extents (`-49%` metadata), and a unified zero-recursion `src/scene/layout.{h,c}` engine (`lpx`/`sp120` lattice, generational handles, compiled knot schedules, incremental firewalls, 240 Hz 0-relayout subpixel followers, multi-tier SIMD Barrett snapping, and persistent cross-revision `gb_geometry_state` fed by inline `GSP2` patches).
- **Popup anchor index (`wayland-and-popups.md`)**: Lazy 2-miss scan + streaming monotonic-spike partition (`3,516 ns` vs `19,938 ns` linear scan at 128 popups / 2,048 churning rows, with `0 B` overhead when 0–1 popups are open).
- **Direct Vulkan DMA-BUF + syncobj (`rendering-and-color.md`)**: Matches `VkSwapchainKHR` on startup, VRAM and RSS while reducing CPU submit time (`-6.3%` full, `-3.5%` partial) and giving exact per-slot modifier, color-description and release-point ownership.

## Repository layout

| Path | Contents |
|---|---|
| [`src/cli/`](../src/cli/), [`src/app/`](../src/app/), [`src/config/`](../src/config/) | Zero-allocation CLI, session/reload/inspect orchestration, iterative KDL v2 reader, `GDC1` v37 compiler, built-in templates |
| [`src/reactor/`](../src/reactor/), [`src/worker/`](../src/worker/), [`src/artifact/`](../src/artifact/), [`src/compiler/`](../src/compiler/) | Linux 6.18 raw `io_uring`, `GBW4` `pidfd` worker supervisor, `.gba` cache, lazy LLVM 21 AOT compiler |
| [`src/broker/`](../src/broker/), [`src/model/`](../src/model/), [`src/module/`](../src/module/), [`src/net/`](../src/net/), [`src/civil/`](../src/civil/) | Capability broker, `GBM2` model service, C23 Wasm SDK, pinned `zbus` wire codec, NSS/IDNA resolver, ICU 79.1 calendar backend |
| [`src/scene/`](../src/scene/), [`src/render/`](../src/render/), [`src/gpu/`](../src/gpu/), [`src/image/`](../src/image/), [`src/media/`](../src/media/) | View/style/box/unified `layout.{h,c}`/geometry/paint/hit engines, Software F16 & Skia Graphite Vulkan services, PQ16 table generators, `GPI1` media/SVG/icon decoder |
| [`src/wayland/`](../src/wayland/), [`src/keyboard/`](../src/keyboard/), [`src/protocol/`](../src/protocol/), [`src/system/`](../src/system/) | Layer-shell, `xdg_popup`, seat/pointer/touch/tablet/IME/color/DMA-BUF adapters, `libxkbcommon` mapper, wire codecs |
| [`src/providers/`](../src/providers/), [`src/workspace/`](../src/workspace/) | `cpu.wasm`, `memory.wasm`, `mpd.wasm`, `datetime.wasm`, `tray.wasm`, and cooperative RVVM + Ghostty `linux-rv64.wasm` (`src/workspace/guest/`) |
| [`protocol/`](../protocol/), [`vendor/`](../vendor/), [`nix/`](../nix/), [`examples/`](../examples/), [`tests/`](../tests/), [`scripts/vm/`](../scripts/vm/) | Pinned Wayland XMLs, single-header C dependencies, Nix derivations, runnable KDL configs, parallel zero-arg test suites, and Linux 6.18 VM harnesses |

Companion references: [Reactor](reactor.md) · [Configuration](configuration.md) · [Runtime & ABI](runtime-abi.md) · [Scene & styling](scene-and-styling.md) · [Rendering & color](rendering-and-color.md) · [Wayland & popups](wayland-and-popups.md) · [System & datetime providers](providers-system-datetime.md) · [MPD provider](providers-mpd.md) · [Tray provider](providers-tray.md) · [Linux workspace](providers-workspace.md) · [Verification](verification.md)
