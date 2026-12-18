#!/usr/bin/env bash
# Hermetic x86_64/native Linux 6.18.60 host-ABI VM qualification harness.
# Runs the consolidated release test suite and example preflights inside a
# QEMU Linux 6.18.60 guest as unprivileged UID 1000, writing logs to /tmp.
set -euo pipefail
cd "$(dirname "$0")/../.."

: "${GAYBAR_TEST_KERNEL:?Use nix develop .#kernel-test}"
: "${GAYBAR_TEST_BUSYBOX:?Use nix develop .#kernel-test}"
: "${GB_TEST_FONT_DIR:?Use nix develop .#kernel-test}"
: "${GB_TEST_MPD:?Use nix develop .#kernel-test}"
: "${GB_TEST_DBUS:?Use nix develop .#kernel-test}"

label=${1:-linux618}
[[ $label =~ ^[a-zA-Z0-9_-]+$ ]] || { echo "Invalid label: $label" >&2; exit 2; }
out_dir=${GAYBAR_VM_OUT_DIR:-/tmp/gaybar-linux618-$label}
mkdir -p "$out_dir"

guest_arch=${GAYBAR_TEST_ARCH:-$(uname -m)}
case $guest_arch in
  x86_64|aarch64) ;;
  *) echo "Unsupported qualification architecture: $guest_arch" >&2; exit 2 ;;
esac

work=$(mktemp -d /tmp/gaybar-k618-work.XXXXXX)
trap 'chmod -R u+w "$work" 2>/dev/null || true; rm -rf "$work"' EXIT

bdir="$work/build"
make -j"$(nproc)" builddir="$bdir" PROFILE=release all check-build > "$out_dir/build.log" 2>&1

root="$work/root"
mkdir -p "$root"/{bin,dev,etc,proc,sys,nix/store,work,repo,modules,tmp}
printf '127.0.0.1 localhost\n::1 localhost\n' > "$root/etc/hosts"
printf 'test:x:1000:1000:Qualification user:/tmp:/bin/sh\n' > "$root/etc/passwd"
printf 'test:x:1000:\n' > "$root/etc/group"
printf '0123456789abcdef0123456789abcdef\n' > "$root/etc/machine-id"
cp "$GAYBAR_TEST_BUSYBOX/bin/busybox" "$root/bin/busybox"
ln -s busybox "$root/bin/sh"
ln -s "$(realpath "$(command -v bash)")" "$root/bin/bash"

