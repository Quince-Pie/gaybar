{
  stdenvNoCC,
  ghostty,
  zig_0_17,
}:
stdenvNoCC.mkDerivation {
  pname = "gaybar-ghostty-vt-wasm";
  inherit (ghostty) version src;
  nativeBuildInputs = [ zig_0_17 ];
  strictDeps = true;
  dontConfigure = true;
  dontStrip = true;
  dontFixup = true;
  postPatch = ''
    substituteInPlace build.zig \
      --replace-fail 'b.getInstallStep().dependOn(&b.addInstallLibFile(' \
        'b.step("gaybar-static", "Install the VT archive").dependOn(&b.addInstallLibFile('
  '';
  buildPhase = ''
    export ZIG_GLOBAL_CACHE_DIR="$TMPDIR/zig"
    zig build gaybar-static --system ${ghostty.deps} -j"$NIX_BUILD_CORES" --prefix "$out" \
      -Dtarget=wasm32-freestanding -Dcpu=baseline-simd128-atomics \
      -Doptimize=ReleaseFast -Dsimd=false -Dapp-runtime=none -Demit-lib-vt=true \
      -Dversion-string=${ghostty.version}
  '';
  installPhase = ''
    mkdir -p "$out/include" "$out/share/licenses/ghostty"
    cp -R include/ghostty "$out/include/"
    cp LICENSE "$out/share/licenses/ghostty/"
    cp ${ghostty.deps}/uucode-*/LICENSE.md "$out/share/licenses/ghostty/uucode-LICENSE.md"
    test -s "$out/lib/libghostty-vt.a"
  '';
}
