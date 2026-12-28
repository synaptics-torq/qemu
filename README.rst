Torq QEMU Emulation
===================

.. warning::

    This fork of QEMU is specifically tailored for the Torq hardware and is intended for
    Torq compiler/runtime testing purposes only. **The emulation does not replicate the actual
    behavior of the full Astra SoC nor the coral and machina boards.** The emulation of the Torq hardware is 
    also limited to features used by the compiler and doesn't fully reflect the actual Torq 
    hardware behavior.


This repository contains a fork of QEMU that can be used to emulate the Torq hardware found
in Synaptics Astra SL 2610.

The qemu device model for TORQ calls an external device model server. This device model server
can either use a host implementation or a FPGA backed implementation. The server is built apart
from QEMU, in the `torq-compiler` repository (`hardware/device_model_server`).


Build
-----

Prerequisites
~~~~~~~~~~~~~

The easiest way to build this tree is to check it out as part of the `torq-compiler` repository.

1. Ensure you have both `git` and `git-lfs` pre-installed on your machine:

   ```{code} shell
   $ git lfs --version
   ```

2. Clone the root repository:

   ```{code} shell
   $ git clone https://github.com/synaptics-torq/torq-compiler.git
   ```

3. Go to the directory that was cloned:

   ```{code} shell
   $ cd torq-compiler
   ```

4. Set the `TORQ_ROOT` environment variable to the root of the repository:

   ```{code} shell
   export TORQ_ROOT="$PWD"
   ```

5. Initialize the `qemu` submodule:

   ```{code} shell
   git submodule update --init third_party/qemu
   ```

Build Dependencies
~~~~~~~~~~~~~~~~~~

Use a native Linux or macOS build environment with the standard QEMU build prerequisites.

On Ubuntu 24.04, you can install the dependencies with the following command:

```{code} shell
${TORQ_ROOT}/scripts/install_dependencies.sh
```

On macOS, install the Xcode command-line tools and Homebrew dependencies:

```{code} shell
${TORQ_ROOT}/scripts/install_dependencies_qemu_macos.sh
```

Configure and build QEMU
~~~~~~~~~~~~~~~~~~~~~~~~

After completing the steps above, configure from the parent checkout:

    ${TORQ_ROOT}/scripts/configure_qemu.sh

Then build and install the QEMU system emulator in `third_party/qemu-prebuilt/<platform>`:

    ${TORQ_ROOT}/scripts/build_qemu.sh

Build the device model server
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

The server needs the MPACT library: download a pre-built one or build it as described
in the `Torq compiler getting started guide <https://synaptics-torq.github.io/torq-compiler/v/latest/dev-manual/getting_started.html#download-pre-built-or-build-mpact-library>`_.
Then build the server, run its tests and install it next to QEMU:

    ${TORQ_ROOT}/scripts/build_device_model_server.sh

On Linux, the server also has the AWS FPGA backend: its build downloads and builds the AWS FPGA
SDK, without installing it or accessing FPGA hardware.

SR200 (Cortex-M85) Zephyr machine
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

The ``sr200`` machine models the Synaptics SR200 (SR257 RDK) Cortex-M85 with
a Torq NPU that accesses guest memory directly (no SMMU). Like ``astra_sl``, it is a machine
of the ``qemu-system-aarch64`` that the steps above build and install, which runs 32-bit Arm
machines too, and its NPU runs on the device model server installed next to it.

Boot a Zephyr image built for the SR257 RDK Cortex-M85 (``zephyr.bin`` is loaded as a raw
binary at ``0x12001000``):

    ZEPHYR_BIN=/path/to/zephyr.bin ${TORQ_ROOT}/third_party/qemu/tests/sr200_zephyr/run.sh

The console is on the terminal (``Ctrl-A X`` quits). Like ``tests/astra_sl_linux/run.sh``, the
script takes its settings from environment variables:

- ``QEMU_BUILD_DIR``: the directory of ``qemu-system-aarch64`` (default: the one that
  ``scripts/build_qemu.sh`` of torq-compiler installs), and ``TORQ_DEVICE_MODEL_SERVER``
  another device model server than the one installed next to it.
- ``QEMU_SERIAL_SOCKET`` and ``QEMU_SERIAL_LOG``: the console on a Unix socket, logged to a
  file, as for ``astra_sl``.
- ``SR200_APSRAM_FILE``: a file that backs APSRAM, so that the host reads and writes guest
  memory, for example to load a model and its inputs without USB or JTAG: the guest address
  minus ``0x70000000`` is the file offset. Without it, APSRAM is shared memory.
- ``QEMU_DATA_SOCKET``: a Unix socket for LP UART1, the data port of an image that enables
  it (for example the SR SDK ``torq-run-module`` sample), so that a host program sends models
  and tensors there while the console stays free. Its receive FIFO is 4 KB deep, so a bulk
  transfer takes one interrupt per 4 KB.
- ``TORQ_BACKEND``, ``TORQ_TIMEOUT_MS`` and ``QEMU_ICOUNT``: as for ``astra_sl``. The default
  ``QEMU_ICOUNT`` has ``sleep=on``: an idle guest waits in host time, so its timeouts for host
  input are host time too. Its ``shift=3`` (8 ns of guest time per instruction) makes the busy
  waits of the firmware short: the SR SDK image waits 0.4 s for the eMMC at boot, which takes
  6 s of host time with ``shift=0`` and under a second with ``shift=3``.

Peripherals the firmware polls are modelled as stubs. Most read as zero. The PLL, AON and
ULP status registers read as ready, the eMMC controller has no card (so the SD card and littlefs
mounts log errors), the APSRAM controller passes its PHY scan, and the DW SPI controller answers
PMIC frames so the regulators come up. The APSRAM controller reads 0 where it reports the density
of its memory, so the driver logs ``Configured APSRAM density: 256 MB``: a density in megabits
(32 MB). The machine still has 128 MB of APSRAM (1024 Mb, as the RevC board). MSPI and DMIC
still log errors at boot. The emulated Torq NPU reports 0 cycles, so the cycle counts differ from
hardware.

Usage
-----

Check the README in ``tests/astra_sl_baremetal`` and ``tests/astra_sl_linux`` for 
usage instructions.
    
