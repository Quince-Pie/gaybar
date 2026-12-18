{
  lib,
  callPackage,
  llvmPackages,
  gn,
  ninja,
  python3,
  pkg-config,
  libjpeg,
  libpng,
  libwebp,
  zlib,
  expat,
}:
let
  stdenv = llvmPackages.libcxxStdenv;
  prefix = stdenv.cc.targetPrefix;
  isCross = stdenv.buildPlatform != stdenv.hostPlatform;
  webp = libwebp.override {
    tiffSupport = false;
    gifSupport = false;
    pngSupport = false;
    jpegSupport = false;
  };
in
stdenv.mkDerivation {
  pname = "gaybar-skia-codecs";
  version = "43b55075";
  src = callPackage ./skia-source.nix { };
  patches = [
    ./skia-media-png-origin.patch
    ./skia-codec-unorm16.patch
  ];
  strictDeps = true;
  nativeBuildInputs = [
    gn
    ninja
    python3
    pkg-config
  ];
  propagatedBuildInputs = [
    libjpeg
    libpng
    webp
    zlib
    expat
  ];
  postPatch = ''
    substituteInPlace BUILD.gn --replace-fail 'rebase_path("//bin/gn")' '"gn"'
  '';
  preConfigure = lib.optionalString isCross ''
    mkdir -p "$TMPDIR/cross-pkgconfig"
    ln -sf "$(command -v "$PKG_CONFIG")" "$TMPDIR/cross-pkgconfig/pkg-config"
    export PATH="$TMPDIR/cross-pkgconfig:$PATH"
  '';
  gnFlags = [
    "is_official_build=true"
    "is_component_build=false"
    "is_debug=false"
    "cc=\"${prefix}clang\""
    "cxx=\"${prefix}clang++\""
    "ar=\"${prefix}ar\""
    "target_cpu=\"${if stdenv.hostPlatform.isAarch64 then "arm64" else "x64"}\""
    # The supervised codec accounts address growth from exec. Skia's optional
    # PartitionAlloc build reserves multi-GiB cages on its first allocation.
    "skia_use_partition_alloc=false"
    "skia_enable_ganesh=false"
    "skia_enable_graphite=false"
    "skia_use_gl=false"
    "skia_use_x11=false"
    "skia_enable_pdf=false"
    "skia_enable_svg=true"
    "skia_enable_skottie=false"
    "skia_use_fontconfig=false"
    "skia_use_freetype=false"
    "skia_use_harfbuzz=false"
    "skia_use_icu=false"
    "skia_use_expat=true"
    "skia_use_system_expat=true"
    "skia_use_dng_sdk=false"
    "skia_use_wuffs=false"
    "skia_use_piex=false"
    "skia_use_system_libjpeg_turbo=true"
    "skia_use_system_libpng=true"
    "skia_use_system_libwebp=true"
    "skia_use_system_zlib=true"
  ];
  ninjaFlags = [
    "skia"
    "svg"
  ];
  installPhase = ''
    mkdir -p "$out/include/skia" "$out/lib/pkgconfig"
    (cd ../.. && find include modules/skcms modules/svg modules/skresources modules/skshaper src -name '*.h' -exec install -Dm644 '{}' "$out/include/skia/{}" \;)
    cp ./*.a "$out/lib/"
    archives=$(printf '%s ' "$out"/lib/*.a)
    cat > "$out/lib/pkgconfig/gaybar-skia-codecs.pc" <<EOF
    Name: gaybar-skia-codecs
    Description: CPU image codecs, sandboxed SVG DOM, and skcms
    Version: 1
    Cflags: -I$out/include/skia -DSK_RELEASE -DSK_ENABLE_SVG
    Libs: -Wl,--start-group $archives -Wl,--end-group
    Requires: libpng libjpeg libwebp libwebpdemux libwebpmux zlib expat
    EOF
  '';
  meta.platforms = lib.platforms.linux;
}
