{
  lib,
  stdenvNoCC,
  callPackage,
  wabt,
  ghostty,
  libxkbcommon,
  gawk,
}:
let
  terminal = callPackage ./workspace-vt.nix { };
  inputs = lib.fileset.toSource {
    root = ../.;
    fileset = lib.fileset.unions [
      ../src/workspace
      (lib.fileset.fileFilter (f: f.hasExt "h") ../src/protocol)
      (lib.fileset.fileFilter (f: f.hasExt "h") ../src/module)
      ../src/worker/wire.h
      ../src/module/buffer.c
      ../src/module/model_writer.c
      ../src/module/sdk.c
      ../src/protocol/action.c
      ../src/protocol/block.c
      ../src/protocol/provider.c
      ../src/protocol/configuration.c
      ../src/protocol/configuration_select.c
    ];
  };
in
stdenvNoCC.mkDerivation {
  pname = "gaybar-workspace-provider";
  version = "1";
  src = callPackage ./rvvm-source.nix { };
  patches = [ ../src/workspace/guest/cooperative.patch ];
  nativeBuildInputs = [
    (callPackage ./guest-toolchain.nix { })
    wabt
  ];
  dontConfigure = true;
  dontFixup = true;
  buildPhase = ''
    mkdir -p "$TMPDIR/keymap"
    ${gawk}/bin/awk -f ${./ghostty-keymap.awk} \
      ${libxkbcommon.src}/include/xkbcommon/xkbcommon-keysyms.h \
      ${ghostty.src}/src/input/keycodes.zig ${ghostty.src}/src/apprt/gtk/key.zig \
      > "$TMPDIR/keymap/ghostty-keymap.h"
    export GB_GHOSTTY_KEYMAP="$TMPDIR/keymap"
    bash ${inputs}/src/workspace/guest/build.sh "$PWD" "$TMPDIR/provider" ${inputs} ${terminal}
    wasm-validate --disable-simd "$TMPDIR/provider/linux-rv64.wasm"
  '';
  installPhase = ''
    install -Dm444 "$TMPDIR/provider/linux-rv64.wasm" "$out/share/gaybar/linux-rv64.wasm"
    install -m444 "$TMPDIR/provider/imports.txt" "$out/share/gaybar/"
    mkdir -p "$out/lib/pkgconfig" "$out/share/licenses/workspace"
    cp LICENSE-GPL LICENSE-MPL "$out/share/licenses/workspace/"
    cp -R ${terminal}/share/licenses/ghostty "$out/share/licenses/workspace/"
    cp ${../vendor/chromium/LICENSE} "$out/share/licenses/workspace/Chromium-LICENSE"
    mkdir -p "$out/nix-support"
    cat > "$out/nix-support/setup-hook" <<EOF
    export WORKSPACE_PROVIDER="$out/share/gaybar/linux-rv64.wasm"
    export WORKSPACE_LICENSES="$out/share/licenses/workspace"
    EOF
    cat > "$out/lib/pkgconfig/gaybar-workspace-provider.pc" <<EOF
    module=$out/share/gaybar/linux-rv64.wasm
    licenses=$out/share/licenses/workspace
    Name: gaybar-workspace-provider
    Description: RV64 WAMR provider with Ghostty VT
    Version: 1
    EOF
  '';
}
