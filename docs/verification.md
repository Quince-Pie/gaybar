# Verification, release gates and binary closure audit

Measured layout, text, configuration and material results include pinned comparison workloads, original controls and reproduction commands. [Qualification](qualification.md).


The flake exercises the native suites, sanitizer builds, binary closure checks and RV64 workspace boot. Separate Linux 6.18 guests exercise the host ABI on x86-64 and AArch64. Each guest prepares AOT artifacts for its own CPU feature set before running timed scenarios. Physical GPU and capture comparisons use the material qualification tools.

## Fast build vs verification workflow

Production `nix build` (`packages.default` = `packages.gcc-mold`, plus `gcc`, `gcc-wild`, `clang`, `clang-mold`, `clang-wild`) compiles **only** production sources (`src/`, `protocol/`, `vendor/`, `Makefile`) with `doCheck = false`, completing incremental rebuilds in seconds while `nix flake check` runs the full parallel test, sanitizer, boot, and formatting matrix:

```sh
# Fast production build (~3.5s incremental):
nix build

# Parallel developer build & zero-arg domain test suites (pre-warmed AOT & Fontconfig caches):
nix develop .#gcc --command make -j"$(nproc)" all check

# Sanitizer suite (AddressSanitizer + UndefinedBehaviorSanitizer + LeakSanitizer):
nix develop .#clang --command make -j"$(nproc)" SANITIZE=address,undefined check

# Layout engine benchmark harness (pinned-core cold/scale solves, 43k resize sweep, 240 Hz followers, SIMD tiers):
nix develop .#clang --command make -j"$(nproc)" PROFILE=release layout_bench && taskset -c 0 ./build/clang-release/tests/layout_bench

# Full hermetic Nix flake verification matrix (6 toolchains, GCC & Clang ASan/UBSan suites,
# sanitized Skia/Graphite/Vulkan/media workers, RV64 Linux 6.18 workspace boot, formatting):
nix flake check -L

# Host-ABI Linux 6.18.60 QEMU VM qualification (x86_64 KVM/TCG & AArch64 MTTCG, UID 1000):
nix develop .#kernel-test --command bash scripts/vm/check-linux618.sh run1
bash scripts/vm/aarch64-run.sh aarch64-run1
```

## Liquid Glass regression checks

