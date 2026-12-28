#!/usr/bin/env bash
# Starts a media driver, runs the benchmark against it, stops the driver.
#   AERON_BIN=/path/to/aeronmd BENCH=./build/bench_aeron scripts/run_bench.sh --mode=cost --watched=20
# TERM_LEN is the IPC term buffer size per channel. Each channel costs about 3x this in memory,
# so many channels need a small one (minimum 65536). THREADING=DEDICATED gives the driver 3 threads.
set -e
AERON_BIN=${AERON_BIN:-aeronmd}
BENCH=${BENCH:-./build/bench_aeron}
DIR=${AERON_DIR:-/tmp/aeron-bench}
TERM_LEN=${TERM_LEN:-262144}
rm -rf "$DIR"
AERON_DIR="$DIR" AERON_DIR_DELETE_ON_START=true AERON_THREADING_MODE=${THREADING:-SHARED} \
  AERON_IPC_TERM_BUFFER_LENGTH=$TERM_LEN "$AERON_BIN" >/tmp/aeronmd.log 2>&1 &
MD=$!
trap 'kill $MD 2>/dev/null || true; rm -rf "$DIR"' EXIT
sleep 1.5
"$BENCH" --dir="$DIR" "$@"
