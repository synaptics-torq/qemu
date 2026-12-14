#!/usr/bin/env bash
set -euo pipefail

BASEDIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
QEMU_BUILD_DIR="${QEMU_BUILD_DIR:-$BASEDIR/../../build}"
QEMU="$QEMU_BUILD_DIR/qemu-system-aarch64"
QEMU_RAM_SIZE="${QEMU_RAM_SIZE:-2G}"
TORQ_BACKEND="${TORQ_BACKEND:-cmodel}"
TORQ_TIME_SCALE="${TORQ_TIME_SCALE:-1}"
# Host time QEMU waits for each reply of the TORQ server, which includes a
# whole C-model job (QEMU's default is 5 minutes, too short for the largest
# models): a server that doesn't reply in time is restarted, its job is lost.
TORQ_TIMEOUT_MS="${TORQ_TIMEOUT_MS:-600000}"
# Debug: 1 emulates a CPU data cache that keeps what the NPU writes stale
# until the guest invalidates it, to catch missing cache maintenance;
# TORQ_CACHE_TRACE=1 logs the maintenance of each job (README.md, "Cache
# emulation").
TORQ_CACHE_EMULATION="${TORQ_CACHE_EMULATION:-0}"
TORQ_CACHE_TRACE="${TORQ_CACHE_TRACE:-0}"
# Host backend waits do not advance guest time; idle CPUs jump to timers.
# Set empty to disable icount.
QEMU_ICOUNT="${QEMU_ICOUNT-shift=0,sleep=off}"
KERNEL="$BASEDIR/linux"
INITRD="$BASEDIR/initramfs.cpio.gz"
ROOTFS="$BASEDIR/astra_sl_image/eMMCimg/rootfs.subimg"
SSH_PORT="${SSH_PORT:-2222}"
ADB_PORT="${ADB_PORT:-5555}"

for input in "$QEMU" "$KERNEL" "$INITRD" "$ROOTFS"; do
    if [[ ! -s "$input" ]]; then
        echo "Required file is missing or empty: $input" >&2
        exit 1
    fi
done

if [[ ! -x "$QEMU" ]]; then
    echo "QEMU is not executable: $QEMU" >&2
    exit 1
fi

# the machine doesn't simulate the SDHC controller, so use virtio instead
# net.ifnames=0 keeps the NIC as eth0, which the rootfs DHCP config (networkd/NM/ifupdown) expects;
# don't pass ip=, it disables systemd-networkd's 80-wired.network
kernel_cmdline="console=ttyS0,115200 root=/dev/vda rootfstype=ext4 net.ifnames=0 ${1:-}"

# disable unnecessary services and blacklist certain modules that are not emulated
kernel_cmdline="$kernel_cmdline systemd.mask=tee-supplicant.service systemd.mask=brcm_bt_start.service systemd.mask=swupdate.service systemd.mask=systemd-timesyncd.service systemd.mask=ncm-gadget-setup.service systemd.mask=-brcm_bt_start.service module_blacklist=syna_drm,synadhd103,synadhd361,synadhd461,synadhd591,bcmdhd"

# to enable SMMU tracing add this to the QEMU command line
#
# -trace enable=smmuv3_translate_success \
# -trace enable=smmuv3_translate_bypass \
# -trace enable=smmuv3_translate_abort \
# -trace enable=smmu_iotlb_insert \
# -trace enable=smmu_iotlb_lookup_hit \
# -trace enable=smmu_iotlb_lookup_miss \
# -trace enable=smmu_iotlb_inv_all \
# -trace enable=smmu_iotlb_inv_asid_vmid \
# -trace enable=smmu_iotlb_inv_iova \
# -trace enable=smmu_ptw_page_pte \
# -trace enable=smmu_ptw_block_pte \
# -trace enable=smmu_ptw_invalid_pte \
# -trace enable=smmu_get_pte \
# -trace enable=smmuv3_find_ste \
# -trace enable=smmuv3_get_ste \
# -trace enable=smmu_get_cd \
# -trace enable=smmuv3_config_cache_hit \
# -trace enable=smmuv3_config_cache_miss \
# -trace enable=smmu_config_cache_inv \
# -trace enable=smmuv3_range_inval \
# -trace enable=smmuv3_cmdq_opcode \
# -trace enable=smmuv3_cmdq_consume_error \
# -trace enable=smmuv3_cmdq_cfgi_ste \
# -trace enable=smmuv3_cmdq_cfgi_cd \
# -trace enable=smmuv3_cmdq_tlbi_nh_asid \
# -trace enable=smmuv3_cmdq_tlbi_nsnh \
# -trace enable=smmuv3_cmdq_tlbi_nh \
# -trace enable=smmuv3_propagate_event \
# -trace enable=smmuv3_write_gerror \

icount_args=()
if [[ -n "$QEMU_ICOUNT" ]]; then
    icount_args=(-icount "$QEMU_ICOUNT")
fi

# the cache emulation needs single-threaded TCG, which icount already implies
accel=tcg
cache_args=()
if [[ "$TORQ_CACHE_EMULATION" == 1 ]]; then
    cache_args+=(-global torq.cache-emulation=on)
fi
if [[ "$TORQ_CACHE_TRACE" == 1 ]]; then
    cache_args+=(-global torq.cache-trace=on)
fi
if [[ ${#cache_args[@]} -gt 0 && -z "$QEMU_ICOUNT" ]]; then
    accel=tcg,thread=single
fi

console_args=(-nographic)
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

echo "Starting Astra SL with the extracted kernel and initramfs (ssh: localhost:$SSH_PORT, adb: localhost:$ADB_PORT)..."

if [[ "$(uname -s)" == "Linux" ]]; then
    # use memfd on linux to enable easy root-less usage
    RAM_BACKEND=memory-backend-memfd
else
    # other OSes do not have memfd support, so fall back to shared memory
    RAM_BACKEND=memory-backend-shm
fi

exec "$QEMU" \
    -machine astra_sl,memory-backend=ram \
    -m "$QEMU_RAM_SIZE" \
    -object "$RAM_BACKEND,id=ram,size=$QEMU_RAM_SIZE,share=on" \
    -rtc clock=vm \
    -global "torq.backend=$TORQ_BACKEND" \
    -global "torq.time-scale=$TORQ_TIME_SCALE" \
    -global "torq.timeout-ms=$TORQ_TIMEOUT_MS" \
    ${cache_args[@]+"${cache_args[@]}"} \
    -accel "$accel" \
    ${icount_args[@]+"${icount_args[@]}"} \
    -initrd "$INITRD" \
    -kernel "$KERNEL" \
    -drive file="$ROOTFS",if=none,id=rootfs,format=raw,snapshot=on \
    -device virtio-blk-device,drive=rootfs \
    -netdev user,id=net0,hostfwd=tcp:127.0.0.1:"$SSH_PORT"-:22,hostfwd=tcp:127.0.0.1:"$ADB_PORT"-:5555 \
    -device virtio-net-device,netdev=net0 \
    -append "$kernel_cmdline" \
    "${console_args[@]}"
