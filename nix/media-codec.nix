{
  lib,
  buildPackages,
  callPackage,
  llvmPackages,
  pkg-config,
  lcms2,
  sanitize ? false,
  withChecks ? sanitize,
}:
let
  stdenv = llvmPackages.libcxxStdenv;
in
stdenv.mkDerivation {
  pname = "gaybar-media-codec" + lib.optionalString withChecks "-check";
  version = "1";
  outputs = [
    "out"
    "dev"
  ];
  src = lib.fileset.toSource {
    root = ../.;
    fileset = lib.fileset.unions (
      [
        ../src/media
        ../src/protocol/pq_math.h
        ../src/protocol/pixel_format.h
      ]
      ++ lib.optionals withChecks [
        ../src/wayland/srgb.icc
        ../tests/media_decode_test.cc
        ../tests/helpers/cover_png.h
        ../tests/support.h
      ]
    );
  };
  strictDeps = true;
  dontStrip = sanitize;
  NIX_CFLAGS_COMPILE = lib.optionalString sanitize "-gline-tables-only -fsanitize=address,undefined -fno-omit-frame-pointer";
  dontConfigure = true;
  nativeBuildInputs = [ pkg-config ];
  buildInputs = [
    (callPackage ./media-skia.nix { })
  ]
  ++ lib.optional withChecks lcms2;
  buildPhase = ''
    runHook preBuild
    NIX_CFLAGS_COMPILE= ${lib.getExe' buildPackages.stdenv.cc "c++"} -std=c++20 -O2 -Isrc src/media/pq_inverse_gen.cc -o generate-pq-inverse
    ./generate-pq-inverse > pq-inverse.inc
    "$CXX" -std=c++20 -I. -O2 -fno-rtti -fno-exceptions -fPIC -shared -Wl,--as-needed ${
      lib.optionalString (!sanitize) "-Wl,-z,defs"
    } \
      -Wl,--exclude-libs,ALL $("$PKG_CONFIG" --cflags gaybar-skia-codecs) src/media/decode.cc \
      $("$PKG_CONFIG" --libs gaybar-skia-codecs) -o libgaybar-media.so
    ${lib.optionalString withChecks ''
      "$CXX" -std=c++20 -I. -O2 -Isrc -Itests -Wl,--as-needed $("$PKG_CONFIG" --cflags libpng libjpeg libwebpmux lcms2) \
        tests/media_decode_test.cc -L. -lgaybar-media $("$PKG_CONFIG" --libs libpng libjpeg libwebpmux libwebp lcms2) \
        -Wl,-rpath,"$out/lib" -o media-decode-test
    ''}
    runHook postBuild
  '';
  doCheck = withChecks && stdenv.buildPlatform.canExecute stdenv.hostPlatform;
  checkPhase = lib.optionalString withChecks ''
    runHook preCheck
    ${lib.optionalString sanitize "export ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1"}
    LD_LIBRARY_PATH="$PWD" ./media-decode-test
    runHook postCheck
  '';
  installPhase = ''
    runHook preInstall
    install -Dm755 libgaybar-media.so "$out/lib/libgaybar-media.so"
    mkdir -p "$dev/lib/pkgconfig"
    cat > "$dev/lib/pkgconfig/gaybar-media.pc" <<EOF
    Name: gaybar-media
    Description: Gaybar worker image decoding
    Version: 1
    Libs: -L$out/lib -lgaybar-media
    EOF
    runHook postInstall
  '';
  meta.platforms = lib.platforms.linux;
}
