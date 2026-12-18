{
  libxkbcommon,
  libx11,
  xkeyboard_config,
  runCommand,
  stdenv,
  meson,
  ninja,
  pkg-config,
  bison,
}:
let
  compose = runCommand "gaybar-compose-data" { disallowedReferences = [ libx11.out ]; } ''
    mkdir -p "$out/share/locale" "$out/share/licenses"
    cd ${libx11.out}/share/X11/locale
    cp -L locale.alias compose.dir "$out/share/locale/"
    for table in */Compose; do
      mkdir -p "$out/share/locale/''${table%/*}"
      sed "s|${libx11.out}/share/X11/locale/|$out/share/locale/|g" "$table" > "$out/share/locale/$table"
    done
    tar -xOf ${libx11.src} --wildcards '*/COPYING' > "$out/share/licenses/compose"
  '';
in
stdenv.mkDerivation {
  pname = "gaybar-xkbcommon";
  inherit (libxkbcommon) src version;
  nativeBuildInputs = [
    meson
    ninja
    pkg-config
    bison
  ];
  mesonFlags = [
    "-Denable-x11=false"
    "-Denable-wayland=false"
    "-Denable-tools=false"
    "-Denable-docs=false"
    "-Denable-xkbregistry=false"
    "-Denable-bash-completion=false"
    "-Dxkb-config-root=${xkeyboard_config}/share/xkeyboard-config-2"
    "-Dx-locale-root=${compose}/share/locale"
    "-Dxkb-config-extra-path=/etc/xkb"
  ];
}
