{
  lib,
  stdenv,
  callPackage,
  pkg-config,
  makeWrapper,
  vulkan-headers,
  vulkan-loader,
  vulkan-validation-layers,
  libdrm,
  wallpaper-shaders,
}:
let
  workers = (callPackage ./gpu-service.nix { withChecks = true; }).dev;
in
stdenv.mkDerivation {
  pname = "gaybar-glass-parity";
  version = "1";
  src = lib.fileset.toSource {
    root = ../.;
    fileset = lib.fileset.unions [
      ../tests/helpers/glass_wallpaper.c
      ../tests/support.h
      (lib.fileset.fileFilter (file: file.hasExt "c" || file.hasExt "h") ../src/material)
      ../src/material/shaders/lg_shape.inc
      ../src/gpu/feedback.c
      ../src/gpu/records.c
      (lib.fileset.fileFilter (file: file.hasExt "h") ../src/gpu)
      ../src/protocol/color.h
      ../src/render/canvas_types.h
      ../src/worker/wire.h
      ../src/wallpaper/transition.c
      ../src/wallpaper/transition.h
      ../src/wallpaper/renderer.c
      ../src/wallpaper/renderer.h
      ../src/wallpaper/shaders/native_tint_gradient.bin
      ../src/wallpaper/shaders/native_tint_ramp.rgba16f
    ];
  };
  nativeBuildInputs = [
    pkg-config
    makeWrapper
  ];
  buildInputs = [
    vulkan-headers
    vulkan-loader
    libdrm
  ];
  dontConfigure = true;
  buildPhase = ''
    runHook preBuild
    $CC -std=c23 -D_GNU_SOURCE -DGB_WALL_STAGE_READBACK -O2 -ffp-contract=off \
      --embed-dir=${wallpaper-shaders} --embed-dir=src/wallpaper/shaders \
      -Isrc -Isrc/material -Itests tests/helpers/glass_wallpaper.c \
      src/wallpaper/{renderer,transition}.c src/material/*.c src/gpu/{feedback,records}.c \
      $("$PKG_CONFIG" --cflags --libs vulkan libdrm) -lm -lpthread -o glass-wallpaper
    runHook postBuild
  '';
  installPhase = ''
    runHook preInstall
    install -Dm755 glass-wallpaper "$out/bin/glass-wallpaper"
    wrapProgram "$out/bin/glass-wallpaper" \
      --set GAYBAR_WALLPAPER_VALIDATION 1 \
      --set VK_LAYER_VALIDATE_SYNC 1 \
      --prefix VK_LAYER_PATH : "${vulkan-validation-layers}/share/vulkan/explicit_layer.d"
    ln -s ${workers}/bin/glass-software "$out/bin/glass-software"
    ln -s ${workers}/bin/glass-graphite "$out/bin/glass-graphite"
    runHook postInstall
  '';
}
