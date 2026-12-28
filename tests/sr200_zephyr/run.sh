#!/usr/bin/env bash
# Boots a Zephyr image (zephyr.bin) on the sr200 machine: the SR200 Cortex-M85 with its Torq NPU
# on the device model server. Its settings are environment variables, as in astra_sl_linux/run.sh.
set -euo pipefail

BASEDIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# QEMU as scripts/build_qemu.sh of torq-compiler installs it, next to the device model server
# (scripts/build_device_model_server.sh); TORQ_DEVICE_MODEL_SERVER names another server
QEMU_BUILD_DIR="${QEMU_BUILD_DIR:-$BASEDIR/../../../qemu-prebuilt/$(uname -m)-$(uname -s)/bin}"
# the 64-bit QEMU, which runs 32-bit Arm machines too, as for the Astra SL board
QEMU="$QEMU_BUILD_DIR/qemu-system-aarch64"
ZEPHYR_BIN="${ZEPHYR_BIN:-${1:-}}"
TORQ_BACKEND="${TORQ_BACKEND:-cmodel}"
# Host time QEMU waits for each reply of the TORQ server, which includes a whole C-model job: a
# server that doesn't reply in time is restarted, its job is lost.
TORQ_TIMEOUT_MS="${TORQ_TIMEOUT_MS:-600000}"
# Host backend waits do not advance guest time, so the firmware's NPU timeouts don't fire during
# long C-model jobs. shift=3: a guest instruction takes 8 ns of guest time, so the firmware's busy
# waits cost 8 times fewer instructions than with shift=0. The SR SDK image waits 0.4 s for the eMMC
# at boot, which QEMU doesn't emulate: it boots in under a second instead of 6 s. sleep=on: an idle
# guest waits in host time, so its timeouts for host input (a data transfer, the console) are host
# time too; with sleep=off, it jumps to its next timer at once. Set empty to disable icount.
QEMU_ICOUNT="${QEMU_ICOUNT-shift=3,sleep=on}"
# A file that backs APSRAM, so that the host reads and writes guest memory: the guest address minus
# 0x70000000 is the file offset. Without it, APSRAM is shared memory, as the RAM of astra_sl.
SR200_APSRAM_FILE="${SR200_APSRAM_FILE:-}"
# A Unix socket (a server) for LP UART1, the data port of an image that enables it: a host program
# sends models and tensors there while the console stays free. Without it, LP UART1 has no host side.
QEMU_DATA_SOCKET="${QEMU_DATA_SOCKET:-}"
APSRAM_SIZE=128M

if [[ -z "$ZEPHYR_BIN" || ! -s "$ZEPHYR_BIN" ]]; then
    echo "Usage: ZEPHYR_BIN=/path/to/zephyr.bin $0 (or pass the path as the first argument)" >&2
    exit 1
fi
if [[ ! -x "$QEMU" ]]; then
    echo "QEMU is not executable: $QEMU (build and install it with scripts/configure_qemu.sh" \
        "and scripts/build_qemu.sh of torq-compiler)" >&2
    exit 1
fi
# absolute paths: the serial socket below changes the directory
absolute() {
    echo "$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
}
ZEPHYR_BIN="$(absolute "$ZEPHYR_BIN")"
if [[ -n "$QEMU_DATA_SOCKET" ]]; then
    QEMU_DATA_SOCKET="$(absolute "$QEMU_DATA_SOCKET")"
fi

if [[ -n "$SR200_APSRAM_FILE" ]]; then
    apsram_file="$(absolute "$SR200_APSRAM_FILE")"
    ram_object="memory-backend-file,id=ram,size=$APSRAM_SIZE,mem-path=${apsram_file//,/,,},share=on"
elif [[ "$(uname -s)" == "Linux" ]]; then
    ram_object="memory-backend-memfd,id=ram,size=$APSRAM_SIZE,share=on"
else
    ram_object="memory-backend-shm,id=ram,size=$APSRAM_SIZE,share=on"
fi

server_args=()
if [[ -n "${TORQ_DEVICE_MODEL_SERVER:-}" ]]; then
    server_args=(-global "torq.server=$TORQ_DEVICE_MODEL_SERVER")
fi

icount_args=()
if [[ -n "$QEMU_ICOUNT" ]]; then
    icount_args=(-icount "$QEMU_ICOUNT")
fi

console_args=(-nographic -serial mon:stdio)
if [[ -n "${QEMU_SERIAL_SOCKET:-}" ]]; then
    : "${QEMU_SERIAL_LOG:?QEMU_SERIAL_LOG must be set with QEMU_SERIAL_SOCKET}"
    # Bind by basename so deep log directories work within the Unix socket path limit.
    cd -- "${QEMU_SERIAL_SOCKET%/*}"
    serial_socket="${QEMU_SERIAL_SOCKET##*/}"
    console_args=(
        -display none -monitor none
        -chardev "socket,id=guestserial,path=${serial_socket//,/,,},server=on,wait=off,logfile=${QEMU_SERIAL_LOG//,/,,},logappend=on"
        -serial chardev:guestserial
    )
fi
if [[ -n "$QEMU_DATA_SOCKET" ]]; then
    # by basename when it is in the directory of the console socket, for the path limit
    data_socket="$QEMU_DATA_SOCKET"
    if [[ "${QEMU_DATA_SOCKET%/*}" == "$PWD" ]]; then
        data_socket="${QEMU_DATA_SOCKET##*/}"
    fi
    console_args+=(
        -chardev "socket,id=data,path=${data_socket//,/,,},server=on,wait=off"
        -serial chardev:data
    )
fi

exec "$QEMU" \
    -machine sr200,memory-backend=ram \
    -cpu cortex-m85 \
    -m "$APSRAM_SIZE" \
    -object "$ram_object" \
    -global "torq.backend=$TORQ_BACKEND" \
    -global "torq.timeout-ms=$TORQ_TIMEOUT_MS" \
    ${server_args[@]+"${server_args[@]}"} \
    ${icount_args[@]+"${icount_args[@]}"} \
    -kernel "$ZEPHYR_BIN" \
    "${console_args[@]}"
