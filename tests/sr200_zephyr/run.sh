#!/usr/bin/env bash
# Boots a prebuilt SR257 RevC Zephyr image (zephyr.bin) on the sr200 machine
# and checks that the console produces Zephyr log output without a CPU lockup.
set -euo pipefail

BASEDIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
QEMU_BUILD_DIR="${QEMU_BUILD_DIR:-$BASEDIR/../../../../qemu-build-arm}"
QEMU="$QEMU_BUILD_DIR/qemu-system-arm"
ZEPHYR_BIN="${ZEPHYR_BIN:-${1:-}}"
RUN_SECONDS="${SR200_RUN_SECONDS:-20}"
LOG="${SR200_LOG:-$(mktemp)}"

if [[ -z "$ZEPHYR_BIN" || ! -s "$ZEPHYR_BIN" ]]; then
    echo "Usage: ZEPHYR_BIN=/path/to/zephyr.bin $0 (or pass the path as the first argument)" >&2
    exit 1
fi
if [[ ! -x "$QEMU" ]]; then
    echo "QEMU is not executable: $QEMU (build it with ninja qemu-system-arm)" >&2
    exit 1
fi

# The Torq device model needs guest APSRAM shared with the host. A file-backed region lets the
# host also write model and input buffers directly at APSRAM address - 0x70000000.
APSRAM_FILE="${SR200_APSRAM_FILE:-$(mktemp)}"
set +e
timeout "$RUN_SECONDS" "$QEMU" \
    -M sr200,memory-backend=ram \
    -cpu cortex-m85 \
    -m 128M \
    -object memory-backend-file,id=ram,size=128M,mem-path="$APSRAM_FILE",share=on \
    -nographic \
    -kernel "$ZEPHYR_BIN" > "$LOG" 2>&1
status=$?
set -e

# timeout exits with 124 when the guest is still running, which is the expected result.
if [[ $status -ne 0 && $status -ne 124 ]]; then
    echo "QEMU exited with status $status; log: $LOG" >&2
    exit 1
fi
if grep -q "Lockup\|fatal" "$LOG"; then
    echo "Guest locked up; log: $LOG" >&2
    exit 1
fi
if ! grep -q "TORQ ADD Sample completed" "$LOG"; then
    echo "Torq ADD sample did not complete; log: $LOG" >&2
    exit 1
fi

echo "SR200 Torq ADD sample OK (log: $LOG, APSRAM: $APSRAM_FILE)"
