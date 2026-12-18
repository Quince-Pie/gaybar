{
  lib,
  llvmPackages,
  callPackage,
  pkg-config,
  fontconfig,
  gaybar-render ? callPackage ./render-service.nix { },
  gaybar-skia ? callPackage ./skia.nix { },
}:
llvmPackages.libcxxStdenv.mkDerivation {
  pname = "gaybar-text-bench";
  version = "1";
  src = lib.fileset.toSource {
    root = ../.;
    fileset = lib.fileset.unions [
      (lib.fileset.fileFilter (f: f.hasExt "h") ../src)
      ../tests/helpers/text_bench.c
    ];
  };
  nativeBuildInputs = [ pkg-config ];
  buildInputs = [
    gaybar-render.dev
    gaybar-skia
    fontconfig
  ];
  dontConfigure = true;
  buildPhase = ''
    $CC -D_GNU_SOURCE -std=c23 -Isrc -O2 -c tests/helpers/text_bench.c -o bench.o
    $CXX -O2 -o gaybar-text-bench bench.o $(pkg-config --libs gaybar-scene gaybar-skia fontconfig)
  '';
  installPhase = ''install -Dm755 gaybar-text-bench "$out/bin/gaybar-text-bench"'';
}
