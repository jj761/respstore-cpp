#!/usr/bin/env bash
# User-space instructions per request, measured with callgrind, for one or
# more respstore binaries (for example a build before and after a change).
# Instruction counts do not depend on CPU frequency or on other load on the
# machine, so this works where requests per second are too noisy to compare.
#
# Each binary runs under valgrind --tool=callgrind with appendfsync no while
# redis-benchmark sends REQUESTS requests of one command. A second run with
# no requests measures startup and shutdown, which is subtracted. Prints the
# instructions per request and keeps the profiles for callgrind_annotate.
#
# usage: benchmarks/callgrind_per_request.sh BINARY [BINARY...]
#   env: TEST (default set), REQUESTS (default 200000), PIPELINE (default 16),
#        OUT (default: a new temporary directory)
set -euo pipefail

TEST=${TEST:-set}
REQUESTS=${REQUESTS:-200000}
PIPELINE=${PIPELINE:-16}
OUT=${OUT:-$(mktemp -d)}
PORT=${PORT:-6598}
mkdir -p "$OUT"

total_ir() { # profile -> total instructions
    awk '/^(summary|totals):/ {print $2; exit}' "$1"
}

profile() { # binary requests file
    local dir pid
    dir=$(mktemp -d)
    valgrind --tool=callgrind --callgrind-out-file="$3" "$1" --port "$PORT" --dir "$dir" \
        --appendfsync no >/dev/null 2>&1 &
    pid=$!
    for _ in $(seq 200); do redis-cli -p "$PORT" ping >/dev/null 2>&1 && break; sleep 0.1; done
    if [ "$2" -gt 0 ]; then
        redis-benchmark -p "$PORT" -c 50 -n "$2" -d 64 -r 100000 -P "$PIPELINE" -t "$TEST" --csv \
            >/dev/null 2>&1
    fi
    kill -TERM "$pid"; wait "$pid" 2>/dev/null || true
    rm -rf "$dir"
}

echo "command=$TEST requests=$REQUESTS pipeline=$PIPELINE clients=50"
for b in "$@"; do
    name=$(basename "$(dirname "$(readlink -f "$b")")")-$(basename "$b")
    profile "$b" 0 "$OUT/$name.idle.cg"
    profile "$b" "$REQUESTS" "$OUT/$name.$TEST.cg"
    idle=$(total_ir "$OUT/$name.idle.cg")
    busy=$(total_ir "$OUT/$name.$TEST.cg")
    echo "$b: $(( (busy - idle) / REQUESTS )) instructions per request (profile: $OUT/$name.$TEST.cg)"
done
