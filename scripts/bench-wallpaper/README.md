# Wallpaper qualification

Run these independent checks from the Gaybar checkout. Each `--output` argument must point to a new directory. The two small opaque PNGs in `fixtures/` supply the fixed, asymmetric spatial detail for both renderers. Leave other benchmarks, builds and GPU consumers idle for timings.

Set these variables for your checkout and test environment. Native captures require a real Vulkan GPU that can import and export Wayland DMA-BUFs. Choose an appropriate render node and Vulkan device for your system.

```sh
repo=$PWD
repro="$repo/scripts/bench-wallpaper"
baseline_pkg=/path/to/baseline-gaybar-package
out=$(mktemp -d)
python_bin=/path/to/python3
package=$(nix build .#default --no-link --print-out-paths)
shaders=$(nix build .#wallpaper-shaders --no-link --print-out-paths)
original="$baseline_pkg/libexec/gaybar/gaybar-wallpaper"
worker="$package/libexec/gaybar/gaybar-wallpaper"
node=/dev/dri/renderD128
```

Use Python 3.11 or later with NumPy and Pillow. Install Labwc, grim and wtype on `PATH` for the Wayland checks. The Vulkan loader must be able to find the Khronos validation layer. On Nix, set `VK_LAYER_PATH` to the validation package’s `share/vulkan/explicit_layer.d` directory. Both native preview configurations start private headless compositors and separate caches. The normal-session check starts a private compositor with two outputs, creates and destroys a third through Labwc’s virtual-output actions, and drives the public Gaybar control socket.

```sh
"$python_bin" "$repro/visual.py" --worker "$worker" --original "$original" \
    --output "$out/visual" --render-node "$node" --device discrete
"$python_bin" "$repro/session.py" --binary "$package/bin/gaybar" --output "$out/session" --render-node "$node"
```

The visual check captures 61 spatial states each for clear/light/sweep and regular/dark/lens with tint `#29c78f80`. It compares full GPU readbacks byte by byte. Independently, it reconstructs consecutive Wayland attach/damage/commit groups and checks that their union contains every changed pixel. Hardware-dependent optical differences require a same-device baseline.

Run the GPU and decoder checks in the wallpaper package’s compilation environment. The GPU diagnostic uses the reference checkout’s native timestamp driver and compiles each renderer against the same 26 shader binaries. It reports per-stage GPU and CPU median/p95/p99, first-use and teardown records, and renderer-owned memory. It renders to one offscreen image. The Wayland surface-damage check above exercises actual alternating exported buffers. Replace the example CPU affinity with CPUs available to the process.

```sh
nix develop .#wallpaper --command "$python_bin" "$repro/gpu.py" \
    --repo "$repo" --baseline "$reference" --shaders "$shaders" --output "$out/gpu" \
    --cpu 8-11 --gpus discrete integrated
nix develop .#wallpaper --command "$python_bin" "$repro/decode.py" \
    --first /path/to/opaque-photo.jpg --second /path/to/opaque-wallpaper.tif \
    --output "$out/decode" --cpu 8-11 --threads 1 4 --repeat 3
nix develop .#wallpaper --command "$python_bin" "$repro/decode.py" \
    --first /path/to/opaque-photo.jpg --second /path/to/opaque-wallpaper.tif \
    --output "$out/concurrent-decode" --cpu 0-15 --threads 4 8 16 --repeat 3 --compare simultaneous
"$python_bin" "$repro/cache.py" --repo "$repo" --output "$out/cache" --cpu 12
```

The decoder diagnostic uses 2560×2880 and 5120×2880 by default. It reuses one libvips instance for simultaneous jobs, starts separate preparation threads, writes the final mapped RGBA buffer, verifies every byte against the other runs by SHA-256 and reports whole-process wall time, CPU, and peak resident memory. On the test host the photos were a 8384×3600 JPEG and a 9000×3500 TIFF. The native cache check retains a directory descriptor through a rename, checks repair after a wrong-sized file, and races four publishers against a common byte budget. Its timed control rescans precisely the same cache and enforces the same byte limits at each publication.

