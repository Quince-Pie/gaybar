{ pkgs }:
(pkgs.mkShell.override { stdenv = pkgs.llvmPackages.libcxxStdenv; }) {
  packages = with pkgs; [
    cargo
    rustc
    gn
    ninja
    pkg-config
    python3
    curl
    jq
    expat
    fontconfig
    freetype
    harfbuzz
    icu
    libpng
    libjpeg
    libwebp
    zlib
    vulkan-headers
    vulkan-loader
    vulkan-memory-allocator
    (callPackage ./wayland.nix { })
    wayland-protocols
  ];
  GAYBAR_FONT_DIRS = "${pkgs.noto-fonts}/share/fonts:${pkgs.noto-fonts-cjk-sans}/share/fonts:${pkgs.noto-fonts-color-emoji}/share/fonts";
}
