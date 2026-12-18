args@{
  lib,
  stdenv,
  callPackage,
  pkg-config,
  wabt,
  openssl,
  libblake3,
  libidn2,
  libdrm,
  vulkan-headers,
  vulkan-loader,
  libjpeg,
  libpng,
  libwebp,
  libtiff,
  lcms2,
  zlib,
  mpd,
  systemd,
  dbus,
  bubblewrap,
  wayland-scanner,
  noto-fonts,
  gaybar-wamr ? callPackage ./wamr.nix { },
  gaybar-wamrc ? callPackage ./wamrc.nix { },
  gaybar-guest ? callPackage ./guest-toolchain.nix { },
  gaybar-workspace-provider ? callPackage ./workspace-provider.nix { },
  gaybar-workspace-firmware ? callPackage ./workspace-firmware.nix { },
  gaybar-workspace-kernel ? callPackage ./workspace-kernel.nix { },
  gaybar-workspace-disk ? callPackage ./workspace-disk.nix { },
  gaybar-gpu ? callPackage ./gpu-service.nix { },
  gaybar-render ? callPackage ./render-service.nix { },
  gaybar-media ? callPackage ./media-codec.nix { },
  wallpaper-shaders ? callPackage ./wallpaper-shaders.nix { },
  gaybar-simdutf ? callPackage ./simdutf.nix { },
  gaybar-bus-codec ? callPackage ./bus-codec.nix { },
  gaybar-wayland ? callPackage ./wayland.nix { },
  gaybar-keyboard ? callPackage ./keyboard.nix { },
  gaybar-civil-dependencies ? callPackage ./civil-dependencies.nix { },
  # Tracy client library: headers plus libTracyClient.so.  Deliberately not
  # named `tracy`: callPackage would fill that from nixpkgs' own `tracy`, the
  # profiler GUI with its wayland/freetype/... closure.
  tracy-client,
  # Instrumented build: defines TRACY_ENABLE and links the client.
  withTracy ? false,
  withChecks ? false,
  sanitize ? "",
}:
let
  isSanitized = sanitize != "";
