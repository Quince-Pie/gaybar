#!/usr/bin/env bash
set -euo pipefail

if (( $# != 4 )); then
    echo "usage: run.sh BENCHMARK_DIRECTORY CPU ROTATION RESULTS_DIRECTORY" >&2
    exit 2
fi
bench=$(realpath "$1")
cpu=$2
rotation=$3
mkdir -p "$4"
output=$(realpath "$4")
run=(taskset -c "$cpu")
"$bench/layout-quota"
for count in 17 257 4096; do "$bench/layout-lifecycle" "$count"; done
for family in paint-index active-pool active-pool-integrate; do
    "${run[@]}" "$bench/$family" "$rotation" > "$output/$family-$rotation.csv"
done

presenters=(production binary linear direct cached-rank cached-binary cached-direct
            rank-head12 rank-head16 rank-tail16)
public="$output/presenter-$rotation.csv"
printf '%s\n' 'variant,followers,views,operation,retained_program_bytes,p50_ns,p99_ns,checksum' > "$public"
cases=('0 0' '1 0' '8 0' '17 0' '257 0' '1024 0' '4096 0' '1 4096' '64 4096')
for index in "${!cases[@]}"; do
    read -r followers padding <<< "${cases[index]}"
    for ((n = 0; n < "${#presenters[@]}"; ++n)); do
        family=${presenters[(n+index+rotation)%${#presenters[@]}]}
        "${run[@]}" "$bench/present-$family" "$family" "$followers" "$padding" >> "$public"
    done
done
