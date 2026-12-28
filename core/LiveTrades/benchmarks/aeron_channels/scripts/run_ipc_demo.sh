#!/usr/bin/env bash
# Start an Aeron Media Driver, run the real LiveTrades engine/SBE IPC demo, then clean up.
# Usage from the project root:
#   AERON_BIN="$HOME/src/aeron/cppbuild/Release/binaries/aeronmd" \\
#     bash benchmarks/aeron_channels/scripts/run_ipc_demo.sh --role=broker --user-code=42 --messages=100
set -euo pipefail
AERON_BIN=${AERON_BIN:-aeronmd}
APP=${APP:-./build-aeron-wsl/benchmarks/aeron_channels/live_trades_aeron_ipc}
DIR=${AERON_DIR:-/tmp/live-trades-aeron-ipc}
TERM_LEN=${TERM_LEN:-262144}

if [[ ! -x "$AERON_BIN" ]]; then
  echo "Aeron Media Driver executable not found or not executable: $AERON_BIN" >&2
  exit 2
fi
if [[ ! -x "$APP" ]]; then
  echo "LiveTrades IPC executable not found: $APP" >&2
  echo "Build with -DLT_BUILD_AERON_BENCHMARK=ON and -DAERON_LINK_SHARED=ON first." >&2
  exit 2
fi

rm -rf "$DIR"
mkdir -p "$(dirname "$DIR")"
AERON_DIR="$DIR" AERON_DIR_DELETE_ON_START=true AERON_THREADING_MODE=${THREADING:-SHARED} \
  AERON_IPC_TERM_BUFFER_LENGTH="$TERM_LEN" "$AERON_BIN" >/tmp/live-trades-aeronmd.log 2>&1 &
MD_PID=$!
cleanup() {
  kill "$MD_PID" 2>/dev/null || true
  wait "$MD_PID" 2>/dev/null || true
  rm -rf "$DIR"
}
trap cleanup EXIT
sleep 1
"$APP" --dir="$DIR" "$@"
