# Rendering, Skia Graphite Vulkan, per-buffer damage and HDR color management

Gaybar implements one visual and color contract across two isolated rendering backends: **Skia Graphite on Vulkan 1.3** (`gaybar-gpu-prepare`, `src/gpu/`) and **Skia Software F16** (`gaybar-render`, `src/render/`), sharing HarfBuzz shaping, Rust Fontations (`Skrifa` 0.48.0), ICU 79.1 bidi/segmentation, and Fontconfig discovery (`nix/skia.nix`, pinned Skia `43b5507588c2`).

## Renderer selection (`runtime renderer=…`)

- `"auto"` (default): Selects `skia-graphite-vulkan` when the compositor advertises `zwp_linux_dmabuf_v1` (v5+ feedback) and `wp_linux_drm_syncobj_manager_v1` and a compatible Vulkan 1.3 device exists, falling back cleanly to `skia-software-sdr` (unless an output explicitly requires `color_policy = "hdr-managed"`).
- `"skia-graphite-vulkan"` (`--graphite-vulkan`) and `"skia-software-sdr"` (`--software-sdr`): Enforce the requested backend fail-closed.

## Glass and the destination color space

Both workers evaluate the glass material in encoded sRGB. The software path shades a cluster once into premultiplied RGBA8 or uses bounded tiles. Graphite runs the same expressions as an SkSL effect with raw samplers and an sRGB working space. Bright edges use the original wallpaper texel before conversion so the emitted RGB stays within alpha. Skia then composites the resulting surface with the other scene content in the configured destination space. The [Mac comparisons](liquid-glass.md#measured-fidelity) exercise SDR, including the transparent edges. HDR and wide-gamut output transforms have separate tests.

## Fontations + HarfBuzz + SkParagraph text pipeline (`src/render/renderer.cc`)

- **Shaping & caching**: Paragraphs segment by bidi/script/cluster, resolve fallback faces per cluster (carrying variation axes, `opsz`, and COLRv1/bitmap/SVG emoji), and cache `SkParagraph` instances keyed by shaping inputs so width/alignment changes relayout retained shaped runs (`386.4 µs` vs `503.2 µs` full rebuild on `8 KiB` wrapped text). `FcConfigUptoDate` revalidates Fontconfig generations on `gaybar reload`.
- **LCD subpixel antialiasing**: Output subpixel geometry (`gb_surface_subpixel`, accounting for `wl_output` transform) flows through `GSF6` and `GGF4` frames; translucent backgrounds or rotated/incompatible transforms automatically downgrade LCD subpixel AA to linear grayscale coverage to prevent color fringing.
- **Per-output fractional scale (`src/protocol/scale.h`)**: `scale = "compositor"` tracks `wp_fractional_scale_v1` (`N / 120`); positive numeric overrides use exact rationals when equal to a protocol fraction or full `binary64` precision (`85-bit` dyadic product), setting `wl_surface` buffer scale `1` and `wp_viewport` 24.8 source crops + logical destination sizes while sizing glyphs at exact physical `ppem`.

The LCD painter uses one physical RGB coverage image and a single linear-light blend. The mask keeps its channel identity on wide-gamut working surfaces. Large visible runs use bounded tiles. Qualified opaque module text uses the same painter.

## Persistent layout state, `GSP2` incremental patches and pre-snapped rendering (`src/render/service.c`, `visual_private.h`, `src/gpu/live.c`)

Both `gaybar-render` (CPU Skia) and `gaybar-gpu-prepare` (Graphite Vulkan, routing scene commands through `gb_render_service_execute`) share the same persistent layout and incremental patch pipeline:

- **Cross-revision `gb_geometry_state`**: Each active scene retains one `gb_geometry_state` (and its underlying `gb_layout_ctx`) across revisions, reconciling live topology by stable `source_id` so firewall watermarks, hysteresis variants, compiled knot schedules, and active subpixel followers survive revision changes without rebuilding untouched subtrees.
- **Inline scene patches.** When pixel assets and embedded `GWP1` subtrees are unchanged, `GSP2` carries text, background, visual, scroll and follower changes over `GBW4`. Its 40-byte header identifies the scene and base revision. Each follower operation names the exact follower box, target box and time constant. Box zero is a valid target and `UINT64_MAX` detaches. At each display refresh, `gb_geometry_step_followers` visits the active followers once and advances their subpixel positions without a layout solve. CPU Skia and Graphite Vulkan use the same patch protocol.
- **Pre-snapped integer physical coordinates & full-vs-partial parity**: `gb_paint_prepare` attaches pre-snapped integer physical boxes (`gb_layout_phys_box`) from `layout.c`'s shared-edge Barrett / `binary64` snapper, and `gb_visual_prepare` consumes them directly (`gb_paint_frame_op_phys`) across CPU Skia and Graphite Vulkan. Adjacent boxes share exact integer physical edges (zero fractional seams), axis-aligned fills qualify as `integral_fill` without `+1 px` AA expansion or clip-edge coverage drift, and partial redraws maintain exact pixel parity with full redraws.
- **Unconditional `sp120` region trailers (`GB_RENDER_REGIONS`)**: `gb_paint_prepare` extracts clipped outward `input_rects_sp120` and inward `corner_radius`-inset `opaque_rects_sp120` in one pass, and every rendered `GSF6`/`GGF4` frame reply unconditionally appends them (`12 B` footer + `16 B` `sp120` rects, with `INPUT_OVERFLOW`/`OPAQUE_OVERFLOW` safety flags) for single-commit atomic Wayland staging.

## Dyadic damage history and adaptive GPU repaint (`src/render/damage.c`, `src/gpu/repaint.h`)

Wayland defines `wl_surface.damage_buffer` relative to the currently displayed surface (`surface_seq`), whereas a recycled SHM or DMA-BUF slot holds an older generation (`buffer_seq`):

- **Visual diff & antialiased footprint closure (`src/render/visual_private.h`)**: Paint streams diff unchanged prefixes/suffixes and match middle draws via unique-key LIS; pre-snapped `integral_fill` boxes clip cleanly to exact integer damage rects while non-integral, rounded, and text `SkPicture` ink bounds round outward (`+1 px` AA margin) and expand across overlapping draws in at most three linear passes so partial clipping never alters antialiased edge coverage by `1` LSB.
- **Logarithmic dyadic history**: Each scene retains at most two `8`-rect half-open covers per dyadic level, repairing any older recycled buffer accurately and falling back to full-target repaint across epoch resets.
- **Online GPU path selection**: Discrete and integrated GPUs differ on whether partial rectangle blits beat full working-surface refresh. `gaybar-gpu-prepare` times completed DRM sync-file fences (`SYNC_IOC_FILE_INFO`) across `3` trials per `(cmd_count_log2, area_fraction)` class and selects the lower-median path per output, re-probing exponentially (`64, 128, ...` frames).

## Managed SDR/HDR color (`wp_color_manager_v1` v3+, `src/wayland/color_private.h`)

| `color_policy` | Sample encoding & compositor contract |
|---|---|
| `"auto"` (default) | Uses `sdr-managed` when `wp_color_manager_v1 >= 3` is advertised, else `compositor-default` |
| `"sdr-managed"` | Fail-closed IEC 61966-2-1 sRGB / BT.709 / D65 (parametric or sealed `588 B` LCMS2 ICC profile, relative colorimetric intent) |
| `"hdr-managed"` | Fail-closed Graphite HDR: prefers extended linear F16 (`linear-bt709-203` at `203 cd/m²` diffuse white or `windows-scrgb` at `80 cd/m²`), else highest-precision admitted `bt2100-pq` (`RGBA16` UNORM / F16 / 10:10:10:2, perceptual intent) |
| `"compositor-default"` | Core Wayland surface with no color-management role |

- **Linear-light working canvas & PQ16 codebooks**: Working canvases blend premultiplied linear light; output shaders (`src/gpu/output_signal.h`) unpremultiply, apply exact transfer functions, premultiply in electrical space, and round ties-to-even. `GPI1` HDR artwork decodes cICP/ICC/HLG PNGs to BT.2020/PQ16 (`src/media/pq_inverse_gen.cc`), expands PQ16 via a `512 KiB` `binary64` codebook (`src/render/pq_table_gen.cc`) with x86 SIMD / AArch64 NEON+FP16 round-to-odd -> F16 conversion (`src/render/pq_precise.h`), and tone-maps HDR art onto SDR bars via Skia's Reference White TMO.

## Explicit DRM syncobj ownership, byte-budget admission and `VK_ERROR_DEVICE_LOST` recovery

- **Direct DMA-BUF + DRM timeline sync (`src/gpu/vulkan.cc`, `src/app/graphics.c`)**: Per-output `render_node` and `sample_node` intersect with `zwp_linux_dmabuf_feedback_v1` tranches. Each slot owns independent acquire and release `wp_linux_drm_syncobj_timeline_v1` timelines; a slot is writable only after **both** GPU completion and compositor release signal on its multishot `eventfd`. Matched desktop confirmation against `VkSwapchainKHR` confirms identical VRAM/RSS with **`-6.3%` full / `-3.5%` partial** lower CPU submit latency.
- **Multi-display `--gpu-bytes` admission (`src/gpu/admission.h`)**: Reserves replacement headroom (`P + S + max(M, S) <= budget`) and dynamically downgrades/upgrades peer precision tiers on monitor hotplug/unplug without dropping attached buffers.
- **Device-loss recovery (`src/gpu/live.c`)**: On `VK_ERROR_DEVICE_LOST` or failed submission fences, affected slots and device caches retire cleanly while WAMR providers (including `linux-rv64.wasm`) keep running, recreating a fresh Vulkan device/recorder and repainting affected bars at their configured policies (`gaybar check --gpu-buffers --present-test-frame`).
