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

Boot a prebuilt Zephyr image (``zephyr.bin`` is loaded as a raw binary at ``0x12001000``):

    ZEPHYR_BIN=/path/to/zephyr.bin ${TORQ_ROOT}/third_party/qemu/tests/sr200_zephyr/run.sh

The script runs the installed ``qemu-system-aarch64``: ``QEMU_BUILD_DIR`` names another
directory that holds one, and ``TORQ_DEVICE_MODEL_SERVER`` another server.

The script boots the image for ``SR200_RUN_SECONDS`` (default 20) and passes only when the
console prints ``TORQ ADD Sample completed``. The expected output also includes
``Output[0]: data=0x7007ae80 len=75264``. The emulated Torq NPU reports 0 cycles, so the
cycle counts differ from hardware.

Peripherals the firmware polls are modelled as stubs. Most read as zero. The PLL, AON and
ULP status registers read as ready, and the DW SPI controller answers PMIC frames so the
regulators come up. APSRAM still reports 256 MB instead of 1024 MB, and SDHC, MSPI and DMIC
still log errors. None of these stop the smoke test.

APSRAM is backed by a file so the host can write model and input buffers directly. The
guest address minus ``0x70000000`` is the file offset. ``run.sh`` uses ``SR200_APSRAM_FILE``
(default: a temporary file).

To run it interactively, use the same ``qemu-system-aarch64``
command with ``-nographic`` and omit ``timeout``:

    ${TORQ_ROOT}/third_party/qemu-prebuilt/<platform>/bin/qemu-system-aarch64 \
        -M sr200,memory-backend=ram -cpu cortex-m85 -m 128M \
        -object memory-backend-file,id=ram,size=128M,mem-path=/tmp/sr200-apsram.bin,share=on \
        -nographic -kernel /path/to/zephyr.bin

Usage
-----

Check the README in ``tests/astra_sl_baremetal`` and ``tests/astra_sl_linux`` for 
usage instructions.
    
