# Liquid Glass on a Wayland bar

Start with `gaybar run examples/glass-group.kdl`. Move the pointer between the two capsules, press and hold, then release. Change `tint_amount` and run `gaybar reload` to see the same controls with a different amount of tint.

| Example | What to look for |
|---|---|
| [Glass group](../examples/glass-group.kdl) | Two controls share a liquid bridge. Each responds independently to the pointer. |
| [Wallpaper glass](../examples/glass-owned.kdl) | A full-width bar refracts Gaybar's own wallpaper. |
| [Live popup refraction](../examples/glass-live-popup.kdl) | With the [niri integration](../integrations/niri/README.md), click the CPU label and watch the window bend through the popup. |
| [Compositor blur](../examples/glass.kdl) | A translucent face sits over the compositor's blur region. |

## Keep a full-width bar and light up individual controls

Set `interactive=view` and leave `elements` out of the output rule. This keeps one continuous glass background. Each marked view supplies its own hover mask, click light and foreground lift. In this example only the MPD row reacts. The CPU label and empty space keep their resting appearance.

```kdl
schema 1
theme background="#00000000"
view main layout=row {
    style align=center gap=12 { padding 0 12 }
    text "CPU"
    row cursor=pointer {
        style glass=capsule height=28 align=center { padding 0 12 }
        text "MPD"
    }
}
output view=main height=36 {
    glass style=regular appearance=dark tint_amount=0.5 interactive=view
}
```

| Output rule | Glass shape | What reacts |
|---|---|---|
| `glass interactive=#false` | Full bar | No glass feedback |
| `glass interactive=#true` | Full bar | Entire bar |
| `glass interactive=view` | Full bar | Marked views only |
| `glass elements=view interactive=#true` | Marked views | Each marked view independently |
| `glass elements=view interactive=#false` | Marked views | No glass feedback |

In a view's `style`, use `glass=capsule` for a pill, `glass=rounded` to follow its uniform border radius, or `glass=none` to remove its marker. With `interactive=view` alone the output radius sets the bar ends, and a capsule keeps its own radius. Zero visible markers leave a passive full bar. The bar's markers do not give a popup a whole-surface press effect. Popups retain their own glass background, styles and actions.

With `elements=view`, using `interactive=view` has the same effect as `interactive=#true`. For explicit rectangle lists use a boolean interaction setting. Pointer delivery is controlled separately by `input_region`.

## Control the material

```kdl
schema 1
theme font_size=14 foreground="#161820" background="#00000000"
view main layout=row {
    style align=center gap=8 { padding 0 12 }
    row {
        style min_width=120 height=32 glass=capsule align=center { padding 0 12 }
        text "Workspace"
    }
    row {
        style min_width=120 height=32 glass=rounded border_radius=9 align=center { padding 0 12 }
        text "Dashboard"
    }
}
output view=main height=40 {
    glass style=regular appearance=light elements=view spacing=40 tint_amount=0.5 interactive=#true
}
```

| Setting | Default | Effect |
|---|---|---|
| `style` | `regular` | Select `regular` or `clear`. Use `glass none` to disable an inherited material. |
| `appearance` | `light` | Select light or dark glass. |
| `active` | `#true` | `#false` applies the non-key-window material. |
| `tint_amount` | `0.5` | Finite number from `0` (clearest) to `1` (most tinted). The setting is local to the output rule. |
| `interactive` | `#false` | Use `#true` to make each glass shape respond, or `view` to make marked controls respond independently on a continuous bar. |
| `radius` | `auto` | Half the shorter side of each element, or a nonnegative radius in logical units. |
| `elements` | Whole bar | Use `view` to follow layout, or provide a list of rectangles. |
| `spacing` | `0` | Positive spacing blends nearby elements into a continuous group. Requires `elements`. |
| `backdrop` | `auto` | Choose the bar's backdrop. |
| `popup_backdrop` | `auto` | Negotiate live refraction at popup creation. Choose `live` to require the private v2 profile, or `compositor` to force the portable blur path. |

