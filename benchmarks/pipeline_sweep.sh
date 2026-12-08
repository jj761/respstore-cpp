#!/usr/bin/env bash
# Throughput of SET and GET as the pipeline depth grows, for one or more
# respstore binaries (for example a build before and after a change).
# appendfsync is off so the numbers reflect CPU work, not the disk.
#
# Runs are interleaved across the binaries (A B A B ...) so that machine
# drift (turbo, thermal throttling, background load) affects every binary
# equally. Prints the median of RUNS runs per cell.
#
# usage: benchmarks/pipeline_sweep.sh BINARY [BINARY...]
#   env: RUNS (default 5), REQUESTS (default 400000), DEPTHS (default "1 16 128 512 2048")
set -euo pipefail

RUNS=${RUNS:-5}
REQUESTS=${REQUESTS:-400000}
DEPTHS=${DEPTHS:-"1 16 128 512 2048"}
PORT=${PORT:-6599}
BINS=("$@")

median() { sort -n | awk '{a[NR]=$1} END {print (NR % 2) ? a[(NR+1)/2] : (a[NR/2] + a[NR/2+1]) / 2}'; }

one_run() { # binary depth -> "set get"
    local dir pid out
    dir=$(mktemp -d)
    "$1" --port "$PORT" --dir "$dir" --appendfsync no >/dev/null 2>&1 &
    pid=$!
    for _ in $(seq 50); do redis-cli -p "$PORT" ping >/dev/null 2>&1 && break; sleep 0.1; done
    out=$(redis-benchmark -p "$PORT" -c 50 -n "$REQUESTS" -d 64 -P "$2" -t set,get --csv 2>/dev/null)
    kill "$pid"; wait "$pid" 2>/dev/null || true
    rm -rf "$dir"
    echo "$(echo "$out" | awk -F'"' '$2=="SET"{print $4}') $(echo "$out" | awk -F'"' '$2=="GET"{print $4}')"
}

printf "%-6s" depth
for b in "${BINS[@]}"; do printf " | %-28s" "$(basename "$b") SET/s GET/s"; done
echo
for depth in $DEPTHS; do
    declare -A sets=() gets=()
    for _ in $(seq "$RUNS"); do
        for i in "${!BINS[@]}"; do
            read -r s g < <(one_run "${BINS[$i]}" "$depth")
            sets[$i]+="$s "
            gets[$i]+="$g "
        done
    done
    printf "%-6s" "$depth"
    for i in "${!BINS[@]}"; do
        printf " | %12.0f %12.0f   " "$(tr ' ' '\n' <<<"${sets[$i]}" | grep . | median)" \
            "$(tr ' ' '\n' <<<"${gets[$i]}" | grep . | median)"
    done
    echo
    unset sets gets
done
