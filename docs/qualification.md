# Layout, text, configuration and glass qualification

Measurements were taken on November 27, 2026 on a Ryzen 9 9950X3D with Linux 7.3.1, the performance CPU governor, and the repository’s pinned Nix dependencies. The CPU runs used core 0, Clang 21.1.8 and release optimization. Each control and candidate ran separately. GPU reference measurements used a Radeon RX 9070 XT with RADV from Mesa 26.1.8. These are measurements of the workloads below.

## Configuration

The configuration benchmark reads the source once. Each timed operation parses it, type-checks the schema, compiles module and layout declarations, publishes and seals a memfd, maps the result through the normal supervisor entry point, closes the fd and destroys the mapping. The figures exclude reading the configuration from disk, process startup and module preflight. Six runs rotated the candidate order. Each run discarded 20 warmups and recorded 200 operations. Entries are medians of run percentiles, in microseconds.

| Shipped template | Original TOML p50 / p99 | KDL with section writes p50 / p99 | Delivered KDL p50 / p99 |
|---|---:|---:|---:|
| Minimal | 30.82 / 39.06 | 22.94 / 30.56 | 19.83 / 28.91 |
| Default | 182.03 / 207.68 | 111.57 / 132.53 | 111.58 / 131.00 |
| MPD | 293.02 / 317.62 | 169.02 / 189.10 | 168.99 / 189.67 |

The TOML control was built from `00ae44e` with its original Rust parser and declaration compiler. The KDL controls used the same semantic fields. Comparing the prepared typed values of all four built-in templates found the intentional singleton spelling of provider import lists as the only structural change. The compiler resolves both forms to the same imports. Across the six default-template runs, delivered p50 ranged from 111.30 to 112.22 µs and original p50 from 181.08 to 182.83 µs.

The default KDL template occupies 18,200 source bytes and produces 31,448 typed bytes in a 60,592-byte sealed declaration file. The original default used 15,669 source bytes, 31,544 typed bytes and a 58,144-byte file. Both retain the complete original source for diagnostics. The minimal template’s sealed file shrank from 9,872 to 9,728 bytes. These are file lengths, independent of process RSS.

The KDL reader decodes scalars with byte spans and reduces completed child groups directly into the typed image. The normal process leases the compiled image. A count of kernel calls on the default template found 34 writes per publication in the section writer and one vectored write in the delivered writer. Vectored publication improved the minimal case. The two KDL writers had nearly equal median latency on larger templates. A bounded scratch buffer normalizes native records, and larger batches and short writes use the same path.

