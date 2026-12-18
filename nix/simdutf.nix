{
  lib,
  stdenv,
  fetchFromGitHub,
  cmake,
  ninja,
}:
let
  tests = [
    "null_safety_tests"
    "select_implementation"
    "validate_utf8_basic_tests"
    "validate_utf8_brute_force_tests"
    "validate_utf8_puzzler_tests"
    "validate_utf8_with_errors_tests"
    "simdutf_c_tests"
  ];
in
stdenv.mkDerivation {
  pname = "gaybar-simdutf";
  version = "9.3.3-4ab2be54";
  src = fetchFromGitHub {
    owner = "simdutf";
    repo = "simdutf";
    rev = "4ab2be54f0b41536d5258675ffad7ba5d10fe384";
    hash = "sha256-GGXAV3C185Ol7J+NHtktBBlawvdoxDyxPK4SMiY6Gzc=";
  };
  nativeBuildInputs = [
    cmake
    ninja
  ];
  strictDeps = true;
  # Test the exact primary library that is installed, including the C bridge.
  # Upstream supports a C-only runtime boundary without linking a C++ runtime.
  postPatch = ''
    cat >> src/CMakeLists.txt <<'EOF'
    target_compile_definitions(simdutf PRIVATE SIMDUTF_NO_LIBCXX=1)
    target_compile_options(simdutf PRIVATE -fno-exceptions -fno-rtti)
    EOF
  '';
  cmakeFlags = [
    "-GNinja"
    "-DBUILD_SHARED_LIBS=OFF"
    "-DSIMDUTF_TESTS=ON"
    "-DSIMDUTF_TOOLS=OFF"
    "-DSIMDUTF_BENCHMARKS=OFF"
    "-DSIMDUTF_USE_STATIC_INITIALIZATION=ON"
  ];
  buildPhase = ''
    runHook preBuild
    cmake --build . --parallel "$NIX_BUILD_CORES" --target simdutf ${lib.concatStringsSep " " tests}
    runHook postBuild
  '';
  doCheck = true;
  checkPhase = ''
    runHook preCheck
    ctest --output-on-failure --parallel "$NIX_BUILD_CORES" -R '^(${lib.concatStringsSep "|" tests})$'
    "$CC" -std=c23 -I../include ../tests/nostdlibcxx_c_api_test.c src/libsimdutf.a -o pure-c-api
    ./pure-c-api
    runHook postCheck
  '';
  installPhase = ''
    runHook preInstall
    cmake --install .
    runHook postInstall
  '';
  postInstall = ''
    mv "$out/lib/pkgconfig/simdutf.pc" "$out/lib/pkgconfig/gaybar-simdutf.pc"
  '';
  meta = {
    description = "Pinned simdutf C validation API without a C++ runtime dependency";
    license = [
      lib.licenses.mit
      lib.licenses.asl20
    ];
    platforms = [
      "x86_64-linux"
      "aarch64-linux"
    ];
  };
}
