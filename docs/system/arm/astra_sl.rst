Synaptics Astra SL (``astra_sl``)
================================

The TORQ device runs its backend in a separate ``torq-device-model-server``
process. QEMU retains the guest register aperture, SMMUv3 translation,
and interrupt line. The server owns the C model, optional MPACT CSS
simulator, or optional AWS FPGA backend.

Build and launch
----------------

QEMU builds as usual: it needs no TORQ library. The server is built apart,
in torq-compiler (``hardware/device_model_server``, built and installed
next to QEMU by its ``scripts/build_device_model_server.sh``). Both sides
use the protocol of ``include/hw/misc/torq-protocol.h``, of which
torq-compiler keeps a copy that must stay the same, and check its version
when the server starts. The server inherits the ``TORQ_MPACT_VERBOSE`` and
``TORQ_MPACT_TRACE_FILE`` environment settings.

Guest RAM must have a shared file backing. For example, append the normal
kernel, disk, and console arguments to::

  BUILD/qemu-system-aarch64 \
    -machine astra_sl,memory-backend=ram -m 2G \
    -object memory-backend-shm,id=ram,size=2G,share=on

``memory-backend-shm`` works on Linux and macOS. On Linux it lives in
``/dev/shm``, which must hold the RAM of every guest: Docker limits it to
64 MB unless the container runs with ``--shm-size``.

QEMU finds the server beside its executable (in its ``bindir`` once
installed). Override its executable with::

  -global torq.server=/absolute/path/to/torq-device-model-server

The default backend is ``cmodel``. ``-global torq.timeout-ms=300000``
(the default) sets both how long QEMU waits for each server reply and the
host-clock job watchdog. The server runs a C-model job before it replies
to the access that starts it, so this also limits the host time of one
C-model job: raise it for large models (``tests/astra_sl_linux/run.sh``
uses 10 minutes). An invalid access or unsupported active-job
invalidation stops the VM with ``io-error``; it does not fabricate
successful completion.

If the server process crashes (exits or closes its connection), or
doesn't reply within ``timeout-ms`` (QEMU then kills it), QEMU respawns
it, re-registers guest RAM, and lets the simulation continue.
Any in-flight job and all device register state are lost: the IRQ line
is lowered, the failed MMIO read returns all-ones, and the failed write
is dropped, so the guest driver must recover through its own timeout and
reset. If the respawn fails, the VM stops with ``io-error``. Disable
restarting with ``-global torq.restart=off``: the VM then stops with
``io-error`` instead.
QEMU terminates and reaps its child on shutdown.

Execution and synchronization
-----------------------------

Ordinary MMIO accesses are forwarded in order. A 64-bit access becomes
two ordered 32-bit accesses. A byte or halfword write to the LRAM becomes
a read and a write of the word that contains it; the registers only take
whole words. Device-local LRAM and TCM use the same register aperture and
are not guest-RAM mappings.

Before NSS START, CDMA ENABLECMD, or CSS CPU release, QEMU snapshots the
stream's translations and the server copies mapped guest bytes to local
XRAM at the original IOVAs. FPGA launch writes are issued only after
upload completes. An execution-triggering status read also prepares
memory if no valid snapshot exists. Polling an existing job does not
re-upload inputs over its results.

For the C model, NSS STATUS and CDMA channel/NSEC status reads can execute
work. The server also samples the model IRQ independently after writes,
once memory is prepared; this sampling can run NSS, CSS CPU, and CDMA.
Consequently, a guest waiting for an IRQ need not poll STATUS to make
progress. The model's external-memory callbacks validate the staged
IOVA ranges and permissions and record exact written byte spans.

Before sending an IRQ event or returning an execution-triggering read,
the C-model server writes changed spans back into shared guest RAM.
QEMU marks writable mapped ranges dirty before raising the interrupt.
IRQ events carry levels, including deassertion after acknowledgement.

Snapshots are taken in QEMU using non-faulting stage-1 page-table walks;
scanning unmapped holes does not enqueue SMMU faults. SMMUv3 UNMAP
notifications invalidate staged translations. This is snapshot-at-job
enumeration, not MAP-notifier support: changes to guest page tables alone
do not produce MAP notifications.

