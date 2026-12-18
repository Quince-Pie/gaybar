let
  lock = builtins.fromJSON (builtins.readFile ../../flake.lock);
  nixpkgsSource = builtins.fetchTree lock.nodes.nixpkgs.locked;
  tracySource = builtins.fetchTree lock.nodes.tracy-flake.locked;
  pkgs = import nixpkgsSource.outPath { system = "x86_64-linux"; };
  inherit (pkgs) lib;
  cross = pkgs.pkgsCross.aarch64-multiplatform.extend (
    final: prev: {
      # libdicom builds and runs its C dictionary generator on the build machine.
      libdicom = prev.libdicom.overrideAttrs (old: {
        depsBuildBuild = (old.depsBuildBuild or [ ]) ++ [ final.buildPackages.uthash ];
      });
      vips = prev.vips.overrideAttrs (old: {
        # Meson runs this GIR transformer while producing the documentation.
        nativeBuildInputs = (old.nativeBuildInputs or [ ]) ++ [ final.buildPackages.python3 ];
        postPatch = ''
          patchShebangs --build doc/fixup-gir-for-doc.py
        ''
        + (old.postPatch or "");
      });
    }
  );
  prefix = cross.stdenv.cc.targetPrefix;

  kernel = pkgs.callPackage ./aarch64-kernel.nix { };

  crossToolAliases = pkgs.runCommand "gaybar-aarch64-tool-aliases" { } ''
    mkdir -p "$out/bin"
    ln -s ${cross.llvmPackages.libcxxStdenv.cc}/bin/${prefix}clang "$out/bin/clang"
    ln -s ${cross.llvmPackages.libcxxStdenv.cc}/bin/${prefix}clang++ "$out/bin/clang++"
    ln -s ${cross.llvmPackages.libcxxStdenv.cc.bintools}/bin/${prefix}ar "$out/bin/ar"
    ln -s ${cross.buildPackages.pkg-config}/bin/${prefix}pkg-config "$out/bin/pkg-config"
  '';

  fontationsPath = ../../nix/fontations.nix;
  mediaSkiaPath = ../../nix/media-skia.nix;
  skiaPath = ../../nix/skia.nix;
  waylandPath = ../../nix/wayland.nix;
  renderServicePath = ../../nix/render-service.nix;

  fontations =
    (cross.callPackage fontationsPath {
      rustc = cross.buildPackages.rustc;
      cargo = cross.buildPackages.cargo;
      makeRustPlatform = cross.buildPackages.makeRustPlatform;
    }).overrideAttrs
      (old: {
        nativeBuildInputs = (old.nativeBuildInputs or [ ]) ++ [ pkgs.stdenv.cc ];
        doCheck = false;
        env = {
          CXX_aarch64_unknown_linux_gnu = "${cross.llvmPackages.libcxxStdenv.cc}/bin/${prefix}clang++";
          CC_aarch64_unknown_linux_gnu = "${cross.llvmPackages.libcxxStdenv.cc}/bin/${prefix}clang";
          CXX_x86_64_unknown_linux_gnu = "${pkgs.llvmPackages.clang}/bin/clang++";
          CC_x86_64_unknown_linux_gnu = "${pkgs.llvmPackages.clang}/bin/clang";
          CARGO_TARGET_AARCH64_UNKNOWN_LINUX_GNU_LINKER = "${cross.llvmPackages.libcxxStdenv.cc}/bin/${prefix}clang";
          CXXSTDLIB = "c++";
        };
      });

  wayland = (cross.callPackage waylandPath { }).overrideAttrs (_: {
    doCheck = false;
  });

  mediaSkia = (cross.callPackage mediaSkiaPath { }).overrideAttrs (old: {
    nativeBuildInputs = old.nativeBuildInputs ++ [ crossToolAliases ];
  });

  customCallPackage =
    fn: args:
    if fn == fontationsPath then
      fontations
    else if fn == mediaSkiaPath then
      mediaSkia
    else if fn == waylandPath then
      wayland
    else if fn == skiaPath then
      skia
    else if fn == renderServicePath then
      render
    else
      cross.callPackage fn args;

  skia =
    (cross.callPackage skiaPath {
      callPackage = customCallPackage;
    }).overrideAttrs
      (old: {
        nativeBuildInputs = old.nativeBuildInputs ++ [ crossToolAliases ];
      });

  simdutf = (cross.callPackage ../../nix/simdutf.nix { }).overrideAttrs (_: {
    doCheck = false;
    buildPhase = ''
      runHook preBuild
      cmake --build . --parallel "$NIX_BUILD_CORES" --target simdutf
      runHook postBuild
    '';
  });

  wamr = (cross.callPackage ../../nix/wamr.nix { }).overrideAttrs (old: {
    cmakeFlags = old.cmakeFlags ++ [ "-DWAMR_BUILD_TARGET=AARCH64" ];
  });

  wamrc = (cross.callPackage ../../nix/wamrc.nix { }).overrideAttrs (old: {
    cmakeFlags = old.cmakeFlags ++ [ "-DWAMR_BUILD_TARGET=AARCH64" ];
    postInstall =
      lib.replaceStrings
        [
          "cpu_libraries=$(${cross.llvmPackages.llvm.dev}/bin/llvm-config --link-static --ldflags --libs targetparser --system-libs | tr '\\n' ' ')"
        ]
        [
          ''
            if ${cross.llvmPackages.llvm.dev}/bin/llvm-config --version >/dev/null 2>&1; then
              cpu_libraries=$(${cross.llvmPackages.llvm.dev}/bin/llvm-config --link-static --ldflags --libs targetparser --system-libs | tr '\n' ' ')
            else
              cpu_libraries="-L${cross.llvmPackages.llvm.lib}/lib -lLLVM -lrt -ldl -lpthread -lm -lz -L${lib.getLib cross.zstd}/lib -lzstd"
            fi
          ''
        ]
        old.postInstall;
  });

  render =
    (cross.callPackage renderServicePath {
      callPackage = customCallPackage;
      gaybar-skia = skia;
      gaybar-simdutf = simdutf;
    }).overrideAttrs
      (old: {
        nativeBuildInputs = old.nativeBuildInputs ++ [ crossToolAliases ];
        doCheck = false;
      });

  media =
    (cross.callPackage ../../nix/media-codec.nix {
      callPackage = customCallPackage;
    }).overrideAttrs
      (old: {
        nativeBuildInputs = old.nativeBuildInputs ++ [ crossToolAliases ];
        buildInputs = [
          mediaSkia
          cross.lcms2
        ];
        doCheck = false;
      });

  keyboard = cross.callPackage ../../nix/keyboard.nix {
    libx11 = pkgs.libx11;
    xkeyboard_config = pkgs.xkeyboard_config;
  };

  gpu =
    (cross.callPackage ../../nix/gpu-service.nix {
      callPackage = customCallPackage;
      gaybar-simdutf = simdutf;
    }).overrideAttrs
      (old: {
        nativeBuildInputs = old.nativeBuildInputs ++ [ crossToolAliases ];
        doCheck = false;
      });

  civil = cross.callPackage ../../nix/civil-dependencies.nix { };
  tracyClient = (cross.callPackage "${tracySource.outPath}/package.nix" { }).client;

  local = import ../../nix/local.nix;
  guest = pkgs.callPackage ../../nix/guest-toolchain.nix { };
  workspaceProvider = local.packages.x86_64-linux.workspace-provider;
  workspaceFirmware = local.packages.x86_64-linux.workspace-firmware;
  workspaceKernel = local.packages.x86_64-linux.workspace-kernel;
  workspaceDisk = local.packages.x86_64-linux.workspace-disk;
  busCodec = (pkgs.callPackage ../../nix/bus-codec.nix { }).overrideAttrs (_: {
    doCheck = false;
  });

  # The provider fixtures use local WAV files, MPD's database and null outputs.
  mpd = cross.mpd.override {
    features = [
      "audiofile"
      "sqlite"
      "icu"
      "pcre"
    ];
  };

  gaybarAarch64 =
    (cross.callPackage ../../nix/package.nix {
      inherit mpd;
      gaybar-wallpaper = cross.callPackage ../../nix/wallpaper.nix {
        gaybar-wayland = wayland;
        wallpaper-shaders = local.packages.x86_64-linux.wallpaper-shaders;
      };
      gaybar-wamr = wamr;
      gaybar-wamrc = wamrc;
      gaybar-guest = guest;
      gaybar-workspace-provider = workspaceProvider;
      gaybar-workspace-firmware = workspaceFirmware;
      gaybar-workspace-kernel = workspaceKernel;
      gaybar-workspace-disk = workspaceDisk;
      gaybar-bus-codec = busCodec;
      gaybar-gpu = gpu;
      gaybar-render = render;
      gaybar-media = media;
      gaybar-simdutf = simdutf;
      gaybar-wayland = wayland;
      gaybar-keyboard = keyboard;
      gaybar-civil-dependencies = civil;
      tracy-client = tracyClient;
    }).overrideAttrs
      (old: {
        nativeBuildInputs = [
          cross.buildPackages.pkg-config
          pkgs.wabt
          guest
          workspaceProvider
          busCodec
          pkgs.wayland-scanner
          pkgs.removeReferencesTo
        ];
        nativeCheckInputs = [ ];
        doCheck = false;
        env = (old.env or { }) // {
          WAT2WASM = lib.getExe' pkgs.wabt "wat2wasm";
          WAYLAND_SCANNER = lib.getExe pkgs.wayland-scanner;
          INSTALL_COMPLETIONS = "0";
        };
      });

  gaybarAarch64Tests = gaybarAarch64.overrideAttrs (old: {
    pname = "gaybar-aarch64-tests";
    buildInputs = (old.buildInputs or [ ]) ++ [ cross.systemdLibs ];
    src = lib.fileset.toSource {
      root = ../..;
      fileset = lib.fileset.unions [
        ../../Makefile
        ../../protocol
        ../../src
        ../../tests
        ../../vendor
      ];
    };
    disallowedRequisites = [ ];
    outputChecks = { };
    postPatch = (old.postPatch or "") + ''
      # Under MTTCG full-system emulation, cold LLVM AOT compilation in
      # gaybar-compiler takes ~8-16s rather than native <1s; widen watchdog ceilings.
      substituteInPlace tests/support.h \
        --replace-quiet "5'000'000'000" "60'000'000'000"
      substituteInPlace src/app/live.c \
        --replace-quiet ".call_timeout_ns = 5'000'000'000" ".call_timeout_ns = 60'000'000'000"
      substituteInPlace src/app/preview.c \
        --replace-quiet "ckd_add(end, now, 5'000'000'000)" "ckd_add(end, now, 60'000'000'000)"
      substituteInPlace src/app/run.c \
        --replace-quiet ".timeout_ns = 10'000'000'000" ".timeout_ns = 60'000'000'000"
      substituteInPlace src/main.c \
        --replace-quiet ".timeout_ns = 5'000'000'000" ".timeout_ns = 60'000'000'000"
    '';
    buildFlags = [
      "all"
      "check-build"
    ];
    installPhase = ''
      runHook preInstall
      bdir=$(echo build/*-release)
      mkdir -p "$out"
      cp -R "$bdir"/. "$out/"
      runHook postInstall
    '';
  });
in
{
  inherit
    pkgs
    cross
    kernel
    gaybarAarch64
    gaybarAarch64Tests
    render
    gpu
    media
    ;
  tools = pkgs.writeText "gaybar-aarch64-vm-tools.env" ''
    QEMU_AARCH64=${pkgs.qemu}/bin/qemu-system-aarch64
    LLVM_READELF=${pkgs.llvmPackages.llvm}/bin/llvm-readelf
    CPIO_BIN=${pkgs.cpio}/bin/cpio
    AARCH64_KERNEL=${kernel}
    AARCH64_MPD=${lib.getExe mpd}
    AARCH64_DBUS=${lib.getBin cross.dbus}/bin/dbus-daemon
    AARCH64_BASH=${cross.bash}/bin/bash
    AARCH64_BUSYBOX=${cross.pkgsStatic.busybox}
    AARCH64_SETPRIV=${lib.getBin cross.util-linux}/bin/setpriv
    AARCH64_GAYBAR=${gaybarAarch64}
    AARCH64_TESTS=${gaybarAarch64Tests}
    TEST_FONT_DIR=${pkgs.noto-fonts}/share/fonts
  '';
}
