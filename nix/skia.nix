{
  lib,
  callPackage,
  llvmPackages,
  gn,
  ninja,
  python3,
  pkg-config,
  expat,
  fontconfig,
  freetype,
  harfbuzz,
  libpng,
  libjpeg,
  libwebp,
  zlib,
  vulkan-headers,
  vulkan-memory-allocator,
  gaybar-icu-civil ? callPackage ./icu-civil.nix { },
  withFreeType ? false,
  sanitize ? false,
}:
let
  stdenv = llvmPackages.libcxxStdenv;
  prefix = stdenv.cc.targetPrefix;
  isCross = stdenv.buildPlatform != stdenv.hostPlatform;
  fontations = callPackage ./fontations.nix { };
  webp = libwebp.override {
    tiffSupport = false;
    gifSupport = false;
    pngSupport = false;
    jpegSupport = false;
  };
in
stdenv.mkDerivation {
  pname = "gaybar-skia" + lib.optionalString withFreeType "-font-control";
  version = "0-unstable-2026-11-03-43b55075";
  src = callPackage ./skia-source.nix { };
  strictDeps = true;
  nativeBuildInputs = [
    gn
    ninja
    python3
    pkg-config
  ];
  buildInputs = [
    expat
    fontconfig
    harfbuzz
    gaybar-icu-civil
    libpng
    libjpeg
    webp
    zlib
    vulkan-headers
    vulkan-memory-allocator
  ]
  ++ lib.optional withFreeType freetype;
  patches = [
    ./skia-vulkan-14.patch
    ./skia-package-asan-abi.patch
    ./skia-codec-unorm16.patch
  ];
  postPatch = ''
    awk -v fragment=${./skia-fontations.gn} '
      /^# Unified Rust Bazel Build Action/ {
        replacements++;
        while ((getline line < fragment) > 0) print line;
        close(fragment); skip = 1;
      }
      /^optional\("typeface_fontations"\)/ { skip = 0; }
      !skip { print; }
      END { if (replacements != 1) exit 1; }
    ' BUILD.gn > BUILD.gn.new
    mv BUILD.gn.new BUILD.gn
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
    # Avoid PartitionAlloc's 52 GiB virtual cages and ~7 MiB dirty global malloc shim.
    "skia_use_partition_alloc=false"
    "skia_enable_ganesh=false"
    "skia_enable_graphite=true"
    "skia_use_vulkan=true"
    "skia_use_gl=false"
    "skia_use_x11=false"
    "skia_use_dawn=false"
    "skia_use_fontations=true"
    "gaybar_fontations=\"${fontations}\""
    "skia_use_freetype=${lib.boolToString withFreeType}"
    "skia_enable_fontmgr_fontconfig=true"
    "skia_enable_svg=true"
    "skia_enable_skparagraph=true"
    "skia_use_dng_sdk=false"
    "skia_use_wuffs=false"
    "skia_use_piex=false"
    "skia_use_system_zlib=true"
    "skia_use_system_harfbuzz=true"
    "skia_use_system_libpng=true"
    "skia_use_system_libwebp=true"
    # LLVM 21's -O3 ArgumentPromotionPass hoists the ptr[-1] cookie load out of
    # internal-linkage std::__get_array_cookie<T> (anonymous-namespace Slot types),
    # dropping __no_sanitize__("address") and tripping ASan's [ac] array cookie.
    "extra_cflags=[\"-I${harfbuzz.dev}/include/harfbuzz\",\"-DSK_USE_EXTERNAL_VULKAN_HEADERS\"${lib.optionalString sanitize ",\"-O2\""}]"
    "extra_ldflags=[\"-Wl,--exclude-libs,ALL\",\"-Wl,--no-undefined\"]"
  ]
  ++ lib.optional sanitize "sanitize=\"address\"";
  ninjaFlags = [
    "skia"
    "skshaper"
    "skunicode_core"
    "skunicode_icu"
    "skparagraph"
    "svg"
  ];
  installPhase = ''
    runHook preInstall
    mkdir -p "$out/lib" "$out/include/skia" "$out/lib/pkgconfig"
    cp ./*.a "$out/lib/"
    for root in include modules src; do
      (cd ../.. && find "$root" -name '*.h' -exec install -Dm644 '{}' "$out/include/skia/{}" \;)
    done
    static_libs=$(printf '%s ' "$out"/lib/*.a)
    external_libs=$("$PKG_CONFIG" --libs fontconfig ${lib.optionalString withFreeType "freetype2 "}harfbuzz icu-uc icu-i18n libpng libjpeg libwebp libwebpdemux expat zlib)
    cat > "$out/lib/pkgconfig/gaybar-skia.pc" <<EOF
    prefix=$out
    libdir=\''${prefix}/lib
    includedir=\''${prefix}/include/skia
    Name: gaybar-skia
    Description: Pinned Skia Graphite Vulkan, Fontations, HarfBuzz and ICU; no X11
    Version: 1
    Libs: -Wl,--start-group $static_libs ${fontations}/lib/libfontations_ffi.a -Wl,--end-group $external_libs -lc++ -lc++abi -ldl -lpthread -lm
    Cflags: -I\''${includedir} -DGB_SKIA_PACKAGE_ASAN=${if sanitize then "1" else "0"} ${lib.optionalString stdenv.hostPlatform.isLinux "-DSK_R32_SHIFT=16 "}-DSK_RELEASE -DSK_GRAPHITE -DSK_VULKAN -DSK_ENABLE_SVG -DSK_ENABLE_PARAGRAPH ${lib.optionalString withFreeType "-DGB_FONT_CONTROL"}
    EOF
    runHook postInstall
  '';
  passthru = { inherit fontations; };
  meta = {
    description = "Gaybar's complete native graphics and font pipeline";
    license = lib.licenses.bsd3;
    platforms = [
      "x86_64-linux"
      "aarch64-linux"
    ];
  };
}
