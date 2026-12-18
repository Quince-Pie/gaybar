#!/usr/bin/env bash
# Exercise the production adapter identity rule in independent source and output trees.
set -euo pipefail
repo=$(cd "$(dirname "$0")/.." && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

for tree in first second; do
    mkdir "$work/$tree"
    cp -R --no-preserve=mode --reflink=auto "$repo/Makefile" "$repo/src" "$repo/vendor" "$work/$tree/"
done
printf '\n.PHONY: qualify-fixture\nqualify-fixture:\n> @true\n' >> "$work/second/Makefile"

identity() {
    local tree=$1
    make -s -j4 -C "$work/$tree" PROFILE=release builddir=objects objects/compiler_identity.c
}

identity first
object="$work/first/objects/compiler/cpu.o"
stamp=$(stat -c '%y' "$object")
identity first
test "$stamp" = "$(stat -c '%y' "$object")"
rm "$work/first/objects/compiler/cpu.d"
identity first
test -s "$work/first/objects/compiler/cpu.d"
test "$stamp" != "$(stat -c '%y' "$object")"
identity second
first="$work/first/objects/compiler_identity.c"
second="$work/second/objects/compiler_identity.c"
cmp "$first" "$second"

# A different compiled input must rekey even if the linker could discard this symbol.
printf '\nconst unsigned char gb_identity_probe[] = "changed adapter input";\n' >> "$work/second/src/compiler/codegen.c"
identity second
if cmp -s "$first" "$second"; then
    echo "Changed compiler object retained its adapter identity" >&2
    exit 1
fi
cp "$repo/src/compiler/codegen.c" "$work/second/src/compiler/codegen.c"
identity second
cmp "$first" "$second"
echo "Adapter identity survived relocation and a fixture edit, changed with its object, and returned on reversal."