The macOS 27 [appearance slider](https://developer.apple.com/videos/play/wwdc2026/102/) changes several inputs at once. For regular glass it changes the face color, the lightening or darkening fill and its blend with the refracted image. On dark panels whose shorter side exceeds 64 points, the lower half of the slider also adjusts the brightness limit. The capture can switch between half, quarter and eighth resolution as the blur and fill change. For active clear glass, the first half of the slider increases blur from zero to 0.75 points. The second half blends in a broader 8-point fill. A `wallpaper` transition has its own `tint_amount` and a separate optional accent color called `tint`. [Wallpaper settings](wallpaper.md).

The default, MPD and workspace templates enable interaction. The minimal template stays passive. Existing custom configurations opt in explicitly. An interactive glass surface can receive motion even without actions. `input_region=none` preserves click-through. With `input_region=interactive`, only the declared input regions receive events.

Apple describes [interactive glass for controls and buttons](https://developer.apple.com/videos/play/wwdc2026/289/?time=849) and exposes [`effectIsInteractive`](https://developer.apple.com/documentation/appkit/nsglasseffectview/effectisinteractive). In the measured AppKit glass button, hover applies a color-matrix bias to the control. The bias is −0.04 in light appearance and +0.08 in dark appearance. Highlight changes the light bias to −0.08. Pointer motion inside one control keeps the same hover. A primary press expands the element and adds a broad light and a smaller light anchored at the press. Both follow the lift. Release carries the current velocity into the return spring. The spring and soft light profile are fits to the M1 measurements. The click keeps the original layout and hit targets. KDL hover styles and actions continue to work independently.

A whole-bar material with `interactive=#true` lifts its content. With view-based controls, a press lifts the selected view and its descendants, including the label and icons. A neighboring sibling stays in place, even inside the same opacity group. Explicit rectangles have no associated view, so their lift affects only the glass. As on an AppKit button, an interactive control snaps its local size to the backing grid while keeping its fractional origin. The continuous background under `interactive=view` retains its original size and sampling grid.

With `elements=view`, `glass=capsule` follows the output radius policy. `glass=rounded` uses the element's uniform border radius. Visible boxes come from the committed layout, including repeats and UI scaling. Each popup uses its own layout. A bridge or shadow belongs to neither control. A disappearing element cannot hand a held press to its replacement. When more than one seat presses, the most recent primary press owns the visual feedback on that surface. Actions and grabs retain their per-device ownership.

Explicit rectangles are ordered as `x`, `y`, `width`, `height` in logical surface coordinates. This example goes inside an output rule.

```kdl
glass style=regular appearance=light radius=16 spacing=40 interactive=#true {
    elements {
        - 12 4 120 32
        - 140 4 120 32
    }
}
```

## Refract live application windows through popups

Run `nix run .#glass-live-check -- --demo` from a Wayland session. Click **CPU** in the nested bar. The terminal behind it continues to draw as the glass bends and tints its contents. Space in the terminal pauses the motion. Closing the nested window ends the demo.

The [matched niri build](../integrations/niri/README.md) advertises the private SDR profile. Gaybar selects it automatically on supported sessions. To require live refraction, add `popup_backdrop=live` to the glass rule. For example, a bar with independently lit controls can use the following rule.

```kdl
glass style=regular appearance=dark radius=15 tint_amount=0.4 interactive=view popup_backdrop=live
```

The bar keeps its existing backdrop. A popup inherits style, appearance, activation and tint from its parent. Mark its own background with `style glass=rounded border_radius=10`. The popup's layout determines the lens bounds. Two popups over different application pixels or with different sizes can have visibly different colors even with the same tint. `interactive=view` keeps the full bar stationary and leaves the popup's background passive. Use `interactive=#true` for an interactive popup lens as well as an interactive bar.

Niri composites lower windows, samples that scene and draws the lens before the popup's text, icons and controls. The client receives no backdrop pixels. Content changing beneath a stationary popup can therefore update its glass without a new Gaybar buffer. A missing extension rejects an explicit live request. Omit `popup_backdrop` or set `popup_backdrop=compositor` on stock compositors.

## What the Wayland surface can sample

* **`backdrop=auto`** uses Gaybar’s current wallpaper frame on a stationary docked bar with a positive exclusive zone. Floating or autohiding bars and outputs without a promoted wallpaper use compositor blur.
* **`backdrop=wallpaper`** opts a bar into output-aligned wallpaper refraction whenever Gaybar owns a wallpaper on that output. Floating bars may then show the wallpaper through other windows.
* **`backdrop=compositor`** asks the compositor to blur the live background of the bar.

The [Wayland background-effect protocol](https://raw.githubusercontent.com/wayland-mirror/wayland-protocols/main/staging/ext-background-effect/ext-background-effect-v1.xml) lets Gaybar submit a surface-local region along with the pixels. The compositor chooses the filter and keeps the pixels behind the window private. Gaybar draws the rim, shadow and interactive response, and approximates the material color by matching its response over neutral gray. Pixel-dependent refraction and blur changes, including parts of the clear slider, need a readable backdrop. A compositor without blur support still shows the shaded translucent surface.

With an owned wallpaper, the bar samples the decoded sRGB image at rest and the finished [wallpaper composition](wallpaper.md#presentation) during a sweep or lens transition. A crop includes pixels beyond the bar edge and keeps the full output's sampling grid across scale, placement and viewport changes. The compositor blur object is released on the frame that starts using the wallpaper. If a new geometry needs pixels outside the supplied crop, the bar keeps its displayed pixels and requests a complete source for recovery. An intermediate draw never replaces the playlist's decoded source.

## Measured fidelity

The reference was an Apple M1 Max on macOS 27.3, build 26C62, QuartzCore 1223.20.11. The [reference program](../scripts/glass-parity/Reference.m) renders real `NSGlassEffectView`, `NSGlassEffectContainerView` and `NSButton` layers into sRGB Metal textures using `CARenderer`. It uses synthetic backgrounds and a transparent window. It sets `NSGlassTintAmount` in the process argument domain, leaving the Mac's settings alone. The probe delivers events only to that window and checks that the held interaction really created the local glow layer.

A parameter sweep covered 29 slider settings, 63 short-side lengths from 2 to 960 points, and eight combinations of style, appearance and window activation. The solver selected the observed backdrop scale on all 14,616 inputs. The largest absolute error across the 17 checked parameters, including the blur weights and SDR luma limit, was below 0.00025 in the parameter's own units. The active clear endpoint zeros both its radius and blur weights. Inactive clear keeps its size-dependent blur.

Separate Metal readbacks checked 135 levels across 35 blur pyramids against the CPU implementation. All 3,234,368 bytes matched. At zero blur, the 148 × 44 RGBA16F capture also matched on all 52,096 bytes. These checks establish the intermediate images on those inputs. The final pixels also depend on sampling, color, masking and blending.

The comparison covers 164 scenes, each sampled at 0.30 and 1.05 seconds on the render clock. The two stages exercise the analytic and cached paths for individual elements. The matrix includes regular and clear styles, light and dark appearances, active and inactive windows, slider values, mixed dimensions, multiple gaps and radii, fractional placement, and 1×, 1.2×, 1.25×, 1.5× and 2× backing scales. Button cases include key and non-key windows, off-center presses and controls at the 120-point lift threshold. The Mac button references have empty labels and the regular glass bezel. Gaybar applies the same interaction model to clear controls. The table reports the range across both stages, software, and Graphite on the RX 9070 XT and Ryzen 9 9950X3D integrated GPU. Values are absolute 8-bit RGB channel errors after premultiplied composition over the same wallpaper.

| State | Scenes | Mean absolute error | 99th percentile | Maximum |
|---|---:|---:|---:|---:|
| Static | 84 | 0.067–0.068 | 1 | 5 |
| Hover | 38 | 0.108–0.110 | 1 | 3 |
| Highlight | 4 | 0.114–0.116 | 1 | 2 |
| Held primary click | 38 | 0.530–0.531 | 3 | 10 |

The [comparison](../scripts/glass-parity/compare.py) excludes only pixels where Gaybar is fully transparent and the Mac returned unchanged wallpaper. It checks each frame's mean, 99th percentile and peak separately. The [Linux fixture](../tests/glass_fixture.h) also checks premultiplied alpha on every pixel and replays 20 stored RGB samples per frame without a Mac. Separate Linux tests check labeled controls under rounded clips, full and partial redraws, sibling isolation and release. The measurements describe SDR materials. They do not establish identical HDR output, desktop compositor filtering, the motion between samples, or an exact reproduction of Apple's dithering.

One stress case is particularly sensitive to hardware. With zero-radius corners at 1.5×, both edges can land exactly one pixel from the same center. On the M1, interpolation before half rounding can flip the normal between the two axes, switching the directional highlight on or off. A separate sweep of 160 rectangles chosen to create those ties produced 125 such pixels in approximately 2.53 million covered pixels. Their worst error was 101 levels. A separate set of 112 mixed geometries reached 102 levels at a similar tie. In 218 additional button cases across both appearances, the peak difference was 12 levels. These diagnostics are outside the table. The implementation preserves the measured mesh split and subpixel interpolation without a device-specific lookup table.

## Wallpaper motion

Gaybar supplies a fixed pair of images, a direction or origin, the duration and the path of the reveal. The moving circle uses the optical response of SwiftUI’s [materialize transition](https://developer.apple.com/documentation/swiftui/glasseffecttransition/materialize). Apple describes the change in lensing in [Meet Liquid Glass](https://developer.apple.com/videos/play/wwdc2025/219/). The bar stays mounted. Its own material samples the resulting wallpaper once per submitted update. [Layering and presentation](wallpaper.md#presentation).

The [SwiftUI reference](../scripts/glass-parity/Motion.swift) inserts or removes a circle in a `GlassEffectContainer`. It holds SwiftUI’s `Spring.smooth` at a known elapsed time and reads the resulting bounds and filter inputs. A transparent window and two generated sRGB images supply the scene. `CARenderer` renders it into a private Metal texture. The test uses the same M1 Max, macOS 27.3 and QuartzCore 1223.20.11 as the bar reference above.

The spring has a 0.5-second response and settles in 0.8 seconds. Insertion advances from zero to one. Removal starts at one and uses elapsed time since removal began. The material expands by up to eight points per side as it disappears. The controller recomputes the size-dependent refraction, blur stops, capture resolution, shadows, face, tint and highlights before packing the shader operands. It reuses the static tint ramp. The reveal, wallpaper optics and bar all follow the same switch. There is no final fade across the screen.

The [motion replay](../scripts/glass-parity/motion.py) exercises 12 timelines at 320 × 192 physical pixels with 1×, 1.25× and 2× scales, both styles and appearances, reversed sweeps, off-center lenses, zero blur, optional accents and durations from 600 to 4800 ms. Each device rendered 308 timeline samples and 12 additional held poses. These use 280 distinct SwiftUI poses, 28 direct checks of plain images and one repeated pose per timeline. At the repeated pose, the test requires a retained distance field for a small lens and analytic rendering for an oversized sweep. The Mac reference is sampled at 0.30 and 1.05 seconds after setting the pose. The checked dimensions, opacity and ring-mask decision matched. All 278 submitted glass packets passed the checks for selected filter inputs at the precision of their packed representation.

The table counts 8-bit RGB channels after composition. A pixel is excluded only if both renderers agree and its color equals one of the two bare wallpapers. All alpha samples and all plain frames matched exactly.

| Vulkan device | Compared channels | Mean absolute error | 99th percentile | Peak |
| --- | ---: | ---: | ---: | ---: |
| Radeon RX 9070 XT | 20,844,858 | 0.04276 | 1 | 7 |
| Ryzen 9 9950X3D integrated GPU | 20,844,903 | 0.04279 | 1 | 7 |

The 2.4-second clear sweep at 1× peaked at four levels. The peak of seven occurred in a 2× off-center clear lens, at pixel (262, 171) in frame `3-10`. Moving the Mac reference center left by 1/4096 of a physical pixel changed that pixel’s green channel from 180 to 187, the value returned by Vulkan at the original position. Recomputing the lens coordinates from the fragment center instead of interpolating the submitted vertices raised the corpus peak to eight. The test leaves the original coordinates unchanged. This demonstrates subpixel sensitivity. It does not isolate every difference to a particular hardware instruction. The replay checks fixed poses, separate from elapsed-time and live desktop checks. It cannot establish a macOS wallpaper animation standard, pixel identity, HDR behavior or simultaneous scanout.

## Replay the Mac comparison

Run from the repository root on Linux. The Mac needs an available GUI session, Metal and the Command Line Tools. The SSH account needs permission to create its temporary directory. The script uses only Python 3.14's standard library and the installed SSH tools.

```sh
tools=$(nix build --no-link --print-out-paths .#glass-parity)
frames=$(mktemp -d)
python3 scripts/glass-parity/compare.py "$frames" --mac user@mac \
    --bin "$tools/bin" --gpu /dev/dri/renderD128
```

Omit `--gpu` for software only. Rerun with the same directory and omit `--mac` to compare another build or GPU. The directory contains the system version, a manifest with scene and pixel hashes, both sets of BGRA frames and JSON error reports. Each replay uses an empty staging directory. A missing or incomplete frame fails the run. To update the compact reference after validating a new Mac capture, use `--write-samples tests/glass_samples.h`.

For the Vulkan wallpaper presenter, the following checks compare the normal combined dispatch with separate half-float and byte readbacks, including padding, blur levels, packed bar crops and the final composition. They require a compatible Vulkan device.

```sh
"$tools/bin/glass-wallpaper" discrete
"$tools/bin/glass-wallpaper" integrated
```

For the animated material, add NumPy to the Python environment. The first command captures the reference in an empty directory. The second reuses it, including the recorded macOS version and hashes of the sources, harness and Metal results.

```sh
motion=$(mktemp -d)
python3 scripts/glass-parity/motion.py "$motion" --mac user@mac --bin "$tools/bin" --device discrete
python3 scripts/glass-parity/motion.py "$motion" --bin "$tools/bin" --device integrated
```

The default regression limits apply to every individual pose. The mean must be at most 0.55, the 99th percentile at most three and the peak at most ten. Add `--exact` to require byte identity across the entire canvas. The strict check detected at least one differing channel in 250 of the 320 comparisons on the RX 9070 XT. Every comparison is included in the JSON report.

The compositor checks use isolated Weston and niri instances, `grim`, a virtual pointer, Python and Pillow. They exercise live blur, wallpaper promotion, interaction, and popup ownership.

```sh
bar=$(nix build --no-link --print-out-paths .#default)
fixtures=$(nix build --no-link --print-out-paths .#glass-tools)
for mode in native wallpaper; do
    python3 scripts/check-glass-session.py "$mode" --layout --scale 1.25 \
        --interaction "$fixtures/bin/gaybar-glass-click" --bar "$bar/bin/gaybar" --niri "$(command -v niri)"
    python3 scripts/check-glass-session.py "$mode" --popup-click "$fixtures/bin/gaybar-glass-click" \
        --bar "$bar/bin/gaybar" --niri "$(command -v niri)"
done
```

The [transition check](../scripts/bench-wallpaper/refraction.py) uses a private Vulkan labwc session, `grim`, NumPy and Pillow. It checks the two sides of a moving reveal together and compares the active lens against the settled bar on both forward and return switches.

```sh
out=$(mktemp -d)
for renderer in skia-graphite-vulkan skia-software-sdr; do
    python3 scripts/bench-wallpaper/refraction.py --binary "$bar/bin/gaybar" \
        --output "$out/$renderer" --renderer "$renderer"
done
```

## Implementation notes

[The material solver](../src/material/material.c) prepares a 224-byte optical packet. [The shared lens math](../src/material/shaders/lg_optics.inc) runs as native short-vector expressions on the CPU, as SkSL in Graphite, as GLSL in the optional niri renderer and as Slang in the Vulkan wallpaper presenter. Distances for the bevel profile are rounded in point space. The M1 texture unit's six-bit mip blend is explicit. The copied backdrop stays in half precision for active glass until the first reduction. Inactive glass has an 8-bit copy. Clear glass with no blur can sample the original half-precision capture. For a blurred capture, five working rows per strip feed the 13-tap filter. Smaller levels fill the space beside the first reduction. The highlight and control layers use the original full-resolution texels at partially covered edges.

The geometry and interaction tests run in logical coordinates before the panel builder clips or reorders any elements. A layout frame transmits the UI and backing scales independently, so a half-pixel tie has the same result in the worker and the Wayland process. The [paint producer](../src/scene/paint.c) records the command range of each glass view in a separate 16-byte entry. The corresponding hit-image record stays at 32 bytes. During a lift the two renderers transform those draws under stationary ancestor clips. The Wayland input region stays fixed. Opaque region hints resume after the lift.

[Panel geometry](../src/material/panel.c) retains the original ordinal when it clips and groups elements. Up to eight elements per cluster are evaluated inline. Larger groups share one RGBA16F distance and gradient field. The [shape calculation](../src/material/shaders/lg_shape.inc) and rounding points are shared across the threshold. A tile can ignore a distant successor only if it cannot affect any pixel. It can forget earlier shapes only if a later one fully replaces them. All other candidates retain declaration order.

QuartzCore's geometry cache becomes eligible when four consecutive samples have a geometry age above 334 ms. Gaybar tracks this on the frame clock, with no wakeups just to fill a cache. The analytical and cached passes have different bounds for the outside lighting and different derivative behavior at corner boundaries. The software worker can retain a completed layer, and uses bounded tiles when the layer would exceed its allowance. Graphite keeps the raw image samplers and shades through a runtime effect. The cache key consists of the immutable wallpaper revision and an 88-byte capture descriptor. Hover reuses the capture. Lift can cross a sampling boundary and changes the capture only when the required pixels change.

## Archived macOS 26 reference

The separate `glass-tools` verifier consumes the earlier extraction archive. Its historical measurements below describe that verifier. Use the macOS 27 replay above to test the current bar renderers.

```sh
nix build .#glass-tools -o result-glass-tools
./result-glass-tools/bin/gaybar-verify-glass /path/to/extract-liquidglass \
    --placements --max-error 7 --max-group-error 19
```

`--stress-placements` adds a seeded 3,300-scene comparison. `--pyramid-only` runs the compute checks on a Vulkan device that supports those kernels.

The oracle uses saved QuartzCore frames from an M1 Max on macOS 26.6.1, QuartzCore 1195.17. Before Vulkan packing, every prepared draw and dispatch in the twelve corresponding host plans matched the archive, including the meshes, indices, uniform bytes, samplers and pass order. A separate check compared 32 configured plans against directly supplied AppKit provider inputs at 1×, 1.25×, 1.5× and 2×.

On a Radeon RX 9070 XT and a Ryzen 9 9950X3D integrated GPU, all twelve backdrop captures and blur pyramids matched the saved bytes. Both GPUs produced identical hashes for every full native frame and crop using RADV 26.1.8. The final Apple-frame comparisons gave these maximum absolute differences in 8-bit channel codes.

| Material | Light active | Light inactive | Dark active | Dark inactive |
|---|---:|---:|---:|---:|
| Regular | 2 | 1 | 3 | 1 |
| Clear | 7 | 1 | 7 | 1 |
| Regular merged group | 19 | 17 | 18 | 16 |

The same blur kernels also reproduced all twelve complete saved pyramids on Mesa's software Vulkan implementation. A separate test supplies each previously captured source mip directly to the downsample kernel. All nineteen BGRA8 reference levels matched across 70,364 channel samples, including the 37 × 29 to 18 × 14 step.

In the extraction's separate regular-light demonstration, all 349,440 pyramid bytes matched. The final frame differed in 17,637 of 1,075,200 channel samples, with maximum error 2. Across the four group fixtures, the largest absolute error in either intermediate FP16 distance field was 0.0625.

The wallpaper presenter uses the recovered glass passes over two opaque SDR images. Gaybar defines the trajectories, direction and start times of the [material transitions](#wallpaper-motion). [Wallpaper material provenance](../src/wallpaper/ORIGIN.md) · [Source provenance](../vendor/liquidglass/ORIGIN.md).
