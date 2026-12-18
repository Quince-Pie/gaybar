{ pkgs }:
pkgs.mkShell {
  packages = with pkgs; [
    gcc
    go
    (callPackage ./simdutf.nix { })
    llvmPackages.clang-unwrapped
    lld
    cmake
    ninja
    gnumake
    pkg-config
    wabt
    curl
    jq
    time
    strace
    util-linux
    freetype
    harfbuzz
    fontconfig
    systemd
    dbus
    rustc
    rustfmt
    cargo
  ];
  hardeningDisable = [ "all" ];
  LLVM_DIR = "${pkgs.llvmPackages.llvm.dev}/lib/cmake/llvm";
  WASI_LIBC = "${pkgs.pkgsCross.wasi32.wasilibc}";
  WASI_HEADERS = "${pkgs.pkgsCross.wasi32.wasilibc.dev}";
  WASI_RT = "${pkgs.pkgsCross.wasi32.llvmPackages.compiler-rt}";
}
