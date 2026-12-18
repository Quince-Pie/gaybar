{
  lib,
  icu,
  fetchurl,
}:
icu.overrideAttrs (old: {
  pname = "gaybar-icu-civil";
  version = "79.1";
  src = fetchurl {
    url = "https://github.com/unicode-org/icu/releases/download/release-79.1/icu4c-79.1-sources.tgz";
    hash = "sha256-Bvpj7LUhBI+AgvEq2Yj2tnjZDL2IqvziTLyUkCsZHZk=";
  };
  patches = (old.patches or [ ]) ++ [ ./icu-civil-cleanup.patch ];
  postInstall = lib.replaceStrings [ "/icu/${old.version}/" ] [ "/icu/79.1/" ] old.postInstall;
})
