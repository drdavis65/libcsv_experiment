#!/usr/bin/env bash
# Sweep BUF_SIZE across powers of two and report wall-clock time for each
# variant on a cold page cache, pinned to a single CPU core.
#
# Usage: ./sweep_bufsize.sh <csvfile> [core]
# Defaults: core 6
# Requires: sudo (for drop_caches), gcc, libaio-dev, liburing-dev, util-linux (taskset)

set -euo pipefail

FILE=${1:?Usage: $0 <csvfile> [core]}
CORE=${2:-6}
ROOT="$(cd "$(dirname "$0")" && pwd)"
TMPDIR_BIN=$(mktemp -d)
trap 'rm -rf "$TMPDIR_BIN"' EXIT

# Buffer sizes to test (bytes).
# aio/uring require multiples of 4096 (O_DIRECT); fread has no such constraint
# but we use the same set for a fair comparison.
SIZES=(4096 8192 16384 32768 65536 131072 262144 524288 1048576 2097152)

label() {
    local b=$1
    if   (( b >= 1048576 )); then printf "%dM" $(( b / 1048576 ))
    elif (( b >=    1024 )); then printf "%dK" $(( b /    1024 ))
    else                          printf "%dB" "$b"
    fi
}

drop_cache() {
    sudo sh -c 'echo 3 > /proc/sys/vm/drop_caches'
}

# Drop cache, then run binary pinned to $CORE; return elapsed seconds only.
time_run() {
    local bin=$1 file=$2
    drop_cache
    /usr/bin/time -f "%e" taskset -c "$CORE" "$bin" "$file" 2>&1 >/dev/null
}

printf "%-8s  %10s  %8s  %8s\n" "BUF_SIZE" "fread (s)" "aio (s)" "uring (s)"
printf "%-8s  %10s  %8s  %8s\n" "--------" "---------" "-------" "---------"

for SIZE in "${SIZES[@]}"; do
    LBL=$(label "$SIZE")
    FREAD="$TMPDIR_BIN/csvvalid_${SIZE}"
    AIO="$TMPDIR_BIN/csvvalid_aio_${SIZE}"
    URING="$TMPDIR_BIN/csvvalid_uring_${SIZE}"

    gcc -O2 -I"$ROOT" -DBUF_SIZE="$SIZE" \
        -o "$FREAD" "$ROOT/examples/csvvalid.c"       "$ROOT/libcsv.c"         2>/dev/null
    gcc -O2 -I"$ROOT" -DBUF_SIZE="$SIZE" \
        -o "$AIO"   "$ROOT/examples/csvvalid_aio.c"   "$ROOT/libcsv.c" -laio   2>/dev/null
    gcc -O2 -I"$ROOT" -DBUF_SIZE="$SIZE" \
        -o "$URING" "$ROOT/examples/csvvalid_uring.c" "$ROOT/libcsv.c" -luring 2>/dev/null

    FREAD_T=$(time_run "$FREAD" "$FILE")
    AIO_T=$(time_run   "$AIO"   "$FILE")
    URING_T=$(time_run "$URING" "$FILE")

    printf "%-8s  %10s  %8s  %8s\n" "$LBL" "$FREAD_T" "$AIO_T" "$URING_T"
done