The software and Graphite suites share [AppKit samples](../tests/glass_samples.h). The GPU suite needs access to a DRM render node for actual draws. In a sandbox with no node, run the [full-frame replay](liquid-glass.md#replay-the-mac-comparison) outside the sandbox. The `glass-parity` package also supplies `glass-wallpaper` for Vulkan validation of capture, blur and final composition. `glass-tools` supplies the private-session virtual pointer and the archived macOS 26 verifier.

## Consolidated domain test suites (`tests/`)

All `tests/*_test` executables run with zero arguments (`argc == 1`) against `GB_TEST_BUILD_DIR`, a pre-warmed `XDG_CACHE_HOME` `.gba` AOT cache, and `FONTCONFIG_FILE` so `make -j check` executes in parallel without redundant cold LLVM compilations:

| Domain | Suites & adversarial coverage |
|---|---|
| Reactor & IPC | `reactor_suite_test`, `worker_compiler_suite_test`, `service_suite_test`, `protocol_system_suite_test`: SQ/CQ wraparound, `DEFER_TASKRUN`, async cancel vs target CQE races, multishot `PBUF_RING` wrap, `pidfd` infinite-loop termination, `.gba` byte-flip corruption & LRU recovery, `SCM_RIGHTS` truncation |
| Broker & config | `provider_broker_suite_test`, `configured_scopes_suite_test`, `config_schema_suite_test`, `model_binding_suite_test`, `cli_suite_test`: KDL v2 typed value, nesting, quota and source-span checks, 20,000-deep schemas, `GDC1` v33 round-trips, `triband` (`<= 3` children) / `fits` / firewall / follower validation & `:hover`/`:active` rejection, `-Wl,--wrap` allocation fault injection, `~/.config/mpd/socket` Unix/TCP stream dialing, `flock` volume handover, `GBI1` reload/inspect |
| Scene, render & GPU | `layout_suite_test` (`tests/layout_suite_test.c`), `scene_suite_test`, `scene_fault_test` (`-Wl,--wrap`), `render_ipc_test`, `gpu_suite_test`, `image_suite_test`, `render_skia_suite_test`, `gpu_skia_suite_test`, `media_decode_test`: 12 core layout invariants, 1,000-seed live-topology/quarantine/differential fuzzer, depth-2,000 iterative HFW & nested `triband`, `fits`, firewalls/hysteresis/followers, bit-exact AVX-512/AVX2/NEON/scalar SIMD parity, 40,003-node view expansion, `when` predicates, `:hover`/`:active` ancestor propagation & zero-dirty skip, persistent `gb_geometry_state` & inline `GSP2` patches, pre-snapped `integral_fill` full-vs-partial pixel parity across Software F16 and Graphite Vulkan, unconditional `GB_RENDER_REGIONS` trailers, CSS Color 4 / PQ16 precision, `GSM1` measurement, DMA-BUF credit pacing, `VK_ERROR_DEVICE_LOST` recovery (plus `tests/layout_bench.c` via `make layout_bench` for pinned-core cold/scale/resize/240 Hz follower/SIMD-tier latency & memory measurements) |
| Wayland & popups | `wayland_input_suite_test`, `wayland_run_suite_test`, `checks.workspace-provider-boot`: multi-seat popup grab isolation, exact `sp120` popup anchors, atomic single-commit `sp120` `input_region`/`opaque_region` staging, `size = "auto"` + `ready_when` + live `xdg_popup.reposition`, fractional scale pressure, IME preedit/commit, `SIGHUP` provider retention, and live RV64 Linux 6.18.60 `tinyconfig` boot + ext4 persistence |
| Providers | `civil_suite_test`, `civil_fault_test`, `datetime_unit_test`, `datetime_provider_test`, `mpd_unit_test`, `mpd_provider_test`, `tray_unit_test`, `tray_menu_test`, `workspace_terminal_test`: DST/leap civil boundaries, 1-credit WAMR continuations, authenticated MPD daemon + untagged URI basename fallback + cover art, private `dbus-daemon` SNI watcher/host handoff + `DBusMenu` `AboutToShow`/`GetLayout`/submenu fencing, Ghostty SGR `console_spans` |

## Correctness and ownership invariants

Expected authority is always tested independently of coarse guards:

1. **Seat & serial isolation**: A numerically equal button serial from seat B never authorizes a popup grab, click completion, key event, IME commit, or `xdg_activation_v1` token owned by seat A.
2. **Epoch & owner fencing**: A live D-Bus bus name or MPD socket never validates a reply from a retired unique bus owner, layout revision, or superseded `data_session`; a restarted WAMR worker's fresh epoch invalidates prior repeat-row identities even if model bytes match.
3. **Fault atomicity**: `-Wl,--wrap` allocation, `memfd`, `mmap`, and short-I/O fault injection across KDL, `GDC1`, style cascades, box/flow/geometry, paint, `GBM2` models, and `civil` verify exact `free_sized` cleanup and unchanged prior publications.

## Shipped binaries and runtime dependencies

The release package excludes the WAMR build and AOT compiler derivations through Nix `disallowedRequisites`. Gaybar ships its own compiler helper and shares a single C23 material engine (`src/material/`) across `gaybar-wallpaper`, `gaybar-render`, and `gaybar-gpu-prepare` with zero `libvips`, `glib`, separate glass background daemon, or Python runtime dependencies. The LLVM runtime, Vulkan loader and direct C image codecs (`libjpeg-turbo`, `libpng`, `libwebp`, `libtiff`, `lcms2`, `gaybar-media-codec`) supply the remaining closure. [Nix package](../nix/package.nix).

The audit examined `readelf -dW` and `readelf --dyn-syms -W` on all packaged ELF files under `libexec/gaybar`, including the native helpers and shared objects. None directly linked Xlib, XCB, GLX, libvips, glib, liburing, libdbus or libsystemd, or imported an epoll function. Gaybar drives both bar and wallpaper presentation from a single `io_uring` reactor and Wayland connection (`gaybar`), queries GameMode and desktop portal settings over its native C23 D-Bus wire codec, and isolates Vulkan 1.4 wallpaper rendering (`gaybar-wallpaper`: `libvulkan`, `libdrm`, `libm`, `libc`, `libdl`) from ephemeral image/SVG decoding (`gaybar-wallpaper-decode`). [Build graph](../Makefile) · [Reactor](reactor.md).
