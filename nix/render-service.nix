{
  lib,
  callPackage,
  buildPackages,
  llvmPackages,
  pkg-config,
  fontconfig,
  noto-fonts,
  sanitize ? false,
  withChecks ? sanitize,
  gaybar-skia ? callPackage ./skia.nix { },
  gaybar-simdutf ? callPackage ./simdutf.nix { },
}:
let
  stdenv = llvmPackages.libcxxStdenv;
  skia = gaybar-skia;
  fixtureSource = callPackage ./skia-source.nix { };
in
stdenv.mkDerivation {
  outputs = [
    "out"
    "dev"
  ];
  pname = "gaybar-render" + lib.optionalString withChecks "-check";
  version = "1";
  src = lib.fileset.toSource {
    root = ../.;
    fileset = lib.fileset.unions (
      [
        ../src/render/pq_table_gen.cc
        ../src/render/main.c
        ../src/render/service.c
        ../src/render/damage.c
        ../src/render/publication.c
        ../src/render/text.c
        ../src/render/renderer.cc
        ../src/render/glass.sksl
        ../src/material/shaders/lg_optics.inc
        ../src/material/shaders/lg_shape.inc
        (lib.fileset.fileFilter (file: file.hasExt "h") ../src/render)
        ../src/image/pixels.c
        (lib.fileset.fileFilter (file: file.hasExt "h") ../src/image)
        ../src/media/decode.h
        ../src/module/buffer.c
        ../src/module/buffer.h
        ../src/module/model_writer.c
        ../src/module/model_writer.h
        ../src/protocol/pixels.c
        ../src/protocol/preedit.c
        (lib.fileset.fileFilter (file: file.hasExt "c" || file.hasExt "h") ../src/material)
        ../src/scene/layout.c
        ../src/scene/flow.c
        ../src/scene/flex.c
        ../src/scene/box.c
        ../src/scene/layout_input.c
        ../src/scene/geometry.c
        ../src/scene/paint.c
        ../src/scene/image.c
        ../src/scene/hit.c
        (lib.fileset.fileFilter (file: file.hasExt "h") ../src/scene)
        ../src/worker/channel.c
        ../src/worker/channel_resource.c
        ../src/worker/rights.c
        ../src/worker/wire.c
        (lib.fileset.fileFilter (file: file.hasExt "h") ../src/worker)
        ../src/broker/block.h
        ../src/keyboard/limits.h
        (lib.fileset.fileFilter (file: file.hasExt "h") ../src/config)
        (lib.fileset.fileFilter (file: file.hasExt "h") ../src/model)
        (lib.fileset.fileFilter (file: file.hasExt "h") ../src/system)
        (lib.fileset.fileFilter (file: file.hasExt "h") ../src/protocol)
        ../vendor/freebsd
      ]
      ++ lib.optionals withChecks [
        (lib.fileset.fileFilter (file: file.hasExt "c") ../src/scene)
        ../src/config/prepared.c
        ../src/config/schema.c
        ../src/config/glob.c
        ../src/config/kdl.c
        ../src/config/kdl_reader.c
        ../src/config/export.c
        ../src/protocol/configuration.c
        ../src/protocol/configuration_select.c
        ../src/model/model.c
        ../src/model/binding.c
        ../tests/render_skia_suite_test.cc
        (lib.fileset.fileFilter (file: file.hasExt "h") ../tests)
      ]
    );
  };
  nativeBuildInputs = [ pkg-config ];
  buildInputs = [
    skia
    fontconfig
    gaybar-simdutf
  ];
  strictDeps = true;
  dontStrip = sanitize;
  enableParallelBuilding = true;
  NIX_CFLAGS_COMPILE = lib.optionalString sanitize "-gline-tables-only -fsanitize=address,undefined -fno-omit-frame-pointer";
  dontConfigure = true;
  buildPhase = ''
    runHook preBuild
    NIX_CFLAGS_COMPILE= ${lib.getExe' buildPackages.stdenv.cc "c++"} -std=c++20 -O2 -Isrc src/render/pq_table_gen.cc -o generate-pq-table
    ./generate-pq-table f64 > pq-f64.inc
    skia_cflags="$("$PKG_CONFIG" --cflags gaybar-skia fontconfig)"
    skia_libs="$("$PKG_CONFIG" --libs gaybar-skia fontconfig gaybar-simdutf)"
    text_cflags="$("$PKG_CONFIG" --cflags gaybar-simdutf)"
    text_libs="$("$PKG_CONFIG" --libs gaybar-simdutf)"
    cat > build.mk <<EOF
    CC_FLAGS := -std=c23 -O2 -D_GNU_SOURCE -Isrc -Isrc/material -isystem vendor $text_cflags
    CXX_FLAGS := -std=c++20 -O2 -fno-rtti -D_GNU_SOURCE -I. -Isrc -Isrc/material $skia_cflags
    PROD_OBJS := preedit.o main.o service.o damage.o publication.o text.o applelog.o mat_geometry.o material.o material_math.o panel.o layout.o flow.o flex.o box.o layout_input.o geometry.o paint.o image.o hit.o channel.o channel_resource.o rights.o wire.o pixel_wire.o pixel_asset.o renderer.o
    SCENE_OBJS := service.o renderer.o damage.o publication.o text.o preedit.o pixel_wire.o pixel_asset.o applelog.o mat_geometry.o material.o material_math.o panel.o layout.o flow.o flex.o box.o layout_input.o geometry.o paint.o image.o hit.o

    all: gaybar-render libgaybar-scene.a${lib.optionalString withChecks " libgaybar-scene-check.a render-skia-suite-test"}

    preedit.o: src/protocol/preedit.c
    	\$(CC) \$(CC_FLAGS) -c \$< -o \$@
    pixel_wire.o: src/protocol/pixels.c
    	\$(CC) \$(CC_FLAGS) -c \$< -o \$@
    pixel_asset.o: src/image/pixels.c
    	\$(CC) \$(CC_FLAGS) -c \$< -o \$@
    # Keep the explicit binary16 rounding points used by the wallpaper worker.
    MAT_COMPILE = \$(CC) \$(CC_FLAGS) -ffp-contract=off -c \$< -o \$@
    mat_geometry.o: src/material/geometry.c ; \$(MAT_COMPILE)
    applelog.o material.o material_math.o panel.o: %.o: src/material/%.c ; \$(MAT_COMPILE)
    main.o service.o damage.o publication.o text.o: %.o: src/render/%.c
    	\$(CC) \$(CC_FLAGS) -c \$< -o \$@
    layout.o flow.o flex.o box.o layout_input.o geometry.o paint.o image.o hit.o: %.o: src/scene/%.c
    	\$(CC) \$(CC_FLAGS) -c \$< -o \$@
    channel.o channel_resource.o rights.o wire.o: %.o: src/worker/%.c
    	\$(CC) \$(CC_FLAGS) -c \$< -o \$@
    renderer.o: src/render/renderer.cc pq-f64.inc
    	\$(CXX) \$(CXX_FLAGS) -c \$< -o \$@

    libgaybar-scene.a: \$(SCENE_OBJS)
    	\$(AR) rcsD \$@ \$(SCENE_OBJS)

    gaybar-render: \$(PROD_OBJS)
    	\$(CXX) -Wl,--as-needed -o \$@ \$(PROD_OBJS) $skia_libs
    EOF
    ${lib.optionalString withChecks ''
      check_cflags="$("$PKG_CONFIG" --cflags gaybar-simdutf)"
      check_libs="$("$PKG_CONFIG" --libs gaybar-skia fontconfig gaybar-simdutf)"
      mkdir -p check/scene check/config check/protocol check/model check/module
      cat >> build.mk <<EOF
      CHECK_C_FLAGS := -std=c23 -O2 -D_GNU_SOURCE -Isrc -isystem vendor $check_cflags
      CHECK_OBJS := check/scene/box_style.o check/scene/box_tree.o check/scene/cascade.o check/scene/presentation.o check/scene/styles.o check/scene/typography.o check/scene/view.o check/scene/view_program.o check/config/prepared.o check/config/schema.o check/config/glob.o check/config/kdl.o check/config/kdl_reader.o check/config/export.o check/protocol/configuration.o check/protocol/configuration_select.o check/model/model.o check/model/binding.o check/module/buffer.o check/module/model_writer.o

      check/%.o: src/%.c
      	\$(CC) \$(CHECK_C_FLAGS) -c \$< -o \$@

      libgaybar-scene-check.a: \$(CHECK_OBJS)
      	\$(AR) rcsD \$@ \$(CHECK_OBJS)

      check/render_skia_suite_test.o: tests/render_skia_suite_test.cc pq-f64.inc
      	\$(CXX) -std=c++20 -O2 -fno-rtti -Wno-missing-field-initializers -D_GNU_SOURCE -DGB_PQ_PRECOMPUTED -DGB_RENDER_SW_ONLY=1 -I. -Isrc -Itests -isystem vendor $skia_cflags $check_cflags -c \$< -o \$@

      render-skia-suite-test: check/render_skia_suite_test.o libgaybar-scene.a libgaybar-scene-check.a wire.o channel.o channel_resource.o rights.o
      	\$(CXX) -Wl,--as-needed -o \$@ check/render_skia_suite_test.o wire.o channel.o channel_resource.o rights.o libgaybar-scene.a libgaybar-scene-check.a $check_libs
      EOF
    ''}
    make -f build.mk -j"''${NIX_BUILD_CORES:-1}" CC="$CC" CXX="$CXX" AR="$AR"
    runHook postBuild
  '';
  doCheck = withChecks && stdenv.buildPlatform.canExecute stdenv.hostPlatform;
  checkPhase = lib.optionalString withChecks ''
    runHook preCheck
    ${lib.optionalString sanitize "export ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1"}
    mkdir -p fonts cache
    cp ${fixtureSource}/resources/fonts/{Variable,colr}.ttf fonts/
    export XDG_CACHE_HOME="$PWD/cache"
    printf '%s\n' '<fontconfig><dir>${noto-fonts}/share/fonts</dir><dir>'"$PWD/fonts"'</dir><cachedir prefix="xdg">fontconfig</cachedir></fontconfig>' > fontconfig.xml
    export FONTCONFIG_FILE="$PWD/fontconfig.xml"
    ./render-skia-suite-test
    runHook postCheck
  '';
  installPhase = ''
    runHook preInstall
    install -Dm755 gaybar-render "$out/bin/gaybar-render"
    install -Dm644 libgaybar-scene.a "$dev/lib/libgaybar-scene.a"
    ${lib.optionalString withChecks ''
      install -Dm644 libgaybar-scene-check.a "$dev/lib/libgaybar-scene-check.a"
      install -Dm755 render-skia-suite-test "$dev/bin/glass-software"
    ''}
    mkdir -p "$dev/lib/pkgconfig"
    cat > "$dev/lib/pkgconfig/gaybar-render.pc" <<EOF
    executable=$out/bin/gaybar-render
    Name: gaybar-render
    Description: Gaybar out-of-process font and scene renderer
    Version: 1
    EOF
    cat > "$dev/lib/pkgconfig/gaybar-scene.pc" <<EOF
    Name: gaybar-scene
    Description: Gaybar private scene library for the GPU worker
    Version: 1
    Libs: $dev/lib/libgaybar-scene.a $text_libs
    EOF
    runHook postInstall
  '';
  meta.platforms = lib.platforms.linux;
}
