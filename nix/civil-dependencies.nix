{
  lib,
  callPackage,
  runCommand,
}:
let
  backend = callPackage ./icu-civil.nix { };
in
runCommand "gaybar-civil-dependencies-${backend.version}" { } ''
  mkdir -p "$out/lib/pkgconfig"
  cat > "$out/lib/pkgconfig/gaybar-icu-civil.pc" <<EOF
  Name: gaybar-icu-civil
  Description: Pinned ICU calendar and locale backend
  Version: ${backend.version}
  Cflags: -I${lib.getDev backend}/include
  Libs: -L${lib.getLib backend}/lib -licui18n -licuuc -licudata
  EOF
''
