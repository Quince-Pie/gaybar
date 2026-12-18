{
  runCommand,
  llvmPackages,
  pkgsCross,
}:
runCommand "gaybar-guest-toolchain" { } ''
  mkdir -p "$out/lib/pkgconfig" "$out/nix-support"
  # This is a build-time compiler, not a target library. strictDeps deliberately
  # excludes nativeBuildInputs from the target pkg-config path.
  cat > "$out/nix-support/setup-hook" <<'EOF'
  : "''${WASM_CC:=${llvmPackages.clang-unwrapped}/bin/clang}"
  : "''${WASM_LD:=${llvmPackages.lld}/bin/wasm-ld}"
  : "''${WASI_LIBC:=${pkgsCross.wasi32.wasilibc}}"
  : "''${WASI_HEADERS:=${pkgsCross.wasi32.wasilibc.dev}}"
  : "''${WASI_BUILTINS:=${pkgsCross.wasi32.llvmPackages.compiler-rt}/lib/wasip1/libclang_rt.builtins-wasm32.a}"
  export WASM_CC WASM_LD WASI_LIBC WASI_HEADERS WASI_BUILTINS
  EOF
  cat > "$out/lib/pkgconfig/gaybar-guest.pc" <<EOF
  wasm_cc=${llvmPackages.clang-unwrapped}/bin/clang
  wasm_ld=${llvmPackages.lld}/bin/wasm-ld
  wasi_libc=${pkgsCross.wasi32.wasilibc}
  wasi_headers=${pkgsCross.wasi32.wasilibc.dev}
  wasi_builtins=${pkgsCross.wasi32.llvmPackages.compiler-rt}/lib/wasip1/libclang_rt.builtins-wasm32.a
  Name: gaybar-guest
  Description: Pinned freestanding Wasm provider compiler and allocator
  Version: 1
  EOF
''
