{
  lib,
  stdenv,
  niri,
  glslang,
}:
let
  integration = lib.fileset.toSource {
    root = ../integrations/niri;
    fileset = lib.fileset.unions [
      ../integrations/niri/shaders
      (lib.fileset.fileFilter (file: file.hasExt "rs") ../integrations/niri)
    ];
  };
  optics = stdenv.mkDerivation {
    pname = "gaybar-compositor-optics";
    version = "1";
    src = lib.fileset.toSource {
      root = ../.;
      fileset = lib.fileset.unions [
        ../integrations/niri/plan.c
        ../src/material/panel.c
        ../src/material/material.c
        ../src/material/material_math.c
        ../src/material/applelog.c
        ../src/material/geometry.c
        ../src/material/shaders/lg_shape.inc
        (lib.fileset.fileFilter (file: file.hasExt "h") ../src/material)
        ../src/protocol/material.h
        ../src/protocol/value.h
      ];
    };
    dontConfigure = true;
    buildPhase = ''
      runHook preBuild
      $CC -std=c23 -O2 -ffp-contract=off -fPIC -ffunction-sections -fdata-sections -Isrc \
        -c integrations/niri/plan.c src/material/{panel,material,material_math,applelog,geometry}.c
      $AR rcsD libgaybar_glass.a *.o
      runHook postBuild
    '';
    installPhase = "install -Dm644 libgaybar_glass.a $out/lib/libgaybar_glass.a";
  };
in
assert niri.version == "26.04";
niri.overrideAttrs (old: {
  name = "niri-glass-${old.version}";
  # Keep all readback and fixture code in a separate test output.
  outputs = old.outputs ++ [ "glassTests" ];
  env = old.env // {
    GAYBAR_GLASS_DIR = "${optics}/lib";
    NIRI_BUILD_COMMIT = "Nixpkgs-gaybar-glass-v2";
  };
  patches = (old.patches or [ ]) ++ [ ../integrations/niri/niri-26.04.patch ];
  prePatch = (old.prePatch or "") + ''
    # cargoSetupHook makes a private writable copy of the locked vendor
    # tree. The shared fixed-output source and stock niri stay unchanged.
    patch --fuzz=0 --forward -d "$cargoDepsCopy/source-git-0/smithay-0.7.0" -p1 < ${../integrations/niri/smithay.patch}
  '';
  postCheck = (old.postCheck or "") + ''
    for binary in target/*/release/deps/niri-*; do
      if [ -x "$binary" ] && "$binary" --list > "$TMPDIR/glass-suite" 2>/dev/null &&
         grep -Fxq 'render_helpers::live_glass::replay::egl_replay: test' "$TMPDIR/glass-suite"; then
        install -Dm755 "$binary" "$glassTests/bin/niri-glass-tests"
        break
      fi
    done
    test -x "$glassTests/bin/niri-glass-tests"
  '';
  postPatch = old.postPatch + ''
    cp ${../protocol/gaybar-live-glass-v2.xml} resources/gaybar-live-glass-v2.xml
    cp ${integration}/protocol.rs src/protocols/gaybar.rs
    cp ${integration}/budget.rs src/protocols/glass_budget.rs
    dir=src/render_helpers/live_glass
    mkdir -p "$dir/shaders"
    cp ${integration}/{mod,plan,passes,foreground,replay,tests}.rs "$dir/"
    cp ${integration}/shaders/* "$dir/shaders/"
    cp ${../src/material/shaders/lg_optics.inc} "$dir/shaders/lg_optics.inc"
    cp ${../src/material/shaders/lg_shape.inc} "$dir/shaders/lg_shape.inc"
    cp ${../src/render/glass.sksl} "$dir/shaders/glass.sksl"
    (
      cd "$dir/shaders"
      for pass in capture box diamond face; do
        cat common.glsl "$pass.frag" > "$TMPDIR/$pass.frag"
        if [ "$pass" = face ]; then
          cat lg_optics.inc lg_shape.inc glass.sksl >> "$TMPDIR/$pass.frag"
        fi
        ${lib.getExe' glslang "glslangValidator"} -l tri.vert "$TMPDIR/$pass.frag"
      done
      # Also validate the ES 3.2 corner-precision specialization.
      sed 's/^#version 300 es/#version 320 es/' tri.vert > "$TMPDIR/precise.vert"
      sed -e 's/^#version 300 es/#version 320 es/' -e 's|/\*@precise\*/|precise|g' \
        "$TMPDIR/face.frag" > "$TMPDIR/precise.frag"
      ${lib.getExe' glslang "glslangValidator"} -l "$TMPDIR/precise.vert" "$TMPDIR/precise.frag"
    )
  '';
})
