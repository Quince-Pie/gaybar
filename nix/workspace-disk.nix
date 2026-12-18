{
  runCommand,
  pkgsCross,
  e2fsprogs,
  gnutar,
  python3,
  llvmPackages,
  removeReferencesTo,
  diskMiB ? 64,
}:
let
  busybox = pkgsCross.riscv64.pkgsStatic.busybox;
in
runCommand "gaybar-workspace-disk-rv64"
  {
    nativeBuildInputs = [
      e2fsprogs
      gnutar
      python3
      llvmPackages.llvm
      removeReferencesTo
    ];
    disallowedReferences = [ busybox ];
    preferLocalBuild = true;
  }
  ''
    set -euo pipefail
    export LC_ALL=C TZ=UTC E2FSPROGS_FAKE_TIME=1704067200
    mkdir -p root/{bin,sbin,etc/init.d,root,dev/pts,proc,sys,tmp,workspace,usr/bin,usr/sbin}
    chmod 1777 root/tmp
    install -m755 ${busybox}/bin/busybox root/bin/busybox
    chmod u+w root/bin/busybox
    for ref in $(grep -ao '/nix/store/[0-9a-df-np-sv-z]\{32\}-[A-Za-z0-9._+-]*' root/bin/busybox | sort -u || true); do
      remove-references-to -t "$ref" root/bin/busybox
    done
    chmod 755 root/bin/busybox
    llvm-readelf -h -l root/bin/busybox > busybox.elf
    grep -Eq 'Machine: +RISC-V' busybox.elf
    if grep -q INTERP busybox.elf; then
      echo "The workspace requires a self-contained RV64 userspace" >&2
      exit 1
    fi
    rm busybox.elf
    for dir in bin sbin usr/bin usr/sbin; do
      for link in ${busybox}/"$dir"/*; do
        if [ -L "$link" ] && [ "$(readlink -f "$link")" = "$(readlink -f ${busybox}/bin/busybox)" ]; then
          ln -s /bin/busybox "root/$dir/$(basename "$link")"
        fi
      done
    done
    for name in sh mount umount sync cat ls cp mv rm mkdir printf sed grep sha256sum; do
      ln -sfn /bin/busybox "root/bin/$name"
    done
    for name in init poweroff reboot; do ln -sfn /bin/busybox "root/sbin/$name"; done
    cat > root/etc/inittab <<'EOF'
    ::sysinit:/etc/init.d/rcS
    ttyS0::respawn:-/bin/sh
    ::ctrlaltdel:/sbin/reboot
    ::shutdown:/bin/sync
    ::shutdown:/bin/umount -a -r
    EOF
    cat > root/etc/init.d/rcS <<'EOF'
    #!/bin/sh
    set -eu
    mount -t proc proc /proc
    mount -t sysfs sysfs /sys
    mkdir -p /dev/pts
    mount -t devpts devpts /dev/pts
    mount -t tmpfs -o mode=1777 tmpfs /tmp
    /bin/busybox hostname gaybar-workspace
    if [ -e /sys/firmware/devicetree/base/aliases/serial1 ]; then
      /sbin/workspace-management &
    fi
    EOF
    chmod 755 root/etc/init.d/rcS
    cat > root/sbin/workspace-management <<'EOF'
    #!/bin/sh
    set -eu
    exec 3<>/dev/ttyS1
    /bin/busybox stty raw -echo <&3
    printf 'GAYBAR-READY\n' >&3
    while IFS=' ' read -r command cols rows <&3; do
      case "$command" in
        POWEROFF)
          exec /sbin/poweroff
          ;;
        RESIZE)
          case "$cols:$rows" in
            ""|*:""|*[!0-9:]*) ;;
            *) /bin/busybox stty cols "$cols" rows "$rows" </dev/ttyS0 2>/dev/null || true ;;
          esac
          ;;
      esac
    done
    EOF
    chmod 755 root/sbin/workspace-management
    cat > root/etc/profile <<'EOF'
    export PATH=/bin:/sbin:/usr/bin:/usr/sbin
    export HOME=/root TERM=xterm-256color COLORTERM=truecolor
    cd /workspace
    PS1='workspace # '
    EOF
    printf '%s\n' 'root:x:0:0:root:/root:/bin/sh' > root/etc/passwd
    printf '%s\n' 'root:x:0:' > root/etc/group
    mkdir "$out"
    tar -C root --sort=name --mtime="@$E2FSPROGS_FAKE_TIME" \
      --owner=0 --group=0 --numeric-owner -cf root.tar .
    truncate -s ${toString diskMiB}M "$out/workspace.ext4"
    mke2fs -q -F -t ext4 -b 4096 -m 0 -L gaybar-workspace \
      -U 382b17ad-8599-4490-b519-e0c45cbb79a9 \
      -E root_owner=0:0,lazy_itable_init=0,lazy_journal_init=0,hash_seed=46d798c4-ad63-4d00-a89e-a9c7ddcca1de \
      -d root.tar "$out/workspace.ext4"
    e2fsck -fn "$out/workspace.ext4"
    debugfs -R 'cat /etc/inittab' "$out/workspace.ext4" 2>/dev/null | grep -q ttyS0
    if grep -aoq '/nix/store/[0-9a-df-np-sv-z]\{32\}-' "$out/workspace.ext4"; then
      echo "Unexpected Nix store reference in workspace.ext4" >&2
      exit 1
    fi
    python3 ${./workspace-extents.py} "$out/workspace.ext4" > "$out/extent-map.h"
    (cd "$out" && sha256sum workspace.ext4 > SHA256SUMS)
  ''
