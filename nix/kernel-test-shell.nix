{ pkgs, package }:
pkgs.mkShell {
  inputsFrom = [ package ];
  inherit (package.env) WORKSPACE_FIRMWARE WORKSPACE_KERNEL WORKSPACE_DISK;
  packages = with pkgs; [
    qemu
    kmod
    cpio
    xz
    util-linux
    coreutils
    systemd # Independent D-Bus peer for tray qualification only.
  ];
  hardeningDisable = [ "all" ];
  GAYBAR_TEST_KERNEL = "${pkgs.linuxPackages_6_18.kernel}";
  GAYBAR_TEST_MODULES = "${pkgs.linuxPackages_6_18.kernel.modules}";
  GAYBAR_TEST_BUSYBOX = "${pkgs.pkgsStatic.busybox}";
  GB_TEST_FONT_DIR = "${pkgs.noto-fonts}/share/fonts";
  GAYBAR_TEST_IME_FONTS = "${pkgs.callPackage ./workspace-test-fonts.nix { }}/share/fonts";
  GB_TEST_MPD = pkgs.lib.getExe pkgs.mpd;
  GB_TEST_DBUS = "${pkgs.lib.getBin pkgs.dbus}/bin/dbus-daemon";
  TOOLCHAIN = "gcc";
}
