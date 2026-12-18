{
  description = "Gaybar: Wayland-only, WAMR modules, raw io_uring, Linux 6.18";

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";
    tracy-flake = {
      url = "github:Quince-Pie/tracy-flake";
      # One nixpkgs instantiation for both flakes, and one glibc/libstdc++ for
      # the program and the Tracy client it links against.
      inputs.nixpkgs.follows = "nixpkgs";
    };
  };

  outputs =
    {
      nixpkgs,
      tracy-flake,
      ...
    }:
    let
      inherit (nixpkgs) lib;

      # mold cannot emit Mach-O and wild only links Linux ELF, so the toolchain
      # matrix is Linux-only.  Darwin needs its own toolchains.nix.
      systems = [
        "x86_64-linux"
        "aarch64-linux"
      ];

      # Everything system-specific is computed once here and projected into the
      # outputs below.  `legacyPackages` is the instantiation tracy-flake uses
      # too (see `follows`), so nixpkgs is evaluated once per system.
      perSystem = lib.genAttrs systems (
        system:
        let
          pkgs = nixpkgs.legacyPackages.${system};
          tracy = tracy-flake.packages.${system};
          toolchains = import ./nix/toolchains.nix { inherit pkgs; };
          toolchainTest = pkgs.callPackage ./nix/toolchain-test.nix { };

          wallpaper-shaders = pkgs.callPackage ./nix/wallpaper-shaders.nix { };

          niri-glass = pkgs.callPackage ./nix/niri-glass.nix { };
          glass-tools = pkgs.callPackage ./nix/glass-tools.nix { };
          glass-parity = pkgs.callPackage ./nix/glass-parity.nix { inherit wallpaper-shaders; };

          packages = lib.mapAttrs (
            _: toolchain:
            pkgs.callPackage ./nix/package.nix {
              inherit (toolchain) stdenv;
              inherit wallpaper-shaders;
              tracy-client = tracy.tracy-client;
            }
          ) toolchains;

          testsGcc = pkgs.callPackage ./nix/package.nix {
            inherit (toolchains.gcc-mold) stdenv;
            inherit wallpaper-shaders;
            tracy-client = tracy.tracy-client;
            withChecks = true;
          };

          testsClangSanitized = pkgs.callPackage ./nix/package.nix {
            inherit (toolchains.clang-mold) stdenv;
            inherit wallpaper-shaders;
            tracy-client = tracy.tracy-client;
            withChecks = true;
            sanitize = "address,undefined";
          };

          devShells = lib.mapAttrs (
            name: toolchain:
            import ./nix/shell.nix {
              inherit pkgs name;
              inherit (toolchain) stdenv;
              package = packages.${name};
              tracy = tracy.tracy;
            }
          ) toolchains;

          formatter = pkgs.nixfmt-tree.override {
            # Byte-identical Rust port: the Haskell nixfmt drags the Haskell
            # package set into every `nix flake check` evaluation.
            nixfmtPackage = pkgs.nixfmt-rs;
            runtimeInputs = [
              pkgs.clang-tools
              pkgs.rustfmt
            ];
            settings = {
              # Anchor treefmt here even when the project is not a git repository.
              tree-root-file = "flake.nix";
              formatter.rustfmt = {
                command = "rustfmt";
                options = [
                  "--edition"
                  "2024"
                ];
                includes = [
                  "src/module/**/*.rs"
                ];
              };
              formatter.rustfmt-niri = {
                command = "rustfmt";
                options = [
                  "--edition"
                  "2021"
                  "--config"
                  "skip_children=true"
                ];
                includes = [ "integrations/niri/*.rs" ];
              };
              formatter.clang-format = {
                command = "clang-format";
                options = [ "-i" ];
                includes = [
                  "*.c"
                  "*.cc"
                  "*.h"
                ];
                excludes = [
                  "vendor/**"
                  "build/**"
                ];
              };
            };
          };

          # Only what the formatters read; never build/ or result/.
          formattedSources = lib.fileset.toSource {
            root = ./.;
            fileset = lib.fileset.unions [
              ./.clang-format
              ./flake.nix
              ./nix
              (lib.fileset.fileFilter (file: file.hasExt "c" || file.hasExt "rs") ./integrations/niri)
              (lib.fileset.fileFilter (
                file: file.hasExt "c" || file.hasExt "cc" || file.hasExt "h" || file.hasExt "rs"
              ) ./src)
              (lib.fileset.fileFilter (file: file.hasExt "c" || file.hasExt "cc" || file.hasExt "h") ./tests)
            ];
          };
        in
        {
          packages = packages // {
            default = packages.gcc-mold;
            wamrc = pkgs.callPackage ./nix/wamrc.nix { };
            fontations = pkgs.callPackage ./nix/fontations.nix { };
            skia = pkgs.callPackage ./nix/skia.nix { };
            media-codec = pkgs.callPackage ./nix/media-codec.nix { };
            inherit wallpaper-shaders;
            inherit niri-glass glass-tools glass-parity;
            glass-live-check = pkgs.callPackage ./nix/glass-live-check.nix {
              inherit niri-glass glass-tools glass-parity;
              gaybar = packages.gcc-mold;
            };
            text-bench = pkgs.callPackage ./nix/text-bench.nix { };
            glass-shaders = pkgs.callPackage ./nix/glass-shaders.nix { };
            gpu-service = pkgs.callPackage ./nix/gpu-service.nix { };
            render-service = pkgs.callPackage ./nix/render-service.nix { };
            workspace-firmware = pkgs.callPackage ./nix/workspace-firmware.nix { };
            workspace-kernel = pkgs.callPackage ./nix/workspace-kernel.nix { };
            workspace-disk = pkgs.callPackage ./nix/workspace-disk.nix { };
            workspace-provider = pkgs.callPackage ./nix/workspace-provider.nix { };
            simdutf = pkgs.callPackage ./nix/simdutf.nix { };
            bus-codec = pkgs.callPackage ./nix/bus-codec.nix { };
            wayland = pkgs.callPackage ./nix/wayland.nix { };
            icu-civil = pkgs.callPackage ./nix/icu-civil.nix { };
          };
          devShells = devShells // {
            default = devShells.gcc;
            research = import ./nix/research-shell.nix { inherit pkgs; };
            render = import ./nix/render-shell.nix { inherit pkgs; };
            kernel-test = import ./nix/kernel-test-shell.nix {
              inherit pkgs;
              package = packages.gcc-mold;
            };
          };
          inherit formatter;
          checks =
            lib.mapAttrs' (name: package: lib.nameValuePair "build-${name}" package) packages
            // lib.mapAttrs' (
              name: toolchain:
              lib.nameValuePair "toolchain-${name}" (toolchainTest {
                inherit (toolchain) compiler linker;
                package = packages.${name};
              })
            ) toolchains
            // {
              # Instrumented production build linked against libTracyClient.
              tracy = packages.gcc-mold.tracy;
              tests-gcc = testsGcc;
              tests-clang-sanitized = testsClangSanitized;
              gpu-stack-sanitized = pkgs.callPackage ./nix/gpu-service.nix {
                sanitize = true;
                withChecks = true;
                instrumentSkia = true;
              };
              glass-plans = glass-tools;
              gpu-sanitized = pkgs.callPackage ./nix/gpu-service.nix {
                sanitize = true;
                withChecks = true;
              };
              renderer-sanitized = pkgs.callPackage ./nix/render-service.nix {
                sanitize = true;
                withChecks = true;
              };
              media-sanitized = pkgs.callPackage ./nix/media-codec.nix {
                sanitize = true;
                withChecks = true;
              };
              workspace-provider-boot = pkgs.callPackage ./nix/workspace-provider-check.nix {
                gaybar = packages.gcc-mold;
                testSuite = testsGcc;
              };
              formatting =
                pkgs.runCommandLocal "formatting"
                  {
                    nativeBuildInputs = [ formatter ];
                  }
                  ''
                    cp -R --no-preserve=mode ${formattedSources} source
                    treefmt --ci --working-dir source
                    touch "$out"
                  '';
            };
        }
      );
    in
    {
      packages = lib.mapAttrs (_: s: s.packages) perSystem;
      devShells = lib.mapAttrs (_: s: s.devShells) perSystem;
      checks = lib.mapAttrs (_: s: s.checks) perSystem;
      formatter = lib.mapAttrs (_: s: s.formatter) perSystem;

      # `nixpkgs.overlays = [ gaybar.overlays.default ]` gives `pkgs.gaybar`,
      # built with that nixpkgs' default toolchain.
      overlays.default = lib.composeManyExtensions [
        tracy-flake.overlays.default
        (final: _prev: {
          gaybar = final.callPackage ./nix/package.nix {
            tracy-client = final.tracy.client;
            wallpaper-shaders = perSystem.${final.stdenv.buildPlatform.system}.packages.wallpaper-shaders;
          };
        })
      ];
    };
}