The v6 import fixture runs the real worker and exported GPU buffers against a controlled Wayland protocol server. It advertises a scanout-only XRGB8888/LINEAR tranche before a sampleable ARGB8888/LINEAR tranche. `reject-first` refuses XRGB imports using the failure reply defined for the client's request and accepts ARGB. The server checks the wire selection and first committed buffer. It does not put the buffer on a physical display. Obtain `protocol/wayland.xml` from the Wayland source matching the installed client.

```sh
"$python_bin" "$repro/import_v6.py" "$worker" "$out/accept" accept --repo "$repo" --core-xml /path/to/wayland/protocol/wayland.xml
"$python_bin" "$repro/import_v6.py" "$worker" "$out/refusal" reject-first --require-recovery --repo "$repo" --core-xml /path/to/wayland/protocol/wayland.xml
```

The source-quality check creates its own high-depth and profile-tagged images, captures the mapped surface, compares visible texture against an independently pre-matted opaque source, and verifies analytical sRGB samples. Supplying the libvips CLI also checks each crop, FIT and stretch against its independently encoded PNG. The two configured screen sizes can be exercised in separate private sessions with wlr-randr or an equivalent output-control binary.

```sh
for size in 2560x2880 5120x2880; do
    "$python_bin" "$repro/source_quality.py" --worker "$worker" --output "$out/quality-$size" \
        --render-node "$node" --size "$size" --vips "$(command -v vips)"
done
```

The full-raster experiment compares one prepared source against the native libvips source-thumbnail operation on opaque photographs at matched thread counts. The cache and Wayland submission experiment separately starts both compiled, complete workers with fresh private caches and the same two files. Use the older Gaybar worker that precedes the image pipeline change for `baseline_worker`. The switch check records process start to first buffer attach, control request to later attaches, cold and hot distributions, resource counters, and final decoded pixel hashes. It requires two different source files and a working headless output-management protocol. These are client-side submission times.

```sh
nix develop .#wallpaper --command "$python_bin" "$repro/decode.py" \
    --first /path/to/opaque-photo.jpg --second /path/to/opaque-wallpaper.tif \
    --output "$out/source-decode" --cpu 8-11 --threads 1 2 4 --repeat 3 --compare source
"$python_bin" "$repro/switch_cost.py" --baseline-worker "$baseline_worker" --worker "$worker" \
    --first /path/to/opaque-photo.jpg --second /path/to/opaque-wallpaper.tif \
    --output "$out/switch" --render-node "$node" --cpu 8-11 --repeat 3
```

On hosts without wlr-randr, `--set-mode` accepts a test program taking width, height and scale.
The presentation probe builds an instrumented, separate package from the exact wallpaper derivation used by a supplied Gaybar installation. It adds one standard Wayland presentation-feedback object to each existing surface commit. Its TSV includes the compositor clock, requested output name and registry ID, output and surface proxy IDs, synchronized output, animation identity, submitted progress, hardware timestamp, vblank sequence, refresh estimate, flags, and explicit discarded or unresolved outcomes. The reporter computes intervals only between actual displayed frames in the same animation; an unavailable output clock, zero sequence or missing VSYNC flag precludes a hardware-counter inference. Running the probe adds an event object and callbacks to each submission. The production executable has no benchmark instrumentation.

```sh
"$python_bin" "$repro/presentation_probe.py" --package "$package" --work "$out/present-probe"
GAYBAR_WALLPAPER_PRESENT_LOG="$out/presentations.tsv" "$out/present-probe/bundle/bin/gaybar" run "$bar_config"
"$python_bin" "$repro/presentation_report.py" "$out/presentations.tsv" > "$out/presentations.json"
"$python_bin" "$repro/presentation_smoke.py" --binary "$out/present-probe/bundle/bin/gaybar" --output "$out/smoke"
"$python_bin" "$repro/identity_barrier.py" --worker "$worker" --output "$out/delayed-output" --core-xml "$core_xml" --repo "$repo"
```

