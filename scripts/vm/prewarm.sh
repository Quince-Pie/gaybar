#!/bin/sh
# The artifact key includes the guest CPU feature intersection. Publication
# needs O_TMPFILE, which is available on guest tmpfs. The optional 9p seed
# transports completed files using ordinary reads and atomic renames.
set -eu
umask 077
build=$1
seed=${2-}
compiler="$build/libexec/gaybar-compiler"
cache="$XDG_CACHE_HOME/gaybar/aot"
if [ -n "$seed" ]; then
    /bin/busybox mkdir -p "$cache"
    for artifact in "$seed"/*.gba; do
        [ -f "$artifact" ] || continue
        /bin/busybox cp "$artifact" "$cache/"
    done
fi
checkpoint() {
    [ -n "$seed" ] || return 0
    for artifact in "$cache"/*.gba; do
        [ -f "$artifact" ] || continue
        destination="$seed/${artifact##*/}"
        if [ -f "$destination" ] && /bin/busybox cmp -s "$artifact" "$destination"; then
            continue
        fi
        pending=$(/bin/busybox mktemp "$seed/.publish.XXXXXXXX")
        if /bin/busybox cp "$artifact" "$pending" && /bin/busybox chmod 0400 "$pending" &&
            /bin/busybox mv -f "$pending" "$destination"; then
            continue
        fi
        /bin/busybox rm -f "$pending"
        return 1
    done
}
for module in "$build"/libexec/modules/*.wasm; do
    printf 'AOT %s\n' "${module##*/}"
    "$build/aot-warm" "$compiler" "$module"
    checkpoint
done
printf 'AOT test fixtures\n'
for source in /repo/tests/wasm/*.c /repo/tests/wasm/*.wat; do
    name=${source##*/}
    module="$build/tests/wasm/${name%.*}.wasm"
    case $source in
        *.c) "$build/aot-warm" "$compiler" "$module" ;;
        *.wat) "$build/aot-warm" "$compiler" "$module" --optional ;;
    esac
done
checkpoint
