#!/usr/bin/env bash
set -euo pipefail

if (( $# != 2 )); then
    echo "usage: build.sh FRESH_GAYBAR_BUILD_DIRECTORY BENCHMARK_OUTPUT_DIRECTORY" >&2
    exit 2
fi
source_dir=$(cd "$(dirname "$0")" && pwd)
repo=$(git rev-parse --show-toplevel)
archive=$(realpath "$1/libgaybar.a")
mkdir -p "$2"
out=$(realpath "$2")
cd "$repo"
compiler=${CC:-cc}
python=${PYTHON:-python3}
read -r -a flags <<< "${CFLAGS:--O3 -march=native}"
common=(-std=c23 -ffunction-sections -fdata-sections -Isrc -Isrc/scene -Ivendor -Itests)
read -r -a libs <<< "$(pkg-config --libs gaybar-simdutf libcrypto)"
"$compiler" -std=c23 "${flags[@]}" "$source_dir/paint-index.c" -o "$out/paint-index"
"$compiler" -std=c23 "${flags[@]}" "$source_dir/active-pool.c" -o "$out/active-pool"
"$compiler" -std=c23 "${flags[@]}" -DINTEGRATE_ONLY "$source_dir/active-pool.c" -o "$out/active-pool-integrate"
"$compiler" "${common[@]}" "${flags[@]}" -D_GNU_SOURCE -c src/scene/layout.c -o "$out/layout.o"
for check in layout-lifecycle layout-quota; do
    "$compiler" "${common[@]}" "${flags[@]}" "$source_dir/$check.c" "$out/layout.o" \
        -Wl,--gc-sections -lm -o "$out/$check"
done
"$python" "$source_dir/contenders.py" src/scene/presentation.c "$out"
# Scope each contender to one object. All remaining production and benchmark
# code, flags, inputs and system libraries are identical between executables.
"$compiler" "${common[@]}" "${flags[@]}" -c "$source_dir/presenter.c" -o "$out/presenter.o"
for source in "$out"/present-*.c; do
    stem=${source%.c}
    "$compiler" "${common[@]}" "${flags[@]}" -D_GNU_SOURCE -c "$source" -o "$stem.o"
    "$compiler" -Wl,--gc-sections "$out/presenter.o" "$stem.o" "$archive" \
        "${libs[@]}" -lm -o "$stem"
done