AWS FPGA backend
----------------

The server has this backend when it is built on Linux with the AWS FPGA
SDK, the default there. Select it using::

  -global torq.backend=aws-fpga

The adapter follows ``TorqAwsFpga``: slot 0, application PF, BAR0 for
device registers/local memories, and BAR4 DDR-C at ``0x800000000``.
XRAM uses the existing 16-byte transfer units and fourfold BAR address
spacing. A host advisory lock prevents cooperating server processes
from sharing slot 0; other FPGA applications must not use that slot.

Completion and IRQ sources are polled every millisecond. Native AWS
interrupt/event delivery is not implemented. Before completion is
exposed, all device-writable mapped ranges are downloaded to guest RAM.
The guest must therefore grant the device exclusive access to these
buffers for the entire job. Reset currently performs idle register
reinitialization only; it is not a board-level reset or an active-job
abort. Quiesce or reload the FPGA externally after an interrupted job.

CPU cache emulation
-------------------

QEMU doesn't model the CPU caches. ``-global torq.cache-emulation=on``
emulates the worst case for what the NPU writes: every line it writes stays
in the CPU's data cache with its old content, so the guest reads the old data
until it invalidates the line with ``DC IVAC`` or ``DC CIVAC``. Jobs still
read the new data. A line the guest writes after the NPU wrote it is dirty:
``DC CVAC`` or ``DC CIVAC`` writes it back over the NPU's data. Pages that
the guest maps non-cacheable (Device or Normal Inner Non-cacheable) never go
stale. ``-global torq.cache-trace=on`` prints, at each job, the cache
maintenance seen on the job's mapped pages since the previous job.

Both options need TCG without multi-threading (``-icount`` or
``-accel tcg,thread=single``): the ``DC`` instructions only reach QEMU under
TCG. Lines the guest writes without cleaning them before a job are not
emulated: the job still reads them.

Current limits
--------------

* Linux, same-host native ABI, and a 64-bit server process. Protocol v1
  uses fixed-size native-endian structures; both peers must use the same
  endianness and version. The socket is an inherited private Unix
  socketpair; it is not a network or untrusted-server interface.
* One fixed, shared board RAM region and the board's TORQ stream ID.
  RAM hotplug, memory topology changes, ROM/MMIO DMA, stage-2/nested
  translations, and device-state migration are unsupported.
* AArch64 stage-1 translations within the backend's 32-bit IOVA window.
  SMMU bypass/disabled mode stages RAM intersections of the identity map;
  use a translated, bounded job mapping set for normal FPGA operation.
* One job at a time. Mappings, page tables, and job buffers must remain
  stable until completion. Each IOVA range has its own copy in XRAM. With
  the C model, the server copies each write of a job to the aliases of its
  range. The FPGA backend does not: a job must not read RAM there after it
  writes it through another alias, and QEMU warns about IOVAs that alias
  one RAM page.
* Unmapped or prohibited C-model accesses fail the server/VM rather than
  reproducing guest-visible SMMU fault-queue transactions. The FPGA
  bitstream must keep accesses within the published mappings; software
  snapshots alone cannot enforce hardware DMA permissions or holes.
* All mapped input memory is uploaded for each job. Dirty-range transfer
  optimization for the FPGA and incremental mapping updates are deferred.

Tests
-----

Run the focused checks from the build directory::

  TORQ_DEVICE_MODEL_SERVER=/absolute/path/to/torq-device-model-server \
    ./pyvenv/bin/meson test --print-errorlogs '*torq*'

They cover framing/FD passing, CPU cache emulation and, with a server,
full-machine MMIO, asynchronous CDMA completion, non-faulting snapshots,
IOVA aliases and server restarts. Without ``TORQ_DEVICE_MODEL_SERVER``,
``torq-test`` skips. The server's own tests (staged memory and exact
writeback, register/reset RPC, the FPGA backend on a fake FPGA) are in
torq-compiler. None of them replace guest workload tests or AWS hardware
validation.