The session smoke runs solely on its private headless compositor. Its launch environment enables Vulkan validation, so expose the validation layer through `VK_LAYER_PATH` when the loader does not discover it automatically. The separate controlled-server fixture holds a newly advertised v4 output name until independently releasing its exact match, wildcard match, nonmatch or removal. For matching outputs it also holds acceptance of the real exported DMA-BUF. It repeats every case at both replacement acknowledgement boundaries.

The fixed-crop diagnostic compares the native two-stage thumbnail to bounded sinks that consume the complete source and retain the configured rectangle, a phased compact RGB sink, an in-place RGB-to-RGBA expansion inside the final mapped output, and a lazy cropped control. It uses the generated assets from the source-quality check, plus a deliberately truncated JPEG. The lazy control demonstrates why a pipeline that only requests the visible region can accept damaged trailing pixels.

```sh
cc -O2 -g -std=c23 -fsanitize=address,undefined -pthread "$repro/fixed_pack_proof.c" $(pkg-config --cflags --libs vips) -lm -o "$out/fixed-pack-proof"
"$out/fixed-pack-proof"
cc -O3 -std=c23 -pthread "$repro/fixed_decoder.c" $(pkg-config --cflags --libs vips) -lm -o "$out/fixed-decoder"
"$python_bin" "$repro/fixed_crops.py" --exe "$out/fixed-decoder" --output "$out/fixed-controls" controls --fixtures "$quality_fixtures"
"$python_bin" "$repro/fixed_crops.py" --exe "$out/fixed-decoder" --output "$out/fixed-runs" time \
  --first "$photo" --second "$landscape" --cpu 8-11 --threads 4 --repeat 4 \
  --sizes 2560x2880 5120x2880 2304x896 --variants full stream disc rgb compact inplace
```

## Texture upload

Use the same native Vulkan development shell and shader output as the GPU comparison. Keep build, validation, and timing runs separate. The feature probe records RGBA8 sampled-image support for Vulkan 1.4 host image copies and the external host buffer handle capabilities of each adapter.

```sh
python3 scripts/bench-wallpaper/upload.py --phase features --output /tmp/gaybar-upload
python3 scripts/bench-wallpaper/upload.py --phase contract --shaders "$shaders" --output /tmp/gaybar-upload
for phase in guard readiness stream frames plain; do
    python3 scripts/bench-wallpaper/upload.py --reuse-build --phase "$phase" --cpu 12 --shaders "$shaders" --output /tmp/gaybar-upload
done
python3 scripts/bench-wallpaper/upload-phase.py "$gaybar" /tmp/gaybar-wall-static 0
python3 scripts/bench-wallpaper/upload-phase.py "$gaybar" /tmp/gaybar-wall-animated 1
```

The native driver measures renderer initialization, first texture readiness, and two-source switch readiness including allocation, fd reads, submission, fence completion and retiring staging. The output records real Vulkan object bytes, process high-water RSS (KiB), and minor and major faults. Controls cover fresh and reused staging, one-submit batching, overlapping two-submit copies, bounded scanline transfers, anonymous or file-backed host import, and direct linear sampled images. The frames phase runs three regular-material progress points on each pair, including actual GPU timestamps. The last order is a fresh reversed confirmation. The contract phase compares every RGBA byte using explicitly enabled readback. It includes a short second source, retained prior textures, constrained allocation sizes, a rejected second staging lane and a successful retry. The guard phase injects failed fence and idle waits during a real submitted transfer. A declined file-backed host import is reported separately.

The private compositor check finds the normalized inode held by the isolated wallpaper process, truncates that fixture, and hashes the complete output across a public next action. The static case must advance immediately. The animated case must retain the last picture, then recover on the next valid request. Set `--render-node` when a different private render adapter is needed.
## Optical pipeline preparation

