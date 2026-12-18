# Wallpaper material provenance

The current optical packet and lens math in `src/material/material.c` and `src/material/shaders/lg_optics.inc` use measurements from QuartzCore 1223.20.11 on macOS 27.3. They share the bar's appearance slider and capture policy. The wallpaper pipeline keeps its own animated geometry, reveal, optional accent tint and presentation order. [Reference setup and limits](../../docs/liquid-glass.md#measured-fidelity).

The material packet builder (`src/material/`), captured-function arithmetic, source tables, capture pyramid, two wallpaper motion controllers (`src/wallpaper/transition.c`) and Vulkan 1.4 pass encoder (`src/wallpaper/renderer.c`) implement Gaybar's native Liquid Glass wallpaper architecture directly from the extracted host and shader research. The following manifest identifies the earlier extraction inputs by SHA-256. [Extraction manifest](EXTRACTION.sha256).

The distance field, optical sampling, captured tint tables and material composition implement the recovered graph. Gaybar defines sweep and lens travel and schedules the entry and removal of a circular glass element. The [motion reference](../../scripts/glass-parity/Motion.swift) measures SwiftUI’s `GlassEffectTransition.materialize` and `Spring.smooth` on an M1 Max with macOS 27.3 (26C62), QuartzCore 1223.20.11. The [replay](../../scripts/glass-parity/motion.py) uses the same two synthetic sources and runs the production Vulkan controller. This comparison is separate from the earlier extraction manifest. [Scope and measured differences](../../docs/liquid-glass.md#wallpaper-motion).

The wallpaper helper builds 26 SPIR-V 1.6 modules from source with Slang. The [bar crop kernel](shaders/wall_backdrop.slang) transfers final composition texels without applying another material. Shader tools run on the build host, including when cross-compiling the presenter. [Bar material provenance](../../vendor/liquidglass/ORIGIN.md).

Gaybar owns KDL compilation, playlist selection and publication, reactor operations, image preparation, presentation damage, and buffer synchronization. All inputs needed to build and run the wallpaper are in this checkout or its locked dependency graph.

Verify the extraction inputs from the repository root with the following command.

```sh
manifest="$PWD/src/wallpaper/EXTRACTION.sha256"
(cd "$HOME/liquid-glass-research/extract-liquidglass" && sha256sum -c "$manifest")
```