in
stdenv.mkDerivation {
  pname =
    "gaybar"
    + lib.optionalString withTracy "-tracy"
    + lib.optionalString withChecks "-tests"
    + lib.optionalString isSanitized "-sanitized";
  version = "0.1.0";

  # Production package builds depend strictly on production sources: editing
  # tests/, docs/, examples/, scripts/, nix/, or flake.nix causes zero rebuild.
  src = lib.fileset.toSource {
    root = ../.;
    fileset = lib.fileset.unions (
      [
        ../Makefile
        ../src/wayland/srgb.icc
        ../src/material/shaders/lg_shape.inc
        ../src/wallpaper/shaders/native_tint_ramp.rgba16f
        ../src/wallpaper/shaders/native_tint_gradient.bin
        (lib.fileset.fileFilter (file: file.hasExt "kdl") ../src/config/templates)
        (lib.fileset.difference (lib.fileset.fileFilter (file: file.hasExt "c" || file.hasExt "h") ../src) (
          lib.fileset.unions [
            ../src/gpu/points.c
            ../src/gpu/nodes.c
            ../src/gpu/worker.c
            ../src/gpu/live.c
            ../src/render/main.c
            ../src/render/service.c
            ../src/workspace/provider.c
            ../src/workspace/terminal.c
            ../src/workspace/guest
          ]
        ))
        ../vendor/linux-6.18/io_uring.h
        ../vendor/freebsd/tree.h
        ../vendor/freebsd/LICENSE
        ../vendor/xxhash
        (lib.fileset.fileFilter (file: file.hasExt "xml") ../protocol)
      ]
      ++ lib.optionals withChecks [
        ../src/workspace/terminal.c
        ../tests
        ../examples
      ]
    );
  };

  __structuredAttrs = true;
  outputs = [ "out" ];
  disallowedRequisites = lib.optionals (!isSanitized) [
    gaybar-wamr
    gaybar-wamrc
  ];
  strictDeps = true;
  dontStrip = isSanitized;
  hardeningDisable = lib.optionals isSanitized [ "fortify" ];

  nativeBuildInputs = [
    pkg-config
    wabt
    gaybar-guest
    gaybar-workspace-provider
    gaybar-bus-codec
    wayland-scanner
  ];
  # TracyC.h expands to nothing without TRACY_ENABLE; a plain build references
  # neither the library nor its store path.
  buildInputs = [
    tracy-client
    gaybar-wamr
    gaybar-wamrc
    openssl
    (libblake3.override { useTBB = false; })
    libidn2
    libdrm
    vulkan-headers
    vulkan-loader
    libjpeg
    libpng
    libwebp
    libtiff
    lcms2
    zlib
    gaybar-wayland
    gaybar-keyboard
    gaybar-render
    gaybar-gpu
    gaybar-media
    gaybar-simdutf
    gaybar-civil-dependencies
  ]
  ++ lib.optional withChecks systemd;

  makeFlags = [
    "PROFILE=release"
    "WALLPAPER_SHADER_DIR=${wallpaper-shaders}"
    "NIX_IMMUTABLE_BUNDLE=${placeholder "out"}/libexec/gaybar/."
    # stdenv only sets a shell variable `prefix`; Make sees exported variables.
    "prefix=${placeholder "out"}"
  ]
  ++ lib.optional withTracy "TRACY=1"
  ++ lib.optional isSanitized "SANITIZE=${sanitize}"
  ++ lib.optional (!stdenv.buildPlatform.canExecute stdenv.hostPlatform) "INSTALL_COMPLETIONS=0";
  enableParallelBuilding = true;

  doCheck = withChecks && stdenv.buildPlatform.canExecute stdenv.hostPlatform;
  nativeCheckInputs = lib.optionals withChecks [
    mpd
    dbus
    bubblewrap
  ];
  checkPhase = lib.optionalString withChecks ''
    runHook preCheck
    ${lib.optionalString isSanitized "export ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1"}
    if [ ! -s /etc/machine-id ]; then
      mkdir -p "$TMPDIR/etc"
      cp -a /etc/. "$TMPDIR/etc/"
      chmod -R u+w "$TMPDIR/etc"
      printf '0123456789abcdef0123456789abcdef\n' > "$TMPDIR/etc/machine-id"
      bwrap --dev-bind / / --ro-bind "$TMPDIR/etc" /etc \
        make -j"''${NIX_BUILD_CORES:-1}" "''${makeFlags[@]}" check
    else
      make -j"''${NIX_BUILD_CORES:-1}" "''${makeFlags[@]}" check
    fi
    runHook postCheck
  '';

  env = {
    BUS_CODEC_ARCHIVE = "${gaybar-bus-codec}/lib/libgaybar_bus_codec.a";
    BUS_CODEC_LICENSES = "${gaybar-bus-codec}/share/licenses/gaybar-bus-codec";
    WORKSPACE_PROVIDER = "${gaybar-workspace-provider}/share/gaybar/linux-rv64.wasm";
    WORKSPACE_LICENSES = "${gaybar-workspace-provider}/share/licenses/workspace";
    WORKSPACE_FIRMWARE = "${gaybar-workspace-firmware}/fw_jump.bin";
    WORKSPACE_KERNEL = "${gaybar-workspace-kernel}/Image";
    WORKSPACE_DISK = "${gaybar-workspace-disk}/workspace.ext4";
    WORKSPACE_EXTENTS = "${gaybar-workspace-disk}/extent-map.h";
    WORKSPACE_FIRMWARE_LICENSES = "${gaybar-workspace-firmware}";
    WORKSPACE_KERNEL_LICENSE = "${gaybar-workspace-kernel}/COPYING";
  }
  // lib.optionalAttrs withChecks {
    GB_TEST_FONT_DIR = "${noto-fonts}/share/fonts";
    GB_TEST_MPD = lib.getExe mpd;
    GB_TEST_DBUS = "${lib.getBin dbus}/bin/dbus-daemon";
  };

  postInstall = lib.optionalString (withChecks && !isSanitized) ''
    for runner in build/*/tests/wayland_run_suite_test; do
      if [ -x "$runner" ]; then
        install -Dm555 "$runner" "$out/libexec/gaybar-tests/wayland_run_suite_test"
      fi
    done
    for aot_dir in build/*/test-cache/gaybar/aot; do
      if [ -d "$aot_dir" ]; then
        mkdir -p "$out/share/gaybar-tests/aot"
        cp -a "$aot_dir/." "$out/share/gaybar-tests/aot/"
      fi
    done
  '';

  passthru = {
    # nix build .#default.tracy -- same toolchain and sources, TRACY_ENABLE on.
    tracy = callPackage ./package.nix (args // { withTracy = true; });
  };

  meta = {
    description = "Wayland bar with capability-scoped WAMR providers and raw io_uring";
    license = [
      lib.licenses.mit
      lib.licenses.bsd2
    ];
    platforms = lib.platforms.linux;
    mainProgram = "gaybar";
  };
}
