{
  symlinkJoin,
  noto-fonts,
  noto-fonts-cjk-sans,
  noto-fonts-color-emoji,
}:
symlinkJoin {
  name = "gaybar-workspace-test-fonts";
  paths = [
    noto-fonts
    noto-fonts-cjk-sans
    noto-fonts-color-emoji
  ];
}
