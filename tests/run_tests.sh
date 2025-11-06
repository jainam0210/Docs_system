#!/usr/bin/env bash
set -euo pipefail
ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
NM_PORT=${NM_PORT:-5800}
SS_PORT=${SS_PORT:-6800}
NM_DATA="$ROOT_DIR/nm_data_test"
SS_DATA="$ROOT_DIR/ss_data_test"

rm -rf "$NM_DATA" "$SS_DATA"
mkdir -p "$NM_DATA" "$SS_DATA"

# Start NM
"$ROOT_DIR/bin/nm" "$NM_PORT" "$NM_DATA" >"$ROOT_DIR/nm_test.log" 2>&1 &
NM_PID=$!
# Start SS
"$ROOT_DIR/bin/ss" 127.0.0.1 "$NM_PORT" "$SS_PORT" "$SS_DATA" >"$ROOT_DIR/ss_test.log" 2>&1 &
SS_PID=$!

sleep 0.5

# Run tests
"$ROOT_DIR/bin/test_driver" 127.0.0.1 "$NM_PORT"
RC=$?

# Teardown
kill $SS_PID || true
kill $NM_PID || true

exit $RC
