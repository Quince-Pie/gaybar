{
  runCommand,
  callPackage,
  gaybar,
  testSuite,
  bash,
  coreutils,
  diffutils,
  gawk,
  ripgrep,
  e2fsprogs,
}:
let
  popupFonts = callPackage ./workspace-test-fonts.nix { };
  popupExample = ../examples/workspace-popup.kdl;
in
runCommand "gaybar-workspace-provider-boot"
  {
    nativeBuildInputs = [
      bash
      coreutils
      diffutils
      gawk
      ripgrep
      e2fsprogs.bin
    ];
  }
  ''
    set -euo pipefail
    mkdir -p "$out"

    seed_aot_cache() {
      local target="$1"
      mkdir -p -m 700 "$target/gaybar/aot"
      chmod 700 "$target/gaybar" "$target/gaybar/aot"
      if [ -d "${testSuite}/share/gaybar-tests/aot" ]; then
        for gba in "${testSuite}/share/gaybar-tests/aot"/*.gba; do
          [ -f "$gba" ] || continue
          cp --no-preserve=ownership,mode "$gba" "$target/gaybar/aot/$(basename "$gba")"
          chmod 400 "$target/gaybar/aot/$(basename "$gba")"
        done
      fi
    }

    # 1. Verify `gaybar init -t workspace` auto-provisions guest/workspace.ext4
    #    and passes offline `gaybar check` against bundled RV64 assets.
    mkdir -p -m 700 "$TMPDIR/init-cache" "$TMPDIR/init-ws"
    seed_aot_cache "$TMPDIR/init-cache"
    printf '<fontconfig><dir>%s</dir><cachedir prefix="xdg">fontconfig</cachedir></fontconfig>\n' ${popupFonts}/share/fonts > "$TMPDIR/init-fonts.conf"
    export XDG_CACHE_HOME="$TMPDIR/init-cache" FONTCONFIG_FILE="$TMPDIR/init-fonts.conf"
    ${gaybar}/bin/gaybar init -t workspace "$TMPDIR/init-ws/config.kdl" > "$out/init.log" 2>&1
    test -f "$TMPDIR/init-ws/config.kdl"
    test -f "$TMPDIR/init-ws/guest/workspace.ext4"
    test ! -L "$TMPDIR/init-ws/guest/workspace.ext4"
    ${gaybar}/bin/gaybar check --output Virtual-0 "$TMPDIR/init-ws/config.kdl" > "$out/check.log" 2>&1 || {
      cat "$out/check.log" >&2
      exit 1
    }

    # 2. Boot the bundled RV64 Linux kernel inside linux-rv64.wasm,
    #    drive multi-seat terminal popup commands & clean syscon shutdown,
    #    and verify persisted NVMe ext4 contents and clean filesystem state.
    state="$TMPDIR/machine"
    mkdir -p -m 700 "$state/guest"
    seed_aot_cache "$state"
    cp --sparse=always --no-preserve=ownership "${gaybar}/libexec/gaybar/workspace/workspace.ext4" "$state/guest/workspace.ext4"
    chmod 600 "$state/guest/workspace.ext4"
    cp "${popupExample}" "$state/popup.kdl"
    chmod 600 "$state/popup.kdl"

    disk="$state/guest/workspace.ext4"
    bytes="$(stat -c %s "$disk")"
    (( bytes > 0 && bytes % 512 == 0 ))
    sector=$(( bytes / 512 ))
    truncate -s "$(( bytes + 4096 ))" "$disk"

    stage="$TMPDIR/debugfs-stage"
    mkdir -p "$stage"
    debugfs -R 'cat /etc/profile' "$disk" > "$stage/profile"
    debugfs -R 'cat /etc/inittab' "$disk" > "$stage/original"
    cat >> "$stage/profile" <<'PROFILE'
    boot=$(cat /proc/sys/kernel/random/boot_id)
    if [ "$(cat /workspace/popup-boot 2>/dev/null)" != "$boot" ]; then
        count=$(cat /workspace/popup-boots 2>/dev/null || echo 0)
        echo $((count+1)) >/workspace/popup-boots
        echo "$boot" >/workspace/popup-boot
    fi
    uname -rm >/workspace/popup-kernel
    sync
    PROFILE
    printf 'printf "READY %%s\\n" "$boot" | /bin/busybox dd of=/dev/nvme0n1 bs=512 seek=%s conv=sync,notrunc 2>/dev/null\n' "$sector" >> "$stage/profile"
    for word in one two stop; do
      case "$word" in
        one) mark=FIRST; offset=1 ;;
        two) mark=SECOND; offset=2 ;;
        stop) mark=STOP; offset=3 ;;
      esac
      cat > "$stage/$word" <<EOF
    #!/bin/sh
    boot=\$(cat /proc/sys/kernel/random/boot_id)
    printf '%s %s\n' '$mark' "\$boot" >/workspace/popup-$word
    sync
    cat /workspace/popup-$word | /bin/busybox dd of=/dev/nvme0n1 bs=512 seek=$(( sector + offset )) conv=sync,notrunc 2>/dev/null
    echo "Popup $word recorded"
    EOF
    done
    awk '/^::shutdown:\/bin\/sync/ {print "::shutdown:/bin/popup-stop"} {print}' "$stage/original" > "$stage/inittab"
    rg -q '^::shutdown:/bin/popup-stop' "$stage/inittab"
    {
      printf 'rm /etc/profile\nwrite %s/profile /etc/profile\nrm /etc/inittab\nwrite %s/inittab /etc/inittab\n' "$stage" "$stage"
      for word in one two stop; do
        printf 'write %s/%s /bin/popup-%s\nset_inode_field /bin/popup-%s mode 0100755\n' "$stage" "$word" "$word" "$word"
      done
    } > "$stage/commands"
    debugfs -w -f "$stage/commands" "$disk"

    ${testSuite}/libexec/gaybar-tests/wayland_run_suite_test ${gaybar}/bin/gaybar \
      --workspace-popup ${popupFonts}/share/fonts "$state" "$out/terminal.ppm" \
      > "$out/workspace-popup.log" 2>&1 || {
      tail -40 "$out/workspace-popup.log" >&2
      exit 1
    }

    read_guest_file() { debugfs -R "cat /workspace/$1" "$disk" 2>/dev/null; }
    boot="$(read_guest_file popup-boot)"
    [[ $boot =~ ^[0-9a-f-]{36}$ ]]
    [[ $(read_guest_file popup-boots) == 1 ]]
    release="$(cat "${builtins.dirOf gaybar.WORKSPACE_KERNEL}/kernel.release")"
    [[ $(read_guest_file popup-kernel) == "$release riscv64" ]]
    [[ $(read_guest_file popup-one) == "FIRST $boot" ]]
    [[ $(read_guest_file popup-two) == "SECOND $boot" ]]
    [[ $(read_guest_file popup-stop) == "STOP $boot" ]]
    header="$(dumpe2fs -h "$disk" 2>/dev/null)"
    rg -q '^Filesystem state: +clean$' <<<"$header"
    if rg -q '^Filesystem features:.*needs_recovery' <<<"$header"; then
      exit 1
    fi
    printf 'offline popup volume boot=%s boots=1 Linux=%s-riscv64 first=1 second=1 stop=1 filesystem=clean\n' "$boot" "$release" > "$out/inspect.log"
  ''