The controls run the public KDL frontend on a private GPU-backed Labwc. Each process gets a fresh Mesa disk cache unless a seed directory is explicitly supplied. The presentation probe attaches one standard Wayland feedback request to every real wallpaper commit. The loader probe records the start, end, invoking thread and shader of each actual Vulkan pipeline creation call. PNG fixtures isolate the compiler. Full-size JPEG and TIFF measurements include image discovery, decode, upload and final presentation. Decode and shader disk caches are separate.

```sh
"$python_bin" "$repro/pipeline_controls.py" --package "$package" --baseline-package "$upfront_pkg" --work "$out/optics"
set -- --phase-library "$out/optics/pipeline_phase.so" --set-mode "$mode_helper"
"$python_bin" "$repro/pipeline_cost.py" "$@" --binary eager="$out/optics/eager/bundle/bin/gaybar" \
  --binary demand="$out/optics/demand/bundle/bin/gaybar" --binary post="$out/optics/post/bundle/bin/gaybar" \
  --binary during="$out/optics/during/bundle/bin/gaybar" --repeat 3 --output "$out/phase-selection"
"$python_bin" "$repro/pipeline_cost.py" "$@" --binary full="$out/optics/during/bundle/bin/gaybar" \
  --binary one="$out/optics/one/bundle/bin/gaybar" --binary two="$out/optics/two/bundle/bin/gaybar" \
  --binary four="$out/optics/four/bundle/bin/gaybar" --binary eight="$out/optics/eight/bundle/bin/gaybar" \
  --clear --scenarios immediate --repeat 4 --output "$out/clear-lanes"
"$python_bin" "$repro/pipeline_cost.py" "$@" --binary eight="$out/optics/eight/bundle/bin/gaybar" \
  --binary four="$out/optics/four/bundle/bin/gaybar" --binary two="$out/optics/two/bundle/bin/gaybar" \
  --binary one="$out/optics/one/bundle/bin/gaybar" --binary full="$out/optics/during/bundle/bin/gaybar" \
  --scenarios immediate --repeat 3 --output "$out/tinted-lanes"
"$python_bin" "$repro/pipeline_cost.py" "$@" --binary four="$out/optics/four/bundle/bin/gaybar" \
  --binary two="$out/optics/two/bundle/bin/gaybar" --binary full="$out/optics/during/bundle/bin/gaybar" \
  --binary eager="$out/optics/eager/bundle/bin/gaybar" --scenarios immediate --repeat 3 \
  --clear --fill --extent 5120x2880 --assets "$photo" "$landscape" --duration 500ms --output "$out/optical-5k"
"$python_bin" "$repro/pipeline_cost.py" "$@" --binary four="$out/optics/four/bundle/bin/gaybar" \
  --binary eager="$out/optics/eager/bundle/bin/gaybar" --binary one="$out/optics/one/bundle/bin/gaybar" \
  --scenarios immediate --repeat 3 --clear --seed-cache "$out/phase-selection/immediate-eager-0/cache" \
  --output "$out/warm-optics"
cc -O2 -fPIC -shared "$repro/pipeline_fault.c" -ldl -o "$out/optics-fault.so"
"$python_bin" "$repro/pipeline_recovery.py" --binary "$package/bin/gaybar" --fault "$out/optics-fault.so" --output "$out/optics-recovery"
```

Set `mode_helper` to the compiled Wayland output configuration helper accepting width, height and scale, as in the existing source-switch benchmark. The optical timing runner also supports an already configured private 1280×720 Labwc without that option. Shader/library tools come from the wallpaper Nix derivation. The separate fault shim uses the Vulkan C headers. Each result directory contains per-trial monotonic submit/present records, individual pipeline timing, endpoint progress, process high-water and final RSS, and summaries reporting median and nearest-rank p95.

