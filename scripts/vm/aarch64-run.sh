#!/usr/bin/env bash
# Hermetic AArch64 Linux 6.18.60 qualification harness under QEMU 11.1.2.
# Writes all logs and SHA-256 evidence to /tmp/gaybar-aarch64-<label>.
set -euo pipefail
cd "$(dirname "$0")/../.."

label=${1:-aarch64-qualification}
[[ $label =~ ^[a-zA-Z0-9_-]+$ ]] || { echo "Invalid result label: $label" >&2; exit 2; }
out_dir=${GAYBAR_VM_OUT_DIR:-/tmp/gaybar-aarch64-$label}
mkdir -p "$out_dir"
mkdir -p -m 700 "$out_dir/aot-seed"

tools_env=$(nix build --no-link --print-out-paths --impure --file scripts/vm/aarch64-package.nix tools)
# shellcheck disable=SC1090
source "$tools_env"

work=$(mktemp -d /tmp/gaybar-aarch64-vm.XXXXXX)
trap 'rm -rf "$work"' EXIT
root="$work/root"
mkdir -p "$root"/{bin,dev,etc,proc,sys,tmp,nix/store,repo}
printf '127.0.0.1 localhost\n::1 localhost\n' > "$root/etc/hosts"
printf 'test:x:1000:1000:Qualification user:/tmp:/bin/sh\n' > "$root/etc/passwd"
printf 'test:x:1000:\n' > "$root/etc/group"
printf '0123456789abcdef0123456789abcdef\n' > "$root/etc/machine-id"
cp "$AARCH64_BUSYBOX/bin/busybox" "$root/bin/busybox"
mkdir -p "$root/aot-seed"
ln -s busybox "$root/bin/sh"
ln -s "$AARCH64_BASH" "$root/bin/bash"

{
  cat <<'GUEST_HEAD'
#!/bin/sh
export PATH=/bin
/bin/busybox mount -t proc proc /proc
/bin/busybox mount -t sysfs sysfs /sys
/bin/busybox mount -t devtmpfs devtmpfs /dev
/bin/busybox mount -t tmpfs -o mode=1777 tmpfs /tmp
fail() { echo GAYBAR_AARCH64_LINUX618_FAILED; /bin/busybox poweroff -f; exit 1; }
/bin/busybox ifconfig lo 127.0.0.1 up || fail
/bin/busybox mount -t 9p -o trans=virtio,version=9p2000.L,ro,cache=loose,msize=1048576 store /nix/store || fail
/bin/busybox mount -t 9p -o trans=virtio,version=9p2000.L,ro repo /repo || fail
/bin/busybox mount -t 9p -o trans=virtio,version=9p2000.L,msize=1048576 seed /aot-seed || fail
/bin/busybox chmod 0711 /aot-seed || fail
/bin/busybox mkdir -p -m 700 /aot-seed/user || fail
/bin/busybox chown 1000:1000 /aot-seed/user || fail
cd /repo || fail
echo GAYBAR_AARCH64_LINUX618_BEGIN
/bin/busybox uname -a
[ "$(/bin/busybox uname -m)" = "aarch64" ] || fail
case "$(/bin/busybox uname -r)" in 6.18.*) ;; *) fail ;; esac
GUEST_HEAD
  cat <<EOF
run_user() { $AARCH64_SETPRIV --reuid=1000 --regid=1000 --clear-groups --no-new-privs "\$@"; }
export GB_TEST_FONT_DIR=$TEST_FONT_DIR
export GB_TEST_BUILD_DIR=$AARCH64_TESTS
export GB_TEST_MPD=$AARCH64_MPD
export GB_TEST_DBUS=$AARCH64_DBUS
bar=$AARCH64_GAYBAR
EOF
  cat <<'GUEST_BODY'
run_user /bin/busybox id || fail
run_user "$bar/bin/gaybar" --version || fail

