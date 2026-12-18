# Live refraction for Gaybar popups

This optional build of niri 26.04 draws Gaybar’s popup material over the actual windows below the popup. Applications underneath can keep rendering normally. The bar keeps its own wallpaper or compositor-blur policy.

## Try it without changing your desktop

From this repository, in a Wayland session, run

```sh
nix run .#glass-live-check -- --demo
```

Click **CPU** in the nested bar. The popup follows the animated stripes from a separate Foot terminal. Click outside to dismiss. Space in Foot pauses or resumes motion, and Q exits. Closing the nested window also stops the sample clients. The demo runs a private compositor with the [sample configuration](../../examples/glass-live-popup.kdl) and a separate control socket. It does not install a session or modify the host config.

For separate build outputs, run

```sh
nix build .#niri-glass --out-link result-niri-glass
nix build .#default --out-link result-gaybar-live
```

The executables are `result-niri-glass/bin/niri` and `result-gaybar-live/bin/gaybar`. An existing niri process keeps its original renderer until a new session starts. For a persistent installation, use the matching packages in the session that runs Gaybar. The normal Gaybar package still works on stock compositors.

## Configure a bar

Gaybar negotiates the popup background once when each popup opens. Leaving the setting out selects `auto`. For a full-width bar with marked buttons, require live refraction explicitly with the following rule.

```kdl
glass style=regular appearance=dark radius=15 tint_amount=0.4 interactive=view popup_backdrop=live
```

Keep `glass rounded` and the desired `border_radius` on the popup root. Each popup supplies its own lens geometry, including multiple or merged shapes. Style, appearance, activation and the tint slider come from the parent output. An opaque fill on top of a lens still hides it. Use a transparent foreground where you want the glass to show.

- `interactive=view` lights and lifts only the bar’s marked controls. A marked popup background stays passive.
- `interactive=#true` also enables popup hover, press and release feedback. `#false` leaves the material passive.
- `backdrop` controls the bar independently. A live popup can span an owned wallpaper, the bar, videos and other windows.
- `popup_backdrop=auto` selects the live material when this client has the private v2 global and selects standard compositor blur otherwise.
- `popup_backdrop=compositor` always uses the standard background effect and a translucent client face.
- `popup_backdrop=live` requires this extension. Choose this mode when unavailable refraction must be an error. A withdrawn capability cancels a pending delegated frame, even when it reuses the last material.

A request for `live` requires `gaybar_live_glass_manager_v2`. Gaybar diagnoses a missing global before mapping the affected bar. A reload that cannot satisfy this requirement is rejected. The compositor advertises the extension to unrestricted clients after checking the primary renderer for GLES 3 blits, the shader programs and a renderable half-float attachment. The protocol applies only to XDG popups rooted in layer-shell surfaces. The calibrated profile requires encoded sRGB composition on the pinned niri 26.04 renderer. The pass preserves 8-bit and 10-bit RGB attachments and rejects unknown channel layouts. Channel depth alone cannot detect a change of transfer function. HDR rendering requires a separately qualified profile.

## NixOS

Pin one Gaybar source and use the same package set for both ends. Here `nixpkgs-unstable` is the host’s existing input. Check the niri version when updating the lock.

```nix
inputs.gaybar = {
  url = "github:Quince-Pie/gaybar";
  inputs.nixpkgs.follows = "nixpkgs-unstable";
};
```

In a NixOS module that receives the flake input as a special argument, the following configuration keeps the stock session in the default generation. If the host explicitly assigns a package in its base module, give that assignment `lib.mkDefault` priority so the specialisation can select its own.

```nix
{ pkgs, gaybar, ... }:
let
  packages = gaybar.packages.${pkgs.stdenv.hostPlatform.system};
in {
  programs.niri.enable = true;
  specialisation.gaybar.configuration = {
    programs.niri.package = packages.niri-glass;
    environment.systemPackages = [ packages.default ];
  };
}
```

Select the specialisation at boot and log in to niri. Launch the matching `gaybar` executable. Select the default generation to return to stock niri. A bar using the default `auto` setting can run on either session.

## Admission and recovery

The server admits only declarative geometry and lighting on layer-shell XDG popups. Groups freeze at first apply. A surface commit transfers a reference to an immutable submission. The server derives derivative alignment from the attached buffer, including a transform. Fractional contours remain independent of rounded surface dimensions. A 370 × 322.5 lens can occupy a 370 × 323 surface.

The following environment settings are read by the compositor at startup.

| Setting | Default | Accounting |
| --- | ---: | --- |
| `NIRI_GLASS_MIB` | 512 | Shared optical payload allowance in MiB |
| `NIRI_GLASS_CLIENT_MIB` | 256 | Per-client share in MiB across manager bindings, bounded by the shared allowance |
| `NIRI_GLASS_WORK` | 67108864 | Candidate rectangle comparisons per plan and, separately, estimated pixel × element operations for merged field construction per preparation |

Zero disables advertisement. Reservations track geometry capacity, solver scratch and retained plans, image payloads, layer and damage storage, and both copies of an uploaded distance field. The accounting covers requested payloads. It excludes driver padding, delayed GPU reclamation and allocator and protocol bookkeeping. Screen, screencast and capture each have their own plan and retry state. The capture respects the target’s own content exclusions.