## Outgoing image blocks and presentation layouts

Run these in the wallpaper development shell, which supplies the shader compiler. Export the preceding revision once, for example `git archive "$old_rev" | tar -x -C "$baseline"`. Without `--baseline` the reference is the candidate built with `-DGB_WALL_RETAIN_OUTGOING=1`, which never releases a block. Each `--images` entry names two decoded output-sized RGBA8 files, such as the presenter's cache entries, and adds a sweep and a lens on them.

```sh
nix develop .#wallpaper --command "$python_bin" "$repro/outgoing_blocks.py" --repo "$repo" \
    --baseline "$baseline" --output "$out/outgoing-blocks" \
    --images 5120x2880 /path/to/a-5k.rgba /path/to/b-5k.rgba --images 2560x2880 /path/to/a.rgba /path/to/b.rgba
```

The driver compiles `outgoing-blocks.c` against each checkout with that checkout's own SPIR-V. Every scenario renders two switches through two alternating present images and hashes each complete readback. The scenarios cover both materials and motions, fractional scales, a tint, shader-side blending, a reveal that float rounding splits into several quads, translucent input outside the contract, and progress that probes the midpoint and restarts, shuffles or turns back, so released blocks come back. The candidate, the retain control, the texture fallback form and a variant without the retained layer descriptor must each match the reference in every frame. The release phase submits three transitions back to back without completion waits. An oracle that shares nothing with the renderer's bookkeeping records the buffers each submission binds and checks every destruction against that submission's fence. The candidate must defer at least one release and record no violation. The same build with its release guard removed must record violations. `summary.json` lists renderer-owned and DRM fdinfo VRAM peaks and what the outgoing image still holds when the reveal ends. Add `--validate` for the Khronos validation layer.

`present-layouts.c` builds like `transition-benchmark.c`. Its `order` mode offers every modifier the driver exports in one sampling tranche, as a compositor's default feedback does, and prints the layouts the presenter would try for each extent with their exported sizes. Its `time` mode renders complete clear sweeps into a present image of each named modifier, alternating the order between repeats, and prints median GPU stage times. The capture stage samples the whole presentation buffer, as a compositor does.

```sh
src=$repo/src
cc -std=c23 -O2 -ffp-contract=off -DNDEBUG -D_GNU_SOURCE --embed-dir="$shaders" --embed-dir="$src/wallpaper/shaders" \
    -I"$src/wallpaper" -I"$src/material" -I"$src" -isystem "$repo/vendor" "$repro/present-layouts.c" \
    "$src/wallpaper/transition.c" "$src"/material/*.c "$src/gpu/feedback.c" "$src/gpu/records.c" \
    $(pkg-config --cflags --libs vulkan libdrm) -lm -lpthread -o "$out/present-layouts"
"$out/present-layouts" order discrete "$node" 5120x2880 2560x2880 3840x2160 1920x1080
"$out/present-layouts" time discrete 5120 2880 a-5k.rgba b-5k.rgba 15 \
    0200000000082305 0200000000082205 0200000000082105
```

## Public service lifetime and preflight

```sh
"$python_bin" "$repro/bar_services.py" --binary "$package/bin/gaybar" --render-node "$node" --output "$out/bar-lifetime"
"$python_bin" "$repro/preflight.py" --package "$package" --output "$out/preflight" --strace "$(command -v strace)"
```

The lifetime fixture exercises private hotplug and renderer-loss histories and records the process owners, file descriptors and memory before and after each change. It needs an unprivileged Labwc session. The preflight fixture invokes the installed CLI, removes unnecessary helpers from its private bundle, stops a child through its real deadline, and checks that it is reaped. Supply `--baseline-package` with the preceding eager build and `--repeat 23 --cpu 4` for paired complete-command timings. For the optical controls, `upfront_pkg` identifies a build which creates the optical pipelines eagerly. The documented `package` is the build being evaluated.
