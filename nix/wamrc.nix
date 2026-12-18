{
  lib,
  stdenv,
  callPackage,
  buildPackages,
  cmake,
  ninja,
  llvmPackages,
  zlib,
  zstd,
  libffi,
  libxml2,
}:
let
  canExecute = stdenv.buildPlatform.canExecute stdenv.hostPlatform;
  cpuBridge = lib.fileset.toSource {
    root = ../.;
    fileset = lib.fileset.unions [
      ../src/compiler/host_cpu.cc
      ../src/compiler/host_cpu.h
    ];
  };
in
stdenv.mkDerivation {
  pname = "gaybar-wamrc";
  version = "2.4.3-48381c35";
  src = callPackage ./wamr-source.nix { };
  cmakeDir = "../wamr-compiler";
  nativeBuildInputs = [
    cmake
    ninja
  ];
  buildInputs = [
    llvmPackages.llvm
    zlib
    zstd
    libffi
    libxml2
  ];
  cmakeFlags = [
    "-DCMAKE_BUILD_TYPE=Release"
    "-DLLVM_DIR=${llvmPackages.llvm.dev}/lib/cmake/llvm"
    "-DLLVM_LINK_LLVM_DYLIB=ON"
    "-DWAMR_BUILD_TARGET=${if stdenv.hostPlatform.isAarch64 then "AARCH64" else "X86_64"}"
    "-DWAMR_BUILD_SIMD=0"
    "-DWAMR_BUILD_LIBC_WASI=0"
    "-DWAMR_BUILD_LIBC_BUILTIN=0"
    "-DWAMR_BUILD_LIB_PTHREAD=0"
    "-DWAMR_BUILD_LIB_WASI_THREADS=0"
  ];
  postBuild = ''
    "$CXX" -std=c++23 -O2 -fPIC -ffunction-sections -fdata-sections \
      -I${llvmPackages.llvm.dev}/include -c ${cpuBridge}/src/compiler/host_cpu.cc -o gaybar-cpu.o
    "$AR" rcs libgaybar-cpu.a gaybar-cpu.o
  '';
  postInstall = ''
    mkdir -p "$out/lib/pkgconfig" "$out/include"
    cp libaotclib.a "$out/lib/libgaybar-aot.a"
    cp libvmlib.a "$out/lib/libgaybar-compiler-runtime.a"
    cp libgaybar-cpu.a "$out/lib/"
    cp ../core/iwasm/include/*.h "$out/include/"
    compiler_id="sha256:$(printf '%s' "$out" | sha256sum | cut -c1-64)"
    cat > "$out/include/gaybar_wamrc_build.h" <<EOF
    #ifndef GAYBAR_WAMRC_BUILD_H
    #define GAYBAR_WAMRC_BUILD_H
    #define GB_WAMRC_BUILD_ID "$compiler_id"
    #endif
    EOF
    ${
      if canExecute then
        ''
          cpu_libraries=$(${llvmPackages.llvm.dev}/bin/llvm-config --link-static --ldflags --libs targetparser --system-libs | tr '\n' ' ')
        ''
      else
        ''
          host_libs=$(${buildPackages.llvmPackages.llvm.dev}/bin/llvm-config --link-static --libs targetparser | tr '\n' ' ')
          cpu_libraries="-L${llvmPackages.llvm.lib}/lib $host_libs -lrt -ldl -lpthread -lm -lz -L${lib.getLib zstd}/lib -lzstd"
        ''
    }
    cat > "$out/lib/pkgconfig/gaybar-cpu.pc" <<EOF
    prefix=$out
    libdir=\''${prefix}/lib
    Name: gaybar-cpu
    Description: Prepared CPU facts without the full LLVM compiler runtime
    Version: 2.4.3
    Libs: -L\''${libdir} -lgaybar-cpu -L${lib.getLib zlib}/lib -L${lib.getLib libxml2}/lib $cpu_libraries -lstdc++
    EOF
    cat > "$out/lib/pkgconfig/gaybar-wamrc.pc" <<EOF
    prefix=$out
    libdir=\''${prefix}/lib
    includedir=\''${prefix}/include
    Name: gaybar-wamrc
    Description: Pinned WAMR compiler embedding API
    Version: 2.4.3
    Libs: -L\''${libdir} -lgaybar-aot -lgaybar-compiler-runtime -L${llvmPackages.llvm.lib}/lib -lLLVM -lstdc++ -lm -ldl -lpthread
    Cflags: -I\''${includedir} -I${llvmPackages.llvm.dev}/include -DWASM_ENABLE_DEBUG_AOT=0
    EOF
  '';
  meta = {
    description = "Pinned WAMR AOT compiler for Gaybar's trusted artifact pipeline";
    license = [
      lib.licenses.asl20
      lib.licenses.llvm-exception
    ];
    platforms = [
      "x86_64-linux"
      "aarch64-linux"
    ];
    mainProgram = "wamrc";
  };
}
