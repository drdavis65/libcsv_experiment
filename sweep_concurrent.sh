#!/usr/bin/env bash
# Sweep file count and compare:
#   sequential : csvvalid_uring run once per file in series
#   aio_conc   : csvvalid_concurrent_aio run once with all N files
#   uring_conc : csvvalid_concurrent     run once with all N files
#
# Each measurement drops the page cache and pins to a single CPU core.
#
# Usage: ./sweep_concurrent.sh <csvdir> [core]
#   csvdir : directory of CSV files produced by gen_csv.py
#   core   : CPU core to pin to (default: 6)

set -euo pipefail

CSVDIR=${1:?Usage: $0 <csvdir> [core]}
CORE=${2:-6}
ROOT="$(cd "$(dirname "$0")" && pwd)"
BS=$((512 * 1024))

drop_cache() { sudo sh -c 'echo 3 > /proc/sys/vm/drop_caches'; }

echo "Building binaries at BUF_SIZE=$((BS/1024))K..."
gcc -O2 -I"$ROOT" -DBUF_SIZE="$BS" \
    -o "$ROOT/csvvalid_uring" \
    "$ROOT/examples/csvvalid_uring.c" "$ROOT/libcsv.c" -luring

gcc -O2 -I"$ROOT" -DBUF_SIZE="$BS" \
    -o "$ROOT/csvvalid_concurrent" \
    "$ROOT/examples/csvvalid_concurrent.c" "$ROOT/libcsv.c" -luring

gcc -O2 -I"$ROOT" -DBUF_SIZE="$BS" \
    -o "$ROOT/csvvalid_concurrent_aio" \
    "$ROOT/examples/csvvalid_concurrent_aio.c" "$ROOT/libcsv.c" -laio

gcc -O2 -I"$ROOT" -DBUF_SIZE="$BS" \
    -o "$ROOT/csvvalid_threaded" \
    "$ROOT/examples/csvvalid_threaded.c" "$ROOT/libcsv.c" -luring -lpthread

URING="$ROOT/csvvalid_uring"
CONC_URING="$ROOT/csvvalid_concurrent"
CONC_AIO="$ROOT/csvvalid_concurrent_aio"
THREADED="$ROOT/csvvalid_threaded"

mapfile -t ALL_FILES < <(ls "$CSVDIR"/*.csv | sort)
MAX=${#ALL_FILES[@]}

if (( MAX < 1 )); then
    echo "No .csv files found in $CSVDIR" >&2
    exit 1
fi

echo "Found $MAX files. Sweeping 1..$MAX..."
echo

printf "%-8s  %13s  %13s  %13s  %13s  %10s  %10s  %10s\n" \
    "N_FILES" "sequential(s)" "aio_conc(s)" "uring_conc(s)" "threaded(s)" "aio_spdup" "uring_spdup" "thrd_spdup"
printf "%-8s  %13s  %13s  %13s  %13s  %10s  %10s  %10s\n" \
    "-------" "-------------" "-----------" "-------------" "-----------" "---------" "-----------" "----------"

time_ms() {
    local start end
    start=$(date +%s%3N)
    "$@" >/dev/null
    end=$(date +%s%3N)
    echo $(( end - start ))
}

for (( N=1; N<=MAX; N++ )); do
    FILES=("${ALL_FILES[@]:0:$N}")

    # Sequential: run uring once per file, accumulate real elapsed
    drop_cache
    SEQ_START=$(date +%s%3N)
    for f in "${FILES[@]}"; do
        "$URING" "$f" >/dev/null
    done
    SEQ_MS=$(( $(date +%s%3N) - SEQ_START ))

    # Concurrent AIO
    drop_cache
    AIO_MS=$(time_ms "$CONC_AIO" "${FILES[@]}")

    # Concurrent io_uring
    drop_cache
    URING_MS=$(time_ms "$CONC_URING" "${FILES[@]}")

    # Threaded (io_uring I/O + per-file worker threads)
    drop_cache
    THR_MS=$(time_ms "$THREADED" "${FILES[@]}")

    SEQ_S=$(awk "BEGIN{printf \"%.2f\", $SEQ_MS/1000}")
    AIO_S=$(awk "BEGIN{printf \"%.2f\", $AIO_MS/1000}")
    URI_S=$(awk "BEGIN{printf \"%.2f\", $URING_MS/1000}")
    THR_S=$(awk "BEGIN{printf \"%.2f\", $THR_MS/1000}")
    AIO_SP=$(awk "BEGIN{printf \"%.2fx\", $SEQ_MS/$AIO_MS}")
    URI_SP=$(awk "BEGIN{printf \"%.2fx\", $SEQ_MS/$URING_MS}")
    THR_SP=$(awk "BEGIN{printf \"%.2fx\", $SEQ_MS/$THR_MS}")

    printf "%-8d  %13s  %13s  %13s  %13s  %10s  %10s  %10s\n" \
        "$N" "${SEQ_S}s" "${AIO_S}s" "${URI_S}s" "${THR_S}s" "$AIO_SP" "$URI_SP" "$THR_SP"
done
