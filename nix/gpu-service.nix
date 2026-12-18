{
  lib,
  llvmPackages,
  callPackage,
  buildPackages,
  pkg-config,
  libdrm,
  fontconfig,
  noto-fonts,
  vulkan-loader,
  vulkan-memory-allocator,
  gaybar-simdutf ? callPackage ./simdutf.nix { },
  sanitize ? false,
  withChecks ? sanitize,
  instrumentSkia ? false,
}:
let
  stdenv = llvmPackages.libcxxStdenv;
  skia = callPackage ./skia.nix { sanitize = instrumentSkia; };
  scene = callPackage ./render-service.nix {
    inherit
      sanitize
      withChecks
      gaybar-simdutf
      ;
    gaybar-skia = skia;
  };
  loader = vulkan-loader.override {
    enableX11 = false;
    wayland = callPackage ./wayland.nix { };
  };
in
stdenv.mkDerivation {
  pname = "gaybar-gpu" + lib.optionalString withChecks "-check";
  version = "1";
  outputs = [
    "out"
    "dev"
  ];
  src = lib.fileset.toSource {
    root = ../.;
    fileset = lib.fileset.unions (
      [
        ../src/gpu
        (lib.fileset.fileFilter (file: file.hasExt "h") ../src/render)
        (lib.fileset.fileFilter (file: file.hasExt "h") ../src/scene)
        (lib.fileset.fileFilter (file: file.hasExt "h") ../src/config)
        (lib.fileset.fileFilter (file: file.hasExt "h") ../src/model)
        (lib.fileset.fileFilter (file: file.hasExt "h") ../src/image)
        (lib.fileset.fileFilter (file: file.hasExt "h") ../src/protocol)
        (lib.fileset.fileFilter (file: file.hasExt "h") ../src/material)
        (lib.fileset.fileFilter (file: file.hasExt "h") ../src/system)
        ../src/media/decode.h
        ../src/broker/block.h
        ../src/keyboard/limits.h
        ../src/module/model_writer.h
        ../vendor/freebsd
        ../src/worker/channel.c
        ../src/worker/channel_resource.c
        ../src/worker/rights.c
        ../src/worker/wire.c
        (lib.fileset.fileFilter (file: file.hasExt "h") ../src/worker)
      ]
      ++ lib.optionals withChecks [
        ../src/render/pq_table_gen.cc
        ../tests/gpu_skia_suite_test.cc
        (lib.fileset.fileFilter (file: file.hasExt "h") ../tests)
      ]
    );
  };
  strictDeps = true;
  dontStrip = sanitize;
  enableParallelBuilding = true;
  NIX_CFLAGS_COMPILE = lib.optionalString sanitize "-gline-tables-only -fsanitize=address,undefined -fno-omit-frame-pointer";
  dontConfigure = true;
  nativeBuildInputs = [ pkg-config ];
  buildInputs = [
    loader
    vulkan-memory-allocator
    fontconfig
    scene.dev
    libdrm
    skia
    gaybar-simdutf
  ];
  buildPhase = ''
    runHook preBuild
    drm_cflags="$("$PKG_CONFIG" --cflags libdrm)"
    cxx_cflags="$("$PKG_CONFIG" --cflags vulkan libdrm gaybar-skia)"
    prod_libs="$("$PKG_CONFIG" --libs vulkan libdrm gaybar-skia fontconfig gaybar-simdutf)"
    cat > build.mk <<EOF
    CC_FLAGS := -O2 -std=c23 -D_GNU_SOURCE -Isrc -isystem vendor $drm_cflags
    CXX_FLAGS := -O2 -std=c++20 -fno-rtti -DSK_USE_EXTERNAL_VULKAN_HEADERS -Isrc $cxx_cflags
    PROD_OBJS := worker.o live.o records.o points.o nodes.o feedback.o channel.o channel_resource.o rights.o wire.o vulkan.o graphite_device.o images.o

    all: gpu-prepare${lib.optionalString withChecks " gpu-skia-suite-test"}

    feedback.o records.o points.o nodes.o worker.o live.o capture.o: %.o: src/gpu/%.c
    	\$(CC) \$(CC_FLAGS) -c \$< -o \$@
    channel.o channel_resource.o rights.o wire.o: %.o: src/worker/%.c
    	\$(CC) \$(CC_FLAGS) -c \$< -o \$@
    vulkan.o graphite_device.o images.o: %.o: src/gpu/%.cc
    	\$(CXX) \$(CXX_FLAGS) -c \$< -o \$@

    gpu-prepare: \$(PROD_OBJS)
    	\$(CXX) -o \$@ \$(PROD_OBJS) ${scene.dev}/lib/libgaybar-scene.a -Wl,--as-needed $prod_libs
    EOF
    ${lib.optionalString withChecks ''
      NIX_CFLAGS_COMPILE= ${lib.getExe' buildPackages.stdenv.cc "c++"} -std=c++20 -O2 -Isrc src/render/pq_table_gen.cc -o generate-pq-table
      ./generate-pq-table f64 > pq-f64.inc
      check_cflags="$("$PKG_CONFIG" --cflags vulkan libdrm gaybar-skia fontconfig gaybar-simdutf)"
      check_libs="$("$PKG_CONFIG" --libs vulkan libdrm gaybar-skia fontconfig gaybar-simdutf)"
      cat >> build.mk <<EOF
      gpu_skia_suite_test.o: tests/gpu_skia_suite_test.cc pq-f64.inc
      	\$(CXX) -O2 -std=c++20 -fno-rtti -Wno-missing-field-initializers -D_GNU_SOURCE -DSK_USE_EXTERNAL_VULKAN_HEADERS -I. -Isrc -Itests -isystem vendor $check_cflags -c \$< -o \$@

      gpu-skia-suite-test: gpu_skia_suite_test.o capture.o live.o records.o points.o nodes.o feedback.o wire.o channel.o channel_resource.o rights.o vulkan.o graphite_device.o images.o
      	\$(CXX) -Wl,--as-needed -o \$@ gpu_skia_suite_test.o capture.o live.o records.o points.o nodes.o feedback.o wire.o channel.o channel_resource.o rights.o vulkan.o graphite_device.o images.o ${scene.dev}/lib/libgaybar-scene.a ${scene.dev}/lib/libgaybar-scene-check.a $check_libs
      EOF
    ''}
    make -f build.mk -j"''${NIX_BUILD_CORES:-1}" CC="$CC" CXX="$CXX"
    runHook postBuild
  '';
  doCheck = withChecks && stdenv.buildPlatform.canExecute stdenv.hostPlatform;
  checkPhase = lib.optionalString withChecks ''
    runHook preCheck
    ${lib.optionalString sanitize "export ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1"}
    mkdir -p cache
    printf '<fontconfig><dir>%s</dir><cachedir prefix="xdg">fontconfig</cachedir></fontconfig>\n' ${noto-fonts}/share/fonts > fonts.conf
    FONTCONFIG_FILE="$PWD/fonts.conf" XDG_CACHE_HOME="$PWD/cache" ./gpu-skia-suite-test
    runHook postCheck
  '';
  installPhase = ''
    runHook preInstall
    install -Dm555 gpu-prepare "$out/libexec/gaybar-gpu-prepare"
    ${lib.optionalString withChecks ''
      install -Dm755 gpu-skia-suite-test "$dev/bin/glass-graphite"
      ln -s ${scene.dev}/bin/glass-software "$dev/bin/glass-software"
    ''}
    mkdir -p "$dev/lib/pkgconfig"
    cat > "$dev/lib/pkgconfig/gaybar-gpu.pc" <<PC
    executable=$out/libexec/gaybar-gpu-prepare
    Name: gaybar-gpu
    Description: Gaybar native DMA-BUF allocation service
    Version: 1
    PC
    runHook postInstall
  '';
  meta.platforms = lib.platforms.linux;
}