Failed captures discard the affected cache and retry once within the current render. A failed optical pass suppresses its associated foreground, wakes the event loop and schedules a fresh render. If that render also fails, the compositor dismisses the popup. The callback checks both the surface and the active submission. A replacement commit or destroyed surface cannot be dismissed by a stale failure. Only a successful composite resets the recovery state.


## How it works

The [standard blur protocol](https://raw.githubusercontent.com/wayland-mirror/wayland-protocols/main/staging/ext-background-effect/ext-background-effect-v1.xml) lets a surface select a region. [Niri’s xray mode](https://github.com/niri-wm/niri/wiki/Window-Effects) uses a shared background. Neither carries the per-pixel lens or its control state.

1. Gaybar builds a [private Wayland group](../../protocol/gaybar-live-glass-v2.xml) from the committed layout. It can build a replacement over multiple writable events. The first apply seals the group. The client attaches apply or clear to the matching software or DMA-BUF frame, including the optical sampling phase. A cancelled ticket never publishes pending geometry. Unchanged text-only frames reuse the committed material.
2. Niri stores the material in Smithay’s double-buffered surface state. Its [layer-popup pass](niri-26.04.patch) inserts one framebuffer effect below the foreground. It skips the normal blur for that material. Gaybar draws the foreground, including its press transform.
3. The [optical plan](plan.c) uses Gaybar’s [panel solver](../../src/material/panel.c) and [uniform packing](../../src/material/panel_uniforms.h). The [GPU passes](passes.rs) copy the required rectangle of the current render target into a GPU texture. They reproduce the aligned reduction, 13-tap blur levels, [refraction](../../src/material/shaders/lg_optics.inc), [shape](../../src/material/shaders/lg_shape.inc), [rim and control light](../../src/render/glass.sksl). Explicit nearest-even half rounding preserves the ray coordinates on GPUs whose native packing rounds differently.
4. The [Smithay patch](smithay.patch) preserves the complete sampling footprint across occlusion and plane assignment. Damage propagates through overlapping effects from the bottom up. An update just beyond a popup can move a refracted edge. A distant update can reuse the cached result. The final draw clips to the original popup and damage.
5. Each target’s damage tracker owns its textures. Screen-capture exclusions therefore also apply to what a capture sees through the lens. The extension sends no images, file descriptors, shader code or readback capability to clients. The production pass performs no desktop readback. The [foreground element](foreground.rs) keeps the live popup on the same composition path as the effect. Neither can be promoted separately to a hardware plane.

## Verify it

```sh
nix run .#glass-live-check
nix run .#glass-live-check -- --matrix --evidence ./glass-evidence
nix run .#glass-live-check -- --pressure
nix run .#glass-live-check -- --transition
```

Use a new evidence directory. The default runs the damage, fault and orientation tests and one nested session. The matrix exercises ten native scales from 1× to 2× plus two separately resampled windows. A stock niri observes the actual presented output of the patched niri under headless Weston. Only this isolated test uses virtual input, `grim` and private screenshot requests. It compares the output against Gaybar’s software renderer using independent, popup-free captures. It checks a floating Foot window over a second application, a stationary popup with changes under, beside and away from it, pointer feedback, merged fields, clipping, dismissal and a capture-blocked application. The tests at output scale 1 also check independent UI scales 1.25 and 2. The pressure test gives the compositor a 1 MiB client allowance and verifies retry, dismissal and successful readmission. The transition check holds a stationary popup over a docked bar while its wallpaper moves in both directions. That check also requires Vulkan and DMA-BUF support. All checks require a working local GLES implementation.

To replay the compositor directly against the same per-frame limits as the [AppKit reference](../../docs/liquid-glass.md#replay-the-mac-comparison), use the capture directory containing `manifest.json`, `apple-*.bgra` and the synthetic backdrops.

```sh
tests=$(nix build --no-link --print-out-paths '.#niri-glass^glassTests')
python3 scripts/glass-parity/compare.py "$frames" --niri-tests "$tests/bin/niri-glass-tests"
```

The separate test executable renders with surfaceless EGL and writes premultiplied lens pixels to a fresh staging directory. The Python comparator verifies the input hashes and complete set of outputs, composites the pixels and reports both phases. The interactive demo and the ordinary niri executable contain no replay command.


## Updating niri

The [compositor patch](niri-26.04.patch) and [Smithay patch](smithay.patch) apply to the niri 26.04 release and its Smithay revision `ff5fa7df`. Check both pins before rebasing. Smithay [subsequently changed the damage traversal](https://github.com/Smithay/smithay/commit/6054b7877858a7b2b5824b0f54b96957a2d8bc17). Do not reverse traversal twice. Test the visibility, occlusion and hardware plane rules separately.

Render targets reuse a compact capture for each effect. A single bounding box still spans distant clusters in one group. Edits within a relevant sampling footprint may update the full effect. Verify physical scanout, overlays, underlays, hotplug, screen recording and device reset on the target desktop before promoting a new build to the default session. Nested testing alone cannot establish those properties.