run_user /bin/busybox mkdir -p -m 700 /tmp/aot-cache /tmp/fcache /tmp/xdg-runtime || fail
printf '<fontconfig><dir>%s</dir><cachedir>/tmp/fcache</cachedir></fontconfig>\n' "$GB_TEST_FONT_DIR" > /tmp/fonts.conf
/bin/busybox chmod 644 /tmp/fonts.conf
export XDG_CACHE_HOME=/tmp/aot-cache
export XDG_RUNTIME_DIR=/tmp/xdg-runtime
export FONTCONFIG_FILE=/tmp/fonts.conf

# Warmup and per-example compilation use the same MTTCG load budget.
export GB_TEST_AOT_TIMEOUT=600s
run_user /bin/sh /repo/scripts/vm/prewarm.sh "$GB_TEST_BUILD_DIR" /aot-seed/user || fail

echo "=== Stage 1: AArch64 Consolidated Domain Test Suites ==="
for t in "$GB_TEST_BUILD_DIR"/tests/*_test; do
  [ -x "$t" ] || continue
  name=$(/bin/busybox basename "$t")
  echo "RUN $name"
  run_user /bin/busybox timeout 240 "$t" || fail
done

echo "=== Stage 2: Configuration Provenance & AArch64 LLVM AOT Preflight ==="
for ex in examples/gaybar.kdl examples/software.kdl examples/graphite.kdl examples/mpd.kdl examples/datetime.kdl examples/tray.kdl examples/workspace.kdl examples/workspace-popup.kdl; do
  echo "CHECK $ex"
  run_user /bin/busybox timeout 660 "$bar/bin/gaybar" check "$ex" --output DP-1 --winners --timeout="$GB_TEST_AOT_TIMEOUT" >/dev/null || fail
done

echo GAYBAR_AARCH64_LINUX618_PASSED
/bin/busybox poweroff -f
GUEST_BODY
} > "$root/init"
chmod +x "$root/init"
(cd "$root" && find . -print0 | "$CPIO_BIN" --null -o --format=newc) > "$work/initrd.cpio" 2> "$out_dir/initrd.txt"

"$LLVM_READELF" -h "$AARCH64_GAYBAR/libexec/gaybar/gaybar" \
  "$AARCH64_GAYBAR/libexec/gaybar/gaybar-worker" \
  "$AARCH64_GAYBAR/libexec/gaybar/gaybar-compiler" \
  "$AARCH64_GAYBAR/libexec/gaybar/libgaybar-codegen.so" \
  "$AARCH64_GAYBAR/libexec/gaybar/gaybar-render" > "$out_dir/gaybar-elf.txt"
install -m644 "$AARCH64_KERNEL/kernel-elf.txt" "$out_dir/kernel-elf.txt"

qemu_cmd=(
  "$QEMU_AARCH64"
  -machine virt,gic-version=max,msi=auto
  -accel tcg,thread=multi,tb-size=512
  -cpu max,pauth-impdef=on
  -smp 8
  -m 2048M
  -no-user-config -nodefaults -display none -monitor none -no-reboot -nic none
  -chardev stdio,id=con0,mux=off,signal=off -serial chardev:con0
  -object rng-random,id=rng0,filename=/dev/urandom -device virtio-rng-pci,rng=rng0
  -kernel "$AARCH64_KERNEL/Image" -initrd "$work/initrd.cpio"
  -append "console=ttyAMA0 panic=1 quiet"
  -fsdev local,id=store,path=/nix/store,security_model=none,readonly=on
  -device virtio-9p-pci,fsdev=store,mount_tag=store
  -fsdev "local,id=repo,path=$PWD,security_model=none,readonly=on"
  -device virtio-9p-pci,fsdev=repo,mount_tag=repo
  -fsdev "local,id=seed,path=$out_dir/aot-seed,security_model=mapped-xattr"
  -device virtio-9p-pci,fsdev=seed,mount_tag=seed
)

timeout 1500s "${qemu_cmd[@]}" < /dev/null > "$out_dir/console.log" 2>&1
tr -d '\r' < "$out_dir/console.log" | grep -qx 'GAYBAR_AARCH64_LINUX618_PASSED'
if tr -d '\r' < "$out_dir/console.log" | grep -qx 'GAYBAR_AARCH64_LINUX618_FAILED'; then
  exit 1
fi
echo "AArch64 Linux 6.18.60 qualification passed -> $out_dir"