The official KDL corpus at `89c1087d5e7f530de328f18b6a0fad54ca8ea227` yielded 243 matches against expected documents and 95 rejected invalid documents. The native suites additionally cover duplicate properties, source spans, large integers, quota failure, deep nesting, short writes, interrupted publication, and rejected reloads. [Configuration guide](configuration.md) · [KDL corpus](https://github.com/kdl-org/kdl/tree/89c1087d5e7f530de328f18b6a0fad54ca8ea227/tests/test_cases).

## Text, layout and modules

The text benchmark exercises `gb_renderer_execute` on opaque 128 × 32 and 480 × 32 surfaces with Noto Sans at 18 logical pixels. The same C driver was linked against the original and current scene libraries. Six alternating runs used 40 warmups and 1,000 samples per case. Entries are medians of run percentiles, in microseconds.

| Text draw | Original p50 / p99 | Delivered p50 / p99 |
|---|---:|---:|
| Clock with grayscale coverage | 11.12 / 14.25 | 11.00 / 14.21 |
| Clock with LCD coverage | 34.62 / 41.81 | 15.74 / 20.53 |
| Media title with grayscale coverage | 32.75 / 38.93 | 32.69 / 39.61 |
| Media title with LCD coverage | 135.99 / 151.24 | 47.63 / 56.47 |

One bounded, physical RGB mask supplies a linear-light Skia blend. The original LCD path expanded each mask into two F16 images on the CPU. The six delivered LCD title medians ranged from 47.18 to 51.39 µs. Font shaping, fallback, source subpixel orientation, destination color space and the opacity requirement remain part of the rendering contract. A translucent glass surface uses grayscale text coverage. [Rendering and color](rendering-and-color.md).

The existing native layout engine compiles container operations, preserves stable node identities, and snaps shared edges at fractional scale. On the 120-node harness, the final cold solve measured 2.07 µs p50 and 2.57 µs p99, with 28,352 bytes retained. Across 10,000 incremental ticks, 85.3% of changes stopped at a layout firewall. The median was 30 ns and p99 was 892 ns. The 43,692-frame resize sweep averaged 1.08 µs. These are layout timings. The full render and compositor have separate costs. The layout measured in that run had 16 simultaneous follower slots. The current follower measurements appear below. [Layout and styling](scene-and-styling.md).

Animation admission records whether an image has follower styles or scrolling-text candidates. Stable ticks reuse overflow measurements and retain the scrolling records in lookup order. Inline text patches preserve a content revision when the input bytes match. A replacement snapshot can preserve the scrolling phase through an exact text and style comparison against its still-leased predecessor. Reconciliation releases obsolete follower slots before binding new node identities. Wasm widget images validate their GWP1 hierarchy, draw records and strings at the admission boundary. Measurement and rasterization then read the leased, validated storage. Pixel fixtures exercise nested rounded clips, disjoint clips and re-entry into a previous clip branch. [Module ABI](runtime-abi.md).

## Linux workspace and provider widgets

The real RV64 guest generated 9,890 independently styled text runs on a 240 × 52 terminal. The presentation produced 19,781 draw commands including the cursor. The previous 8,192-command ceiling rejected that screen. Admission now checks the exact wire length, node relationships, command geometry, and referenced UTF-8 intervals. An independent scalar decoder agreed on all 100,000 generated sets of ranges, including overlaps and malformed bytes outside the selected ranges. [UTF-8 validation library](https://simdutf.github.io/simdutf/)

Views with identical source, row and drawing options share their encoded screen. Distinct widths and styles keep their own projections. Moving the cursor reuses the drawing records and updates the root dimensions and caret in a new, independently owned snapshot. The contiguous paint format still requires a byte copy for each distinct projection on a cursor update.

The workspace regression exercised a failed save while the guest was running, copied the same scrollback again, successfully restored a 218,018-byte clipboard byte for byte, and drove a shell on the subsequent boot. An automatic-start replacement also requested services during initialization. The test verified restore completion before publication and acquired the disk after handoff. This checkpoint contains the terminal and clipboard. The guest boots a fresh CPU and RAM image using its persistent ext4 disk. [Workspace behavior](providers-workspace.md) · [Ghostty snapshot writer](https://lib.ghostty.org/vt/guide-snapshots.html)

An independent pixel comparison covered 30 complete targets with mixed fonts, styles, widths and raster scales. All 15,802,368 RGBA bytes matched across the original and optimized painters. The renderer retains up to sixteen repeated short paragraphs for the duration of a subtree draw. SkParagraph handles shaping, fallback and decorations. The painter supplies the origin and color for each draw. [SkParagraph interface](https://skia.googlesource.com/skia/+/refs/heads/main/modules/skparagraph/include/Paragraph.h)

On November 29, the widget benchmarks ran on logical CPU 4 of the Ryzen 9 9950X3D with the performance governor, Linux 7.3.1, Clang 21.1.8, release optimization and the pinned Noto font configuration. After comparing uncached shaping, first-use retention for up to eight bytes, and second-use retention for up to 256 bytes, the confirmation ran each of the matched control and delivered builds three times in rotating order. Each process discarded four warmups and measured 64 operations per case. Tables give the medians of the three run percentiles. At this sample count the per-run p99 is its slowest observation.

| Full software paint, milliseconds | Cache disabled p50 / p95 / p99 | Delivered p50 / p95 / p99 |
|---|---:|---:|
| 80 × 24, repeated 80-byte rows | 0.829 / 0.834 / 0.844 | 0.761 / 0.767 / 0.787 |
| 160 × 36, repeated one-byte cells | 22.20 / 22.25 / 22.33 | 7.43 / 7.45 / 7.46 |
| 240 × 52, repeated one-byte cells | 48.05 / 48.33 / 51.02 | 16.08 / 16.21 / 17.82 |
| 160 × 36, distinct four-byte runs | 14.16 / 14.19 / 14.22 | 14.10 / 14.15 / 14.17 |

The driver times the entire `gb_renderer_paint` call on a prepared scene and hashes the finished target. Every build produced the same four hashes. The synthetic 240 × 52 case paints 24,960 foreground and background commands. Its delivered run medians ranged from 16.07 to 16.10 ms and its run p99s ranged from 16.12 to 19.23 ms. Peak process RSS from GNU time was 42,852 KiB in each control run and 42,872 KiB in each delivered run. Geometry preparation, guest execution, Wayland submission and compositor presentation are outside this timer.

| Complete GWP1 admission, microseconds | Per-range scalar p50 / p95 / p99 | Delivered p50 / p95 / p99 |
|---|---:|---:|
| 4,096 ordered one-byte ASCII draws | 21.88 / 22.16 / 29.05 | 22.00 / 22.36 / 25.39 |
| 1,024 overlapping ranges in 64 KiB of UTF-8 | 38,131 / 39,546 / 39,841 | 8.18 / 8.23 / 8.26 |
| Same ranges with an unused invalid byte | 38,081 / 39,093 / 43,870 | 11.92 / 12.05 / 16.47 |

The admission timer includes header, node, command and text checks, and any temporary allocation and release. All three cases fit the earlier admission limits. The ordered ASCII case needs no text index. For overlapping ranges the validator can check the storage once and verify range boundaries. If the storage includes malformed bytes, it validates the referenced regions so unrelated bytes can remain unused. Whole-process peak RSS was 11,600 KiB for the scalar build and 12,256 KiB for the delivered build. Those figures include code and loaded libraries.

The paint control uses the same renderer with short-run retention disabled in the provider draw loop. The scalar validation control uses the pre-audit node and command checks and calls `gb_utf8_portable_prefix` on each referenced string. Both controls use the same benchmark driver and inputs. [Benchmark source](../tests/helpers/text_bench.c)

An unrelated Makefile edit previously changed the AOT adapter identity and forced recompilation of unchanged Wasm. Independent x86-64 and AArch64 Nix builds now produce the same identity within each architecture after that edit, even with different installation paths and build seeds. A warmed compiler served its artifact with its code-generation library removed. Changes to the compiler, adapter or code-generation options changed the cache key. The cold loader rejected a deliberately mismatched adapter. Native object identity omits debugging sections, and GCC LTO uses a stable per-input seed for its IR symbols. [GNU object-copy semantics](https://sourceware.org/binutils/docs/binutils/objcopy.html) · [GCC compilation seeds](https://gcc.gnu.org/onlinedocs/gcc/Developer-Options.html)

Clang can finish writing a header dependency list after its object. Treating that timestamp as a change rebuilt all 14 compiler objects on a second identical Make invocation. The build now reads existing header relationships and regenerates a missing list with its owner. The regression exercises unchanged builds, deleted dependency metadata, relocation, changed compiler input and reversal. [Build regression](../scripts/check-compiler-identity.sh)

## GPU material

[Golden Gate comparison and reproduction](liquid-glass.md#measured-fidelity) covers the current bar renderers and the two stages of the macOS 27.3 material. The following historical timings and measurements use the earlier macOS 26.6.1 reference verifier.

### Archived Vulkan verifier

The verifier reads the reference backdrop and independently compiles geometry, uniforms and draw order from the application-supplied material inputs. It compares the prepared graph and rendered output with each saved QuartzCore fixture. Across all twelve fixtures, all 1,804,672 blur-pyramid bytes matched. The final frames had 149,155 differing channels among 12,902,400, including unaffected background. Of those, 116 differed by more than seven codes. Maximum errors and intermediate distance-field comparisons are reported by material. [Material results and runnable examples](liquid-glass.md).

The complete-frame GPU benchmark restores the source, discards 16 warmups and collects 128 Vulkan timestamp samples. The timestamps bracket material execution. The full owned-image operation also includes CPU planning, image fitting, upload, readback and delivery of a Wayland buffer. Warm hits reuse the published pixels.

In the earlier default-derivative build, the largest final divergence occurred near the join of the dark active merged panes. Replacing both native distance fields with the saved Metal intermediates reduced the count of final channel errors above seven codes from 36 to two. The worst fell from 28 to 23 at the same pixel. Explicit round-to-nearest-even for FP16 left the final maxima unchanged. A round-toward-zero control missed 580 samples at the regular-light capture stage.

On November 29, ordinary and explicit coarse Vulkan derivatives produced the same 150,516 differing channels on the discrete GPU. Using fine derivatives throughout reduced that count in every fixture and brought the overall maximum from 28 to 19. The dark active group improved from 28 to 18, while the light active group increased from 17 to 19. Those two groups determine the overall maxima. The integrated GPU independently reproduced every discrete-GPU frame hash. The saved capture, blur pyramid, and host parameters were unchanged by derivative selection. Both cropped and full material recordings ran under Khronos Vulkan validation.

On November 28 the portable UNORM8 blur was compared with the preceding native-filter implementation on the same RX 9070 XT. Seven randomized runs per build and scene used 16 warm-up pairs and 128 measured timestamp pairs per run. In the original shader comparison, reusing geometry with a new backdrop, the median of run p50s went from 37.36 to 38.88 µs on a 1280 × 36 four-pane bar, from 53.84 to 56.04 µs on a 5120 × 72 four-pane bar, and from 43.44 to 51.68 µs on a 640 × 420 single-pane menu. The corresponding run p99 medians went from 37.76 to 39.24, 54.36 to 56.52, and 44.68 to 52.92 µs. Each build produced the same final pixels on these three inputs. Across the separate nineteen-level QuartzCore archive, mismatched channel counts fell from 11 to zero on the discrete GPU and from 8,588 to zero on software Vulkan.

Seven alternating RX 9070 XT runs then compared the preceding and delivered shaders on two archived, cropped scenes. Each run used 16 warmup pairs and 128 measured GPU timestamp pairs. In the original shader comparison with geometry reuse, the median of run p50s went from 49.32 to 49.48 µs for the regular light active pane and from 46.24 to 46.08 µs for the dark active group. The respective p99 medians went from 50.20 to 50.36 µs and from 46.68 to 46.76 µs. The group's delivered run p50 ranged from 25.52 to 46.28 µs. These timings cover the on-GPU material work after source restoration. The measurable reduction in owned-image delivery latency occurs in a separate operation below.

## Output-aligned wallpaper sharing (superseding historical backdrop pool)

Earlier builds spawned a separate `gaybar-glass-background` daemon that re-decoded a per-bar image path into an SHM `wl_subsurface` pool (`16.97–17.15 µs` warm IPC hit, `0.78–0.90 ms` unchanged reload). Docked bars now bind the promoted `gb_wall_cache` descriptor directly in `gaybar-render` or `gaybar-gpu-prepare` through `GSB1`. Each worker caches the blur pyramid for the output-aligned crop around the glass. Hover reuses the crop. A press can change the crop as the control grows. A new wallpaper, placement or sampling grid can also trigger a fresh capture. Transparent gaps between capsules remain on a single `wl_surface`.

### Moving wallpaper behind a docked bar

A private headless labwc 0.20.2 session used the RX 9070 XT, Vulkan, a 5120 × 2880 output at 60 Hz and 1× scale, the release GCC 16.2 build and a 36-point Graphite bar. The test used the two [wallpaper fixtures](../scripts/bench-wallpaper/fixtures/), a 2.4-second clear light sweep, and regular dark bar glass at `tint_amount=0.4` with `interactive=view`. The packed 5120 × 56 RGBA8 region contains 1.09 MiB per update including the optical margin. The whole image would contain 56.25 MiB. Both figures describe pixel payload only.

Before the materialization change, two selection runs per path, ordered direct, staged, transfer and then reversed, measured the time from the wallpaper frame callback to the following paired bar attachment in `WAYLAND_DEBUG=client`. Median times were 2.39–2.58 ms for the shared DMA-BUF, 2.54–2.55 ms for the same compute dispatch with local staging and a CPU copy, and 2.62–2.78 ms with transfer-only presentation and CPU channel conversion. The first two ranges overlap. Direct sharing removes the host copy and lets the presenter continue without waiting for the GPU. The staged paths remain available when the device or modifier requires them.

A second comparison kept direct sharing and endpoint pairing on both builds. It compared the previous fixed material and end fade against [the SwiftUI material response](liquid-glass.md#wallpaper-motion). The runs used the release Nix packages and a fresh Gaybar process per run in the same private compositor. The order was current, previous, previous, current, current, previous. Each interval starts at the wallpaper frame callback and ends at the next matched bar attachment request.

| 2.4-second sweep | Pairs per run | Median across frames in each run | 95th percentile | Maximum |
| --- | ---: | ---: | ---: | ---: |
| Previous end fade | 144 | 2.34–2.48 ms | 3.92–4.03 ms | 4.81 ms |
| Materialization | 149 | 2.25–2.28 ms | 3.31–3.36 ms | 3.62 ms |

The current build’s paired wallpaper and bar attachment requests were 10 µs apart at the median in each run, with a maximum of 63 µs. These are client submission intervals. They exclude decoding, pipeline startup and compositor scanout. The small sample and different optical workloads limit comparisons. An earlier set of development runs included a 12.72 ms callback-to-attachment outlier. Separate [live pixel checks](liquid-glass.md#replay-the-mac-comparison) exercise the moving boundary and both endpoints.

## Popup presentation

On November 28, before the automatic backdrop policy changed, a private stock Niri 26.04 session on Weston 16 ran the MPD template at 5120 × 850 with UI scale 2. A virtual pointer opened and dismissed each popup five times in each of three fresh sessions per build. The test used the active MPD server and Steam StatusNotifierItem. The interval starts at the monotonic button timestamp and ends at the compositor's presentation timestamp for the populated popup buffer.

| Popup | Previous median | Delivered median | Previous p95 | Delivered p95 |
|---|---:|---:|---:|---:|
| MPD | 252 ms | 84 ms | 280 ms | 85 ms |
| Calendar | 258 ms | 77 ms | 276 ms | 77 ms |
| Steam menu | 511 ms | 118 ms | 545 ms | 134 ms |

The previous build configured a smaller initial Steam surface in 11 of 15 openings. The delivered build used the populated dimensions on the first configure in all 15. A separate control clicked three positions along the music pill at UI scale 2. Each popup's horizontal midpoint followed the initiating pointer coordinate. The transport tests also cover reversed menu replies, invalidation during opening and native-menu fallback.

## MPD artwork and popup

Two 137-second private bar sessions watched the same paused song through a transparent Unix-socket proxy. The previous provider started reading the 76,543-byte cover at 0.1, 60.6 and 121.5 seconds. It issued 30 `readpicture` commands and the renderer imported the image three times. The delivered provider issued one command and the renderer imported the image once.

A private MPD served a FLAC with a 1,772,768-byte embedded PNG. Across four starts of each build with a 256 KiB MPD output buffer, the original and the explicit 8 KiB control each issued 217 picture requests. The negotiated window required seven. With MPD's standard output-buffer setting, one response supplied the whole PNG. The Wasm provider used four 64 KiB pages in that run. The image broker accounts separately for the encoded upload and decoded raster.

With the fixture playing, the music provider published zero revisions in a 3.4-second closed-popup window, four in an open-popup window, and zero after dismissal. The bar and open popup shared one renderer import. A virtual pointer exercised play, pause, previous, next, both volume buttons and both wheel directions on the private daemon. [MPD provider and artwork behavior](providers-mpd.md)

## Wallpaper transitions and stock-compositor materials

The wallpaper GPU comparison alternated the baseline revision `acecadf74225778d57e51bedd0d7739cd457a0a7` and Gaybar on the same RADV device, input bytes, dimensions and motion. Five process runs per cell supplied 595 warm frame samples. The counter interval begins at the scene prelude and ends after the material draw. The table gives median / p95 in milliseconds. Each GPU ran both fixtures. These offscreen intervals exclude the compositor.

| Device and optical workload | Reference | Gaybar |
|---|---:|---:|
| RX 9070 XT, 2560 × 2880 clear sweep | 1.285 / 3.458 | 1.274 / 3.462 |
| RX 9070 XT, 5120 × 2880 dark tinted regular lens | 4.317 / 7.536 | 4.306 / 7.531 |
| Integrated Raphael, 2560 × 2880 clear sweep | 56.570 / 180.868 | 55.739 / 180.806 |
| Integrated Raphael, 5120 × 2880 dark tinted regular lens | 218.207 / 365.245 | 216.478 / 365.335 |

At 5K the integrated GPU exceeded a 60 Hz frame interval. The compositor advertised the discrete GPU on this desktop. Selecting its DMA-BUF sampling device keeps the expensive optical draws and compositor import on the same device. With two opaque fixtures at native 1280 × 720, 61 complete RGBA frames for each of the sweep and lens matched the source renderer byte for byte, including its dark tint. The decoder’s separate alpha and color-profile tests cover translucent input. Validation reported zero Vulkan errors. Each change between consecutive images fell inside the announced surface damage. Over 60 changes the sweep covered 30,859,920 pixels and the lens 31,385,532 pixels, compared with 55,296,000 pixels for whole-output damage. The damage test checked both reused presentation buffers. The packaged shader compiler emitted the qualified SPIR-V 1.6 modules. [Reproduction and input fixtures](../scripts/bench-wallpaper/README.md) · [Extraction provenance](../src/wallpaper/ORIGIN.md).

On stock niri at 1.25×, a 1024 × 640 logical output received a 1280 × 800 buffer. Stripe contrast, measured as the difference between bright and dark samples inside a pane, fell from 176 to 2 with native blur. A face-only popup gave 70 and dismissal restored 176. The 200 × 60 popup had its own rounded region. At rest, 30 changes in an underlying wallpaper produced zero additional bar commits. Four provider content changes required four buffer attachments and zero new blur regions. Four changes in pane geometry required four regions with 406 rectangle additions. The dense fixture checked 29,696 covered surface cells across 928 panes. [Native benchmark](../scripts/bench-native-material/README.md) · [Stock niri and popup checks](../scripts/check-glass-session.py).

The native blur cost comparison used an integrated GPU at 1280 × 800, Weston and stock niri, with a niri layer rule selecting the changing background layer (`xray false`). Across 1,800 changing-wallpaper frames, native blur added a median 0.256 ms compositor GPU time for three panes (paired 95% interval 0.250–0.263 ms) and 0.419 ms for the dense fixture (0.412–0.423 ms). Corresponding CPU differences were 0.073 and 0.129 ms. In 60 cold-start blocks the dense mask added 2.780 ms until presentation (1.396–2.976 ms). Gaybar incurred the region-construction cost when the pane geometry changed. A stationary bar submitted zero new frames. The protocol leaves the filter implementation to the compositor. [Benchmark workloads and environment](../scripts/bench-native-material/README.md).

The quota comparison uses full directory inventories as the control. With 512 mixed publications and 29 descendant directory mounts, full versus incremental accounting took 125.90 versus 20.72 ms on ext4 and 93.57 versus 14.68 ms on tmpfs. For six 5K insertions the corresponding totals were 48.04 versus 47.61 ms on ext4 and 95.19 versus 96.27 ms on tmpfs. The production path rebuilds after lost notification authority and treats regular-file mounts as occupied capacity. Thirty mount tests exercised five topologies, two filesystems and three accounting strategies. [Quota controls](../scripts/bench-wallpaper/quota.py) · [Mount and publication checks](../scripts/bench-wallpaper/quota_mount.py).

A shared writable mapping changed a previously displayed wallpaper with unchanged size, inode, mtime and ctime. Verification uses native fs-verity for immutable files and BLAKE3 for ordinary bytes. A new render identifies the exact snapshot passed to the decoder. On ordinary ext4 under a 48 MiB memory limit with swap disabled, a private filesystem-backed capture completed a 128 MiB input. A memory-only copy was killed by the cgroup. An ENOSPC test on Linux 6.18.60 reached the next available disk-backed temporary filesystem. [Source history and inter-stage checks](../scripts/bench-wallpaper/source_content.py) · [Methods and Linux 6.18 storage controls](../scripts/bench-wallpaper/source-methods.md).


Two complete output-raster checks ran 29 cases apiece at 2560 × 2880 and 5120 × 2880. The sources included profile-tagged alpha, high-depth gradients, a monochrome raster, WebP, vectors, rotated images and independent crop references. A rejected first image on either of two connected outputs left both incumbent colors visible. A subsequent valid replacement committed both new colors. The test also exercised output addition or removal between preparation and publication, and exit of the incumbent during replacement. [Wallpaper harnesses](../scripts/bench-wallpaper/README.md).

The decoder comparison ran 72 processes, crossing the two real output extents with JPEG or TIFF, full source or decoder-selected thumbnail, and one, two or four image threads. At four threads the full-source JPEG medians were 569 and 576 ms. The source-thumbnail control took 563 and 574 ms. Full-source TIFF took 538 and 543 ms, alongside 534 and 543 ms for the control. All prepared RGBA hashes matched for these two opaque sources. The full-source pipeline also passed the high-depth, profile, transparency and WebP controls.

The following earlier decoder-selection measurements predate selective pipeline preparation and encoded-source receipts. They used the RX 9070 XT, CPUs 8–11, the 8384 × 3600 JPEG and the 9000 × 3500 TIFF. Each cell compares three newly started workers with empty decoded caches and warm source file pages. Each worker then submitted seven cached switches. Times run from process start or switch request until Wayland buffer attachment. The compositor scanout interval is outside those measurements. Cold p95 is the maximum of three observations. Each entry gives p50 / p95 in milliseconds.

| Operation | Earlier pipeline, portrait | Full-source pipeline, portrait | Earlier pipeline, 5K | Full-source pipeline, 5K |
|---|---:|---:|---:|---:|
| Start to first JPEG | 2224 / 2230 | 2230 / 2234 | 2236 / 2251 | 2226 / 2228 |
| First TIFF switch | 537 / 539 | 533 / 536 | 550 / 555 | 549 / 551 |
| Cached switch | 10.96 / 12.25 | 10.94 / 11.62 | 20.68 / 23.12 | 20.68 / 21.18 |

The full-source workers had median process peak RSS of 436 MiB and 466 MiB at the two extents. All twelve idle observations accumulated zero scheduler ticks and zero surface attachments in one second. The observations recorded 12 threads and 23 open descriptors. [Whole-worker and decoder commands](../scripts/bench-wallpaper/README.md).

Each decoder result records the exact content digest, extent, fit and crop that produced its pixels. The receipt stays pending until the renderer completes the endpoint, including a first frame held for handoff. A reloaded playlist preserves the occurrence independently of the image bytes, including across hard links and atomic replacement. A decoded-cache hit issues zero libvips calls.

On 15,072,200-byte JPEG and 94,528,224-byte TIFF inputs the cost of verifying ordinary mutable sources is measurable. At 2560 × 2880, the previous metadata-only policy and exact checks took 3.38/4.12 and 6.15/16.86 ms median/p95 for warm switches. At 5120 × 2880 the corresponding values were 5.49/6.44 and 8.65/18.64 ms. Each policy ran three fresh worker/cache lifetimes per extent, with 21 alternating warm switches. Both produced the same two decoded hashes on unchanged files. Only the exact policy detected the completed mapped edit in the independent mutation check. [Complete switch benchmark](../scripts/bench-wallpaper/switch_cost.py).

Fixed low, center and high cover crops were checked against complete-source rasterization, a lazy crop, cropped tile sinks, a separate compact RGB buffer and in-place expansion inside the final RGBA mapping. A lazy crop accepted a JPEG with a damaged tail outside the requested rectangle. The complete-source sinks rejected it. The selected sink verified 57 pixel and recovery cases and 131,104 guarded RGB expansions under ASan and UBSan. At 2560 × 2880 its median elapsed time and peak RSS on the JPEG changed from 571.78 ms and 262.93 MiB to 560.22 ms and 234.48 MiB. On TIFF the corresponding results were 538.14 ms and 264.09 MiB to 539.82 ms and 229.86 MiB. At 5120 × 2880 the JPEG medians changed from 573.65 ms and 263.04 MiB to 564.67 ms and 255.04 MiB. TIFF changed from 543.22 ms and 264.05 MiB to 538.64 ms and 251.07 MiB. All 294 timed processes produced the same pixel hashes as their matched controls. [Crops and expansion checks](../scripts/bench-wallpaper/README.md)

At 5120 × 2880 the renderer compared texture readiness through staging release across fresh, retained, batched, striped and directly sampled allocations. Vulkan 1.4 sampled-image host copies were unavailable on the two hardware drivers. Both accepted the anonymous external-host-memory control and declined imports of the actual file-backed RGBA mappings. Two reusable scanline staging slots produced the following results. Peak explicit Vulkan allocation includes the target used by the measurement. The GPU frame timings above separately measure sampling with those textures. [Upload and fault controls](../scripts/bench-wallpaper/upload.py)

| Device | First texture, previous → selected p50 | Animated switch, previous → selected p50 | Fresh switch p50 / max | Peak Vulkan bytes, previous → selected |
|---|---:|---:|---:|---:|
| RX 9070 XT, 4 MiB slots | 8.47 → 3.83 ms | 16.18 → 5.69 ms | 5.70 / 6.00 ms | 239,861,760 → 189,235,200 |
| Integrated Raphael, 1 MiB slots | 10.52 → 4.35 ms | 25.31 → 9.68 ms | 9.72 / 9.80 ms | 240,107,520 → 183,214,080 |

Truncating the exact cached inode held by the private presenter left immediate switching usable. An animated switch retained the incumbent framebuffer hash and recovered after restoration of the source. A paired failure of the fence and idle waits previously triggered Vulkan validation on destruction of an in-flight buffer. With completion ownership retained, both adapters ended the same history with zero pending fences, live allocations or validation errors. [Live source failure check](../scripts/bench-wallpaper/upload-phase.py)

With a fresh Mesa shader cache, an eager private 1280 × 720 presenter spent about 1.7 s before its first presentation. Creating the plain wallpaper pipeline first brought this to 73–80 ms. Preparing every optical pipeline at the first switch moved the full compile delay into that switch. The delivered presenter prepares the material groups a configured output can actually draw alongside the first decode. It publishes each completed set before starting the animation clock. In the clear-sweep comparison, first-switch medians were 1,036, 532, 313 and 322 ms with one, two, four and eight compiler lanes. Four lanes had 269 MiB median high-water RSS against 321 MiB with eight and 170 MiB with one. The regular tinted lens independently favored four lanes. A static configuration used 105 MiB peak against 183 MiB with eager creation.

An earlier pipeline-scheduling benchmark at 5120 × 2880 used the metadata-only source policy, real JPEG and TIFF sources, entropy fill and three fresh starts per schedule. Eager compilation took 2,254.6 ms to the first displayed wallpaper and 358.0 ms on the first switch. Selective four-lane preparation took 558.1 and 353.9 ms, with a 14.2 ms median and 15.4 ms p95 on a later resident switch. Process peak and final RSS were 715 and 548 MiB for four lanes against 703 and 552 MiB for eager compilation. The source-policy comparison above measures the additional cost of checking ordinary mutable files. [GPU and presentation measurements](../scripts/bench-wallpaper/README.md)

An earlier metadata-indexed discovery candidate was timed in fresh processes. With 1,280 entries spanning 192 source inodes, a selective generation index reduced median discovery from 58.5 to 30.5 ms for hard links, 60.6 to 32.8 ms for symlinks, 60.1 to 29.8 ms for repeated explicit names and 56.2 to 29.5 ms for repeated directories. The six configured names took 21.6 ms in both builds. With 1,280 distinct, singly linked entries the medians were 62.6 and 61.9 ms. A full index used 114,688 heap bytes in this last workload. The selective index needed no heap buckets. Both candidates used the same descriptor and metadata freshness check. A later mapped-write test invalidated the freshness assumption for mutable files. These figures describe the superseded control. [Playlist controls](../scripts/bench-wallpaper/playlist_controls.py)

On 1,024 fresh 4 KiB cache insertions, publishing the anonymous file with `AT_EMPTY_PATH` took 3.09 / 3.59 µs median / p95. Publishing through procfs took 3.48 / 3.98 µs. The corresponding complete operations took 9.86 and 10.14 µs at the median. On 32 complete 58,982,400-byte insertions the link publication took 5.58 and 7.75 µs, within about 8.1 ms for the full operation. When a publisher encountered a held mutex or a separate process's directory lock, checking for a completed same-size winner allowed a duplicate to return during an 80 ms imposed stall. Those four-writer trials preserved the watermarks and first-writer pixels. A separate tmpfs test with repeated directory timestamps exceeded the watermark and required a different accounting mechanism. [Publication and contention controls](../scripts/bench-wallpaper/cache_publication.py)

## Display feedback on stock niri

Five paired 2.4-second sweeps ran on the physical 5120 × 2880 DisplayPort and 2560 × 2880 HDMI outputs. A diagnostic build requested Wayland presentation feedback for each submitted wallpaper buffer. Each endpoint was presented on its intended output in every trial. Each reported hardware clock, hardware completion and vsync. Three subsequent paired switches on the combined bar and wallpaper service also presented on both outputs. [Presentation probe and reporting](../scripts/bench-wallpaper/presentation_probe.py) · [Trial driver](../scripts/bench-wallpaper/presentation_trials.py).

| Output | Observed active frame intervals | Median | p95 | p99 | Maximum | Refresh intervals without a new wallpaper frame |
|---|---:|---:|---:|---:|---:|---:|
| DisplayPort | 692 | 16.667 ms | 16.670 ms | 33.334 ms | 133.336 ms | 33 |
| HDMI | 681 | 16.676 ms | 16.679 ms | 33.354 ms | 166.761 ms | 49 |

These intervals describe the displayed buffers. The moving sweep can begin outside the sampled output. The feedback records cannot attribute each missed refresh to a particular GPU pass, driver wait or compositor decision. GPU timestamp measurements earlier in this document cover a different interval.

The delivered wallpaper pipeline passed 122 complete optical frame comparisons against the independent reference oracle. A transient Vulkan allocation failure, a partially built optical pipeline group and a superseding configuration each left a usable incumbent. Re-requesting the same recipe recovered, including after partial construction. Forcing programmable blending on both renderers gave another 122 frame matches between those two runs. Switching from fixed-function to programmable blending changed individual RGB8 channels by up to three codes in this corpus. Transition endpoints and alpha agreed. [Optical controls](../scripts/bench-wallpaper/README.md).

In a three-switch physical run a fully clipped highlight and no auxiliary pass produced 49 empty-damage buffer attachments across both outputs. The presenter now leaves the last buffer committed when the previous and current effects are empty. It still requests the next frame callback. In the three-switch rerun, all empty poses were callback-only commits and every endpoint was presented. DP-1 median/p95/p99 intervals were 16.667/33.330/33.337 ms in that run. HDMI-A-1 reported 16.676/16.679/16.681 ms. These measurements establish the reduction in attachments. Timing also varies with compositor scheduling. A private 153-commit sweep independently went from 152 attachments to 139 and retained the reference endpoint. [Presentation feedback and oracle checks](../scripts/bench-wallpaper/README.md).

Keeping the outgoing wallpaper as 512-pixel blocks and releasing the blocks the reveal had covered left every frame byte-identical to the preceding revision. Thirteen scenarios with two switches each gave 1,767 frames per build under the validation layer. The retain control, the texture fallback form and a build without the retained layer descriptor matched in every frame as well. The scenarios included shuffled, reversing and restarted progress, shader-side blending, a reveal split by float rounding and translucent input. Single-output sweeps of the decoded 5120 × 2880 and 2560 × 2880 pictures peaked at 160.1 and 85.9 MiB of DRM VRAM instead of 172.3 and 92.5 MiB. Lenses peaked at 161.5 and 89.2 MiB. Skipping covered blocks also cut the GPU time of a clear sweep from 125.8 to 115.4 ms at 5120 × 2880 and from 70.4 to 65.1 ms at 2560 × 2880, the medians of three alternating rounds of five transitions. Back-to-back submission deferred releases on 24 and 15 of 1,197 frames, and no buffer was destroyed while an unsignalled submission still bound it. The same build without its release guard destroyed 33 such buffers, which the validation layer did not report. Of the AMD GFX12 layouts the driver exports, the presenter now tries 4K swizzle blocks first where they pad less: 56.25 instead of 57.5 MiB for each 5120 × 2880 buffer and 28.125 instead of 28.75 MiB at 2560 × 2880. Over 15 alternating repeats at 5120 × 2880, 3840 × 2160 and 1920 × 1080, transitions into 4K and 64K blocks took the same GPU time within 0.6%, including the pass that samples the whole buffer. That pass ran 0.7–1.5% slower on 256-byte blocks, which are therefore not preferred although they pad least at two of those extents. [Block and layout harnesses](../scripts/bench-wallpaper/README.md).

## Wallpaper-only and provider lifetimes

A public two-output session exercised pure wallpaper, the first configured bar appearing on hotplug, loss of the last bar, failed renderer startup and reload with an existing wallpaper process. On the initial wallpaper-only workload the eager host had 22 open descriptors and three threads, plus a separate graphics-preparation process. The lazy host, including provider-cache admission on demand, had 16 open descriptors and two threads, one of them the kernel io_uring worker. A configured bar with no matching output requested no renderer. Missing executables, failed handshakes, a stopped candidate and the loss of an established renderer were exercised through public commands. The wallpapers continued to display during each recovery. [Bar service lifecycle tests](../scripts/bench-wallpaper/bar_services.py).

A FUSE fixture held the AOT cache lookup while an independent control client inspected the desktop. The synchronous control took about 400 ms during the imposed stall. With directory lookup, creation and validation dispatched through the io_uring owner, the same client returned in 1.21–1.33 ms. The test covered missing, indirect, nonprivate and repaired directories, an unavailable cache at startup and shutdown during admission. Two providers reused already published cache files on their original inodes. Controlled CQE orders checked that a failed cancellation submission retries and a submitted cancellation receives exactly one control completion. [AOT admission fixtures and commands](../scripts/bench-aot-cache/README.md).

Preflight only starts the helpers its declarations require. A stopped wallpaper probe expired in 151.49 ms against a 150 ms caller limit. A stopped provider compiler expired in 151.77 ms with the explicit limit and 152.17 ms with the same limit declared in KDL. The previous compiler was still waiting when the control fixture resumed it after 450 ms. Tracing the matched healthy wallpaper check counted zero poll-family wait calls and ten io_uring entries, compared with one `ppoll` and nine ring entries. Across 23 fresh paired checks the delivered median/p95 were 25.95/26.82 ms against 25.89/28.56 ms. [Public check harness](../scripts/bench-wallpaper/preflight.py).

When workers are unavailable or the AOT directory is pending, shorter absolute startup deadlines can arrive behind longer ones. For 1,024 requests with decreasing deadlines, dispatch and withdrawal took 4.48 µs with the two-ended monotone list and ordered outliers, compared with 22.84 µs with the append-only list and ordered outliers. The 256-request randomized gated waveform took 5.58 versus 6.61 µs. Both implementations share the same instance storage, and the full-wave harness includes withdrawal and dispatch. [Scheduler alternatives, commands and other workloads](../scripts/bench-scope-starts/README.md).

## Follower geometry and scene publication

A follower patch and a complete scene image name each target by its exact box index. A full replacement preserves the last logical rectangle of a uniquely identified mover before reconciling geometry. A removed target, a moved actor, an arena growth and a change of root layout can each invalidate an old layout handle. IDs duplicated on either side cannot establish continuity. Box zero is a valid target. The detached wire value is `UINT64_MAX`.

The paint workload paired node access order with a compact simulation table and stable handles. On the Ryzen 9 9950X3D, 257 moving followers took 1.646 / 1.715 µs median / p99 for the step-and-paint comparison, versus 1.846 / 1.911 µs for the embedded-handle contender. At 4,096 the same comparison took 26.115 / 27.394 versus 29.046 / 30.522 µs. After shrinking that population to 32 active followers it took 0.216 / 0.223 versus 0.244 / 0.252 µs. The compact pool uses a 48-byte motion record and two 4-byte indices per reserved slot. Allocations and growth overlap count against the scene budget. A 2,047-follower update exceeded the 65,536-byte inline envelope and delivered all 2,047 target changes in the sealed scene path. [Reproduction](../scripts/bench-followers/README.md).

The public presentation benchmark starts with real prepared KDL, updates a follower, publishes a revision and queries every follower in shuffled order. At 257 followers among 777 views, compact follower rows and an optional bitmap rank index reduced the median operation from 2.94 to 1.90 µs and retained program storage from 21,760 to 15,748 bytes. With 4,096 followers among 12,294 views, an independent run measured 429.68 / 435.64 µs median / p99 with binary lookup and 30.81 / 34.15 µs with rank. Retained program storage fell from 313,556 to 217,568 bytes. Direct indexing used 264,416 bytes at a similar median. With a single follower among 4,105 views, the earlier and compact implementations measured 95 and 103 ns respectively. At tight quotas the compact rows remain searchable in order, so the optional index adds no admission requirement.

## Immutable renderer patches

An inline scene update can arrive during a paint that still owns an older revision. Text, style and scroll data for both revisions must remain valid until the last reader releases them. The former renderer rebuilt the full overlay on every edit. The current renderer shares untouched immutable data. A coverage bitmap ranks entries within each leaf. Long text uses 16-node leaves once the initial mean reaches 1 KiB. Other indexed leaves cover 64 nodes. Under a tight scene budget, each domain can use packed sorted rows. The worker validates the complete original wire order before allocating a successor and replays that immutable packet when its transient index cannot fit.

On CPU 6, seven fresh confirmation blocks covered 13 workloads. The following measurements include patch admission, actual paint-item lookups and release of the previous revision. Times are median / p99 in microseconds.

| Scene and edit | Former renderer | Shared immutable overlay |
|---|---:|---:|
| 4,096 overlaid nodes with 256-byte text and one small edit | 279.1 / 302.1 | 1.93 / 2.23 |
| 1,024 overlaid nodes with 2 KiB text and one small edit | 97.8 / 113.4 | 2.00 / 4.53 |
| Admission plus paint lookups across all 2,048 nodes | 448.1 / 476.9 | 37.2 / 44.0 |

The differential test retained four independent roots through 140 generations and checked text, visual, background and scroll changes, including repeated writes. Allocation failures preserved the admitted revision. One scroll entry fit at exactly 112 bytes. With a reader holding 256 nodes of 1 KiB text, one changed text leaf and 100 additional sparse backgrounds needed 19,288 bytes of additional persistent storage. Uniform 64-node leaves needed 70,936 bytes for the same publication. At 4,096 nodes with 256-byte text, the incremental allocator peak fell from 6,291,648 to 21,144 bytes and calls from ten to three. These measures exclude framebuffer rasterization and compositor presentation. [Renderer benchmark, controls and allocation checks](../scripts/bench-render-patches/README.md).

## Platform verification

The x86-64 flake checks passed across the six compiler/linker packages, GCC and Clang ASan/UBSan domain suites, instrumented rendering backends, and the RV64 workspace boot check. The CPU-only glass-plan check runs the extracted host, admits analytic and merged programs, and rejects truncated programs, invalid shader IDs and out-of-range mesh indices. Separate Linux 6.18.60 guests passed all 26 core test executables as UID 1000 on x86-64 under KVM and on AArch64 under QEMU MTTCG. The ARM guest also passed all eight examples in its AOT and scene preflight stage, using actual ARM-native MPD and D-Bus peers for provider integration. The packaged CLI preflighted all eleven KDL examples. All four built-in templates matched the bytes emitted by `gaybar init --print`.

On the stock-compositor build, the stripped native glass library fell from 320,288 to 296,720 bytes when its compositor-only bridge was removed. Its two GL dependencies disappeared from the ELF dynamic section. The glass package closure went from 559,603,304 to 554,110,232 bytes. These figures compare the adjacent builds using `stat -L`, `readelf -d` and `nix path-info --closure-size`; subsequent source-integrity changes have their own costs. Five stock-niri checks covered a live underlay, fractional layout, grabbed popups, file-backed replacement and an empty off-output group.

## Reproduce

```sh
nix develop .#clang-mold --command make -j8 PROFILE=release config_bench layout_bench
taskset -c 0 build/clang-mold-release/tests/config_bench src/config/templates/{minimal,default,mpd}.kdl
taskset -c 0 build/clang-mold-release/tests/layout_bench

nix build .#text-bench -o result-text
nix develop .#clang-mold --command make build/clang-mold-debug/test-fonts.conf
FONTCONFIG_FILE="$PWD/build/clang-mold-debug/test-fonts.conf" taskset -c 0 ./result-text/bin/gaybar-text-bench
FONTCONFIG_FILE="$PWD/build/clang-mold-debug/test-fonts.conf" taskset -c 4 ./result-text/bin/gaybar-text-bench --widgets
taskset -c 4 ./result-text/bin/gaybar-text-bench --widget-validation
nix develop .#clang-mold --command bash scripts/check-compiler-identity.sh
nix develop .#gcc-mold --command env LTO=1 bash scripts/check-compiler-identity.sh

python3 scripts/check-kdl-corpus.py /path/to/kdl/tests/test_cases
nix build .#glass-tools -o result-glass-tools
./result-glass-tools/bin/gaybar-verify-glass /path/to/extract-liquidglass \
    --max-error 7 --max-group-error 19 --timings --stress-placements
```

For the reference CPU comparison, build the same C drivers against the libraries at `00ae44e`, generate its source templates using `gaybar init --print --template NAME`, and alternate binaries on the same core with the same font configuration. The glass session check needs Weston, stock niri, grim, Python with Pillow and NumPy, and a usable local GPU.

```sh
nix build -o result
nix build .#glass-tools -o result-glass-tools
for mode in native wallpaper; do
  python3 scripts/check-glass-session.py "$mode" --layout --scale 1.25 --bar ./result/bin/gaybar --niri "$(command -v niri)"
  python3 scripts/check-glass-session.py "$mode" --popup-click ./result-glass-tools/bin/gaybar-glass-click --bar ./result/bin/gaybar --niri "$(command -v niri)"
done
```