touch "$work/load-modules.sh"
if [[ -n ${GAYBAR_TEST_MODULES:-} && -d ${GAYBAR_TEST_MODULES:-}/lib/modules ]]; then
  version=$(basename "$GAYBAR_TEST_MODULES"/lib/modules/*)
  case $version in 6.18.*) ;; *) echo "Wrong qualification kernel: $version" >&2; exit 2 ;; esac
  for module in virtio_pci virtio_rng 9pnet_virtio 9p ipv6; do
    modprobe --show-depends -d "$GAYBAR_TEST_MODULES" -S "$version" "$module" 2>/dev/null || true
  done | awk '$1 == "insmod" && !seen[$2]++ {print $2}' > "$work/modules.txt"
  while IFS= read -r module; do
    name=$(basename "$module" .xz)
    xz -dc "$module" > "$root/modules/$name"
    printf '/bin/busybox insmod /modules/%s || fail\n' "$name" >> "$work/load-modules.sh"
  done < "$work/modules.txt"
fi

setpriv=${GAYBAR_TEST_SETPRIV:-$(realpath "$(command -v setpriv)")}
{
  cat <<'GUEST_HEAD'
#!/bin/sh
export PATH=/bin
/bin/busybox mount -t proc proc /proc
/bin/busybox mount -t sysfs sysfs /sys
/bin/busybox mount -t devtmpfs devtmpfs /dev
/bin/busybox mount -t tmpfs -o mode=1777 tmpfs /tmp
fail() { echo GAYBAR_KERNEL_TEST_FAILED; /bin/busybox poweroff -f; exit 1; }
/bin/busybox ifconfig lo up || fail
GUEST_HEAD
  cat "$work/load-modules.sh"
  cat <<EOF
/bin/busybox mount -t 9p -o trans=virtio,version=9p2000.L,ro,cache=loose,msize=1048576 store /nix/store || fail
/bin/busybox mount -t 9p -o trans=virtio,version=9p2000.L,ro,cache=loose,msize=1048576 build /work || fail
/bin/busybox mount -t 9p -o trans=virtio,version=9p2000.L,ro repo /repo || fail
cd /repo || fail
echo GAYBAR_KERNEL_TEST_BEGIN
/bin/busybox uname -a
case "\$(/bin/busybox uname -r)" in 6.18.*) ;; *) fail ;; esac
run_user() { $setpriv --reuid=1000 --regid=1000 --clear-groups --no-new-privs "\$@"; }
export GB_TEST_BUILD_DIR=/work
export GB_TEST_FONT_DIR=$GB_TEST_FONT_DIR
export GB_TEST_MPD=$GB_TEST_MPD
export GB_TEST_DBUS=$GB_TEST_DBUS
EOF
  cat <<'GUEST_BODY'
run_user /bin/busybox id || fail
run_user /bin/busybox mkdir -p -m 700 /tmp/aot-cache /tmp/fcache /tmp/xdg-runtime || fail
if [ -d /work/test-cache ]; then
  run_user /bin/busybox cp -R /work/test-cache/. /tmp/aot-cache/ || fail
fi
printf '<fontconfig><dir>%s</dir><cachedir>/tmp/fcache</cachedir></fontconfig>\n' "$GB_TEST_FONT_DIR" > /tmp/fonts.conf
/bin/busybox chmod 644 /tmp/fonts.conf
export XDG_CACHE_HOME=/tmp/aot-cache
export XDG_RUNTIME_DIR=/tmp/xdg-runtime
export FONTCONFIG_FILE=/tmp/fonts.conf

run_user /bin/sh /repo/scripts/vm/prewarm.sh /work || fail
for t in /work/tests/*_test; do
  [ -x "$t" ] || continue
  echo "RUN $(/bin/busybox basename "$t")"
  run_user /bin/busybox timeout 120 "$t" || fail
done

for ex in examples/gaybar.kdl examples/software.kdl examples/graphite.kdl examples/mpd.kdl examples/datetime.kdl examples/tray.kdl; do
  echo "CHECK $ex"
  run_user /bin/busybox timeout 90 /work/gaybar check "$ex" --output DP-1 --winners --allow-missing-files >/dev/null || fail
done

echo GAYBAR_KERNEL_TEST_PASSED
/bin/busybox poweroff -f
GUEST_BODY
} > "$root/init"
chmod +x "$root/init"
(cd "$root" && find . -print0 | cpio --null -o --format=newc) > "$work/initrd.cpio" 2> "$out_dir/initrd.txt"

if [[ $guest_arch == aarch64 ]]; then
  qemu_bin=qemu-system-aarch64
  kernel_image="$GAYBAR_TEST_KERNEL/Image"
  console_dev=ttyAMA0
  qemu_machine=(-machine virt,gic-version=max,msi=auto -accel tcg,thread=multi,tb-size=512 -cpu max,pauth-impdef=on)
  qemu_extra=()
else
  qemu_bin=qemu-system-x86_64
  kernel_image="$GAYBAR_TEST_KERNEL/bzImage"
  console_dev=ttyS0
  if [[ $(uname -m) == x86_64 && -r /dev/kvm && -w /dev/kvm ]]; then
    qemu_machine=(-machine q35,graphics=off,i8042=off,hpet=off,sata=off,smbus=off -accel kvm -accel tcg,thread=multi -cpu host)
  else
    qemu_machine=(-machine q35,graphics=off,i8042=off,hpet=off,sata=off,smbus=off -accel tcg,thread=multi,tb-size=512 -cpu max)
  fi
  qemu_extra=(-smbios type=1,serial=gaybar-kernel-qualification)
fi

timeout 420s "$qemu_bin" \
  "${qemu_machine[@]}" \
  -smp 4 -m 2048M \
  "${qemu_extra[@]}" \
  -no-user-config -nodefaults -display none -monitor none -no-reboot -nic none \
  -chardev stdio,id=con0,mux=off,signal=off -serial chardev:con0 \
  -object rng-random,id=rng0,filename=/dev/urandom -device virtio-rng-pci,rng=rng0 \
  -kernel "$kernel_image" -initrd "$work/initrd.cpio" \
  -append "console=$console_dev panic=1 quiet" \
  -fsdev local,id=store,path=/nix/store,security_model=none,readonly=on \
  -device virtio-9p-pci,fsdev=store,mount_tag=store \
  -fsdev "local,id=build,path=$bdir,security_model=none,readonly=on" \
  -device virtio-9p-pci,fsdev=build,mount_tag=build \
  -fsdev "local,id=repo,path=$PWD,security_model=none,readonly=on" \
  -device virtio-9p-pci,fsdev=repo,mount_tag=repo < /dev/null > "$out_dir/console.log" 2>&1

grep -q '^GAYBAR_KERNEL_TEST_PASSED' "$out_dir/console.log"
if grep -q '^GAYBAR_KERNEL_TEST_FAILED' "$out_dir/console.log"; then exit 1; fi
echo "Linux 6.18.60 qualification passed -> $out_dir/console.log"
