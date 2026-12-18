# Native material session benchmark

This Linux benchmark measures fresh bar startup, changing wallpaper under a stationary bar, and a real CPU provider changing text or pane geometry. It starts a private headless Weston session and stock niri. The software Skia client runs at a 1.25 output scale. The startup control, face-only control and native blur share the same compositor settings and binary instrumentation.

## Requirements

- Python 3.14, a C23 compiler, `pkg-config`, `wayland-scanner`, libwayland client development headers, and util-linux `taskset`.
- Stock niri with layer shell, presentation time and native blur, Weston with the headless GL backend, and a working EGL renderer. The new bar must include the native material feature. The old and new supplied bar packages must include their rendering workers and the CPU Wasm module.
- The repository XML for `wlr-layer-shell-unstable-v1`, `xdg-shell`, and `presentation-time`.
- Four available logical CPUs. Select different physical cores for bar, niri, Weston and the driver when comparing timings. The runner checks its allowed affinity. It records the selected CPUs, kernel, Mesa selector, executable SHA-256 digests and compositor versions in `metadata.json`. The Weston server log records the actual GL renderer and driver. DRM engine metrics are available on drivers that export per-client engine nanoseconds through `/proc`.

## Run

Choose a fresh directory. The driver builds both probes into the output directory. It then runs the three phases in order. It launches request tracing in separate, untimed control sessions. The raw results are JSON Lines. The report is also printed at the end.

```sh
python3 run.py \
  --baseline /path/to/previous/bin/gaybar \
  --candidate /path/to/current/bin/gaybar \
  --niri /path/to/stock/bin/niri --weston /path/to/bin/weston \
  --protocol-dir /path/to/gaybar/protocol \
  --cpus 2,3,4,5 --output /tmp/gaybar-native-run
python3 report.py /tmp/gaybar-native-run
```

Named binaries are discovered on `PATH`. `--phase startup wallpaper dynamic` selects a subset. The defaults use 60 shuffled startup blocks per mode, 10 sets of 36 wallpaper pulses per mode, and eight sets of 12 live provider updates per mode. The graphics integration tests and timings are desktop-session work. Run competing benchmarks separately. `--build-only` compiles and links the probes without starting any compositor. `--dri-prime` sets Mesa's device selector for the nested session. `--cc`, `--pkg-config`, `--scanner`, and `--taskset` can select alternate tool installations.

```sh
python3 run.py --build-only --protocol-dir /path/to/gaybar/protocol --output /tmp/gaybar-native-tools
python3 run.py --help
```

## Measurements

- `startup.py` times launch through registration of presentation feedback immediately before the first content commit, and launch through the first compositor-reported monotonic presentation timestamp. It collects the live bar tree's scheduled CPU and, every fourth block, PSS/RSS and open descriptors. The 3-pane case includes overlap. The stress case has 928 disjoint capsules. The plain mode preserves a matched foreground-only control.
- `background.py` changes a real independent layer-shell background by alternating two immutable SHM buffers and awaiting presentation after each pulse. It samples bar, niri and Weston scheduled CPU time, GPU engine counters and the bar's feedback count. The first pulse in each batch is excluded only from frame-latency quantiles. The separately traced run verifies no new bar regions or commits during the pulses.
- `dynamic.py` changes the input for the actual bundled CPU Wasm module using a single fixed-size write. Content changes retain eight fixed-width rows. Shape changes alternate among three and 24 rounded tagged rows. End-to-end latency includes the module's 30 ms polling and compositor presentation. The trace control checks every content update and verifies each geometry change acquired exactly one new blur region.
- `observe.c` preserves each Wayland proxy's native callbacks and application owner. It emits two fixed-size binary records per submitted and presented buffer. For the face-only control the same instrument suppresses the background-effect advertisement and its matching removals on that client's registry.
- `pulse.c` is the independent layer-shell background client. It reports its submit and presentation timestamps over its private pipe.
- `report.py` produces median, p95 and p99 summaries. Paired intervals use 10,000 seeded resamples of the median differences within shuffled blocks. GPU times are attributed to DRM clients, not inferred from wall time. The report prints unavailable when the selected driver has no graphics engine accounting.

The original recorded measurement bundle also includes the unmodified probe sources used to produce its binary data, raw JSON Lines and its NumPy percentile reporter. This portable version preserves the measured workloads and explicit mode controls, uses an isolated output directory, and handles distinct feedback listeners and multiple Wayland registries independently. When NumPy is installed, the reporter uses the archived NumPy generator and reproduces its confidence intervals from the same raw samples. Without NumPy it identifies its standard-library generator in the report. That generator preserves point estimates and can produce different bootstrap endpoints, especially when the samples follow a discrete presentation cadence.
