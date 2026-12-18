{
  lib,
  stdenv,
  callPackage,
  pkg-config,
  vulkan-headers,
  vulkan-loader,
  wayland,
  wayland-scanner,
  wlr-protocols,
  python3,
  makeWrapper,
}:
let
  spirv = callPackage ./glass-shaders.nix { };
  python = python3.withPackages (p: [ p.numpy ]);
in
stdenv.mkDerivation {
  pname = "gaybar-glass-check";
  version = "1";
  src = lib.fileset.toSource {
    root = ../.;
    fileset = lib.fileset.unions [
      (lib.fileset.fileFilter (file: file.hasExt "c" || file.hasExt "h") ../src/material)
      ../src/gpu/feedback.c
      ../src/gpu/feedback.h
      ../src/gpu/protocol.h
      ../src/gpu/records.c
      ../src/gpu/records.h
      ../src/gpu/vk_icd_scope.h
      ../src/worker/wire.h
      ../vendor/liquidglass/host
      ../tests/helpers/glass_ref
      ../tests/helpers/glass_vulkan.h
      ../tests/helpers/glass_plan.c
      ../tests/helpers/glass_frame.c
      ../tests/helpers/glass_pyramid.c
      ../tests/helpers/glass_click.c
      ../tests/helpers/glass_window.c
      ../protocol/xdg-shell.xml
      ../protocol/viewporter.xml
      ../scripts/verify-glass.py
    ];
  };
  nativeBuildInputs = [
    makeWrapper
    pkg-config
    wayland-scanner
  ];
  buildInputs = [
    vulkan-headers
    vulkan-loader
    wayland
  ];
  dontConfigure = true;
  buildPhase = ''
    runHook preBuild
    $CC -std=c23 -D_GNU_SOURCE -O2 -fPIC -shared -Wl,-soname,libgaybar-glass-test.so \
      --embed-dir=${spirv}/lib/gaybar/glass -Itests/helpers/glass_ref -Itests/helpers -Isrc \
      tests/helpers/glass_ref/{device,owned,plan,pyramid,raster,recording}.c \
      src/gpu/{feedback,records}.c \
      $(pkg-config --cflags --libs vulkan) -lm \
      -o libgaybar-glass-test.so

    $CC -std=c23 -D_GNU_SOURCE -O2 -ffp-contract=off \
      $(pkg-config --cflags vulkan) -Itests/helpers/glass_ref -Itests/helpers -Isrc -Isrc/material \
      tests/helpers/glass_ref/{plan_build,prepare_main}.c \
      src/material/{applelog,geometry,material,material_math}.c \
      -lm -o gaybar-glass-prepare

    xml=${wlr-protocols}/share/wlr-protocols/unstable/wlr-virtual-pointer-unstable-v1.xml
    wayland-scanner client-header "$xml" pointer-client.h
    wayland-scanner private-code "$xml" pointer-code.c
    $CC -O2 -std=c23 -D_GNU_SOURCE -I. tests/helpers/glass_click.c pointer-code.c -lwayland-client -o gaybar-glass-click
    for stem in xdg-shell viewporter; do
      wayland-scanner client-header "protocol/$stem.xml" "$stem-client.h"
      wayland-scanner private-code "protocol/$stem.xml" "$stem-code.c"
    done
    $CC -O2 -std=c23 -D_GNU_SOURCE -I. tests/helpers/glass_window.c xdg-shell-code.c viewporter-code.c \
      -lwayland-client -o gaybar-glass-window
    for helper in frame pyramid; do
      $CC -O2 -std=c23 -D_GNU_SOURCE -Itests/helpers -Isrc tests/helpers/glass_$helper.c \
        ./libgaybar-glass-test.so -Wl,-rpath,"$out/lib" -lvulkan -lm -o gaybar-glass-$helper
    done
    runHook postBuild
  '';
  doCheck = stdenv.buildPlatform.canExecute stdenv.hostPlatform;
  checkPhase = ''
    runHook preCheck
    ./gaybar-glass-prepare --size 640 420 --rect 170 110 300 200 --radius 30 --output single.ggl
    ./gaybar-glass-prepare --size 640 420 --rect 120 160 170 120 --rect 310 160 170 120 \
      --radius 30 --spacing 40 --appearance dark --inactive --output group.ggl
    $CC -O2 -std=c23 -Itests/helpers -Isrc tests/helpers/glass_plan.c \
      ./libgaybar-glass-test.so -Wl,-rpath,"$PWD" -o check-plan
    ./gaybar-glass-prepare --size 8 4 --rect 200 0 50 32 --radius 12 --output empty.ggl
    ./gaybar-glass-prepare --size 8 4 --rect 1 1 2 2 --radius 1 --output tiny.ggl
    ./gaybar-glass-prepare --size 8 4 --rect 1 1 2 2 --rect 4 1 2 2 \
      --radius 1 --spacing 1 --output tiny-group.ggl
    ./check-plan single.ggl group.ggl empty.ggl tiny.ggl tiny-group.ggl
    runHook postCheck
  '';
  installPhase = ''
    runHook preInstall
    mkdir -p "$out/bin" "$out/lib" "$out/libexec/gaybar"
    install -Dm755 libgaybar-glass-test.so "$out/lib/libgaybar-glass-test.so"
    cp gaybar-glass-* "$out/bin/"
    cp scripts/verify-glass.py "$out/libexec/"
    install -Dm644 tests/helpers/glass_ref/prepare.py "$out/libexec/gaybar/prepare.py"
    cp -r vendor/liquidglass/host "$out/libexec/gaybar/host"
    makeWrapper ${python}/bin/python3 "$out/bin/gaybar-verify-glass" \
      --set PYTHONPATH "$out/libexec/gaybar" \
      --set GAYBAR_GLASS_LIBRARY "$out/lib/libgaybar-glass-test.so" \
      --add-flags "$out/libexec/verify-glass.py --driver $out/bin/gaybar-glass-frame --pyramid-driver $out/bin/gaybar-glass-pyramid --shaders ${spirv}/lib/gaybar/glass"
    runHook postInstall
  '';
}
