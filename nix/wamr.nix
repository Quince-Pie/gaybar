{
  lib,
  stdenv,
  callPackage,
  cmake,
  ninja,
  memory64 ? false,
}:
stdenv.mkDerivation {
  pname = if memory64 then "gaybar-wamr-memory64" else "gaybar-wamr";
  version = "2.4.3-48381c35";
  src = callPackage ./wamr-source.nix { };
  postPatch = ''
    substituteInPlace core/shared/platform/common/posix/posix_memmap.c \
      --replace-fail 'defined(MADV_HUGEPAGE)' '0'
  '';
  nativeBuildInputs = [
    cmake
    ninja
  ];
  cmakeFlags = [
    "-DBUILD_SHARED_LIBS=OFF"
    "-DCMAKE_BUILD_TYPE=Release"
    "-DCMAKE_POSITION_INDEPENDENT_CODE=ON"
    "-DWAMR_BUILD_PLATFORM=linux"
    "-DWAMR_BUILD_INTERP=1"
    "-DWAMR_BUILD_FAST_INTERP=${if memory64 then "0" else "1"}"
    "-DWAMR_BUILD_AOT=1"
    "-DWAMR_BUILD_JIT=0"
    "-DWAMR_BUILD_FAST_JIT=0"
    "-DWAMR_BUILD_LIBC_BUILTIN=0"
    "-DWAMR_BUILD_LIBC_WASI=0"
    "-DWAMR_BUILD_THREAD_MGR=1"
    "-DWAMR_BUILD_LIB_PTHREAD=0"
    "-DWAMR_BUILD_SHARED_MEMORY=0"
    "-DWAMR_BUILD_SHARED_HEAP=0"
    "-DWAMR_BUILD_MEMORY64=${if memory64 then "1" else "0"}"
    "-DWAMR_BUILD_SIMD=0"
    "-DWAMR_DISABLE_HW_BOUND_CHECK=1"
    "-DWAMR_DISABLE_STACK_HW_BOUND_CHECK=1"
    "-DWAMR_DISABLE_WRITE_GS_BASE=1"
  ];
  postInstall = ''
    runtime_id="sha256:$(printf '%s' "$out" | sha256sum | cut -c1-64)"
    runtime_digest=$(printf '%s' "$runtime_id" | sha256sum | cut -c1-64 | sed 's/../0x&, /g')
    cat > "$out/include/gaybar_wamr_build.h" <<EOF
    #ifndef GAYBAR_WAMR_BUILD_H
    #define GAYBAR_WAMR_BUILD_H
    #define GB_WAMR_BUILD_ID "$runtime_id"
    #define GB_WAMR_BUILD_SHA256 { $runtime_digest }
    #endif
    EOF
    mkdir -p "$out/lib/pkgconfig"
    cat > "$out/lib/pkgconfig/gaybar-wamr.pc" <<EOF
    prefix=$out
    libdir=\''${prefix}/lib
    includedir=\''${prefix}/include
    Name: gaybar-wamr
    Description: Pinned WAMR without ambient WASI or libc imports
    Version: 2.4.3
    Libs: -L\''${libdir} -liwasm -lm -ldl -lpthread
    Cflags: -I\''${includedir}${lib.optionalString memory64 " -DGB_WASM_MEMORY64=1"}
    EOF
  '';
  meta = {
    description = "WAMR runtime for isolated Gaybar workers";
    license = [
      lib.licenses.asl20
      lib.licenses.llvm-exception
    ];
    platforms = [
      "x86_64-linux"
      "aarch64-linux"
    ];
  };
}
