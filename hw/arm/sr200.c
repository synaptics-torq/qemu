/*
 * Synaptics SR200 (SR257 RDK) board emulation
 *
 * Cortex-M85 core with a Torq NPU. The NPU uses direct bus DMA, so the
 * board has no SMMU. Boots a Zephyr ELF or raw binary image.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "hw/arm/armv7m.h"
#include "hw/arm/boot.h"
#include "hw/arm/machines-qom.h"
#include "hw/char/serial-mm.h"
#include "hw/core/boards.h"
#include "hw/core/clock.h"
#include "hw/core/irq.h"
#include "hw/core/loader.h"
#include "hw/core/qdev-clock.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "hw/misc/torq.h"
#include "qemu/error-report.h"
#include "system/address-spaces.h"
#include "system/system.h"
#include "target/arm/cpu.h"

/* Code and data SRAM (the RAM the Zephyr ELF is linked into) */
#define SR200_CODE_BASE     0x12000000
#define SR200_CODE_SIZE     (6 * MiB)
#define SR200_CODE_VECTORS  0x12001000
/* Space from the flash base to the end of the code RAM */
#define SR200_KERNEL_MAX_SIZE (SR200_CODE_SIZE - \
                               (SR200_CODE_VECTORS - SR200_CODE_BASE))
#define SR200_DATA_BASE     0x32000000
#define SR200_DATA_SIZE     (6 * MiB)
/* ApSRAM: the board's main RAM, default size of the RevC board */
#define SR200_APSRAM_BASE   0x70000000
#define SR200_APSRAM_SIZE   (128 * MiB)

#define SR200_UART0_BASE    0x54030000  /* LP UART0 (DTS uart@4030000 under 0x50000000), the console */
#define SR200_UART0_IRQ     51
/* LP UART1 (DTS uart@4031000), disabled in the board DTS: a data port for an image that enables it */
#define SR200_UART1_BASE    0x54031000
#define SR200_UART1_IRQ     52
#define SR200_UART1_FIFO_SIZE 4096
#define SR200_EMMC_BASE     0x54062000  /* DTS sdhc@4062000 under 0x50000000 */
#define SR200_APSRAM_CTRL_BASE 0x50040000  /* DTS memory-controller@40000 under 0x50000000 */
#define SR200_TORQ_BASE     0x50200000
#define SR200_TORQ_IRQ      124
#define SR200_NUM_IRQ       128

static uint64_t sr200_stub_read(void *opaque, hwaddr addr, unsigned size)
{
    return 0;
}

static void sr200_stub_write(void *opaque, hwaddr addr, uint64_t value,
                             unsigned size)
{
}

static const MemoryRegionOps sr200_stub_ops = {
    .read = sr200_stub_read,
    .write = sr200_stub_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static void sr200_add_stub(MemoryRegion *root, const char *name, hwaddr base,
                           uint64_t size)
{
    MemoryRegion *mr = g_new0(MemoryRegion, 1);

    memory_region_init_io(mr, NULL, &sr200_stub_ops, NULL, name, size);
    memory_region_add_subregion_overlap(root, base, mr, -1);
}

/*
 * Status registers that firmware polls until a hardware condition is met
 * (PLL lock, ULP stable). Reading all ones satisfies every bit they test.
 */
static uint64_t sr200_ready_read(void *opaque, hwaddr addr, unsigned size)
{
    return 0xffffffff;
}

static const MemoryRegionOps sr200_ready_ops = {
    .read = sr200_ready_read,
    .write = sr200_stub_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static void sr200_add_ready_reg(MemoryRegion *root, const char *name,
                                hwaddr addr)
{
    MemoryRegion *mr = g_new0(MemoryRegion, 1);

    memory_region_init_io(mr, NULL, &sr200_ready_ops, NULL, name, 4);
    memory_region_add_subregion_overlap(root, addr, mr, 0);
}

/*
 * Status registers whose polls need some bits set and others clear: they read
 * a fixed value of `size` bytes, writes are ignored.
 */
static uint64_t sr200_fixed_read(void *opaque, hwaddr addr, unsigned size)
{
    return *(uint32_t *)opaque >> (addr * 8);
}

static const MemoryRegionOps sr200_fixed_ops = {
    .read = sr200_fixed_read,
    .write = sr200_stub_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static void sr200_add_fixed_reg(MemoryRegion *root, const char *name,
                                hwaddr addr, unsigned size, uint32_t value)
{
    MemoryRegion *mr = g_new0(MemoryRegion, 1);
    uint32_t *opaque = g_new(uint32_t, 1);

    *opaque = value;
    memory_region_init_io(mr, NULL, &sr200_fixed_ops, opaque, name, size);
    memory_region_add_subregion_overlap(root, addr, mr, 0);
}

/*
 * Synopsys DesignWare SPI controller. The PMIC and APSRAM are reached
 * through it. Transfers complete at once: the TX FIFO never fills, and each
 * DR write queues one RX entry that a DR read drains (as zero).
 */
#define SR200_SPI_BASE       0x54037000
#define SR200_SPI_SIZE       0x1000
#define SR200_SPI_IRQ        58
#define SR200_SPI_FIFO_DEPTH 32

#define SPI_REG_SSIENR  0x08
#define SPI_REG_TXFLR   0x20
#define SPI_REG_RXFLR   0x24
#define SPI_REG_SR      0x28
#define SPI_REG_IMR     0x2c
#define SPI_REG_ISR     0x30
#define SPI_REG_RISR    0x34
#define SPI_REG_RXFTLR  0x1c
#define SPI_REG_DR      0x60

#define SPI_ISR_TXE     (1u << 0)
#define SPI_ISR_RXF     (1u << 4)
#define SPI_SR_TFE      (1u << 2)
#define SPI_SR_TFNF     (1u << 1)
#define SPI_SR_RFNE     (1u << 3)

/*
 * The PMIC sits on this bus and uses 2-byte frames: byte 0 holds the
 * register index and the R/W bit, byte 1 holds the value. Reads return the
 * last written value, defaulting to all ones so that "ready" polls pass.
 */
#define SR200_PMIC_REGS 256

typedef struct SR200Spi {
    qemu_irq irq;
    uint32_t regs[SR200_SPI_SIZE / 4];
    uint32_t rx_count;
    uint8_t rx_fifo[SR200_SPI_FIFO_DEPTH];
    uint32_t rx_head;
    uint32_t tx_pending;
    uint8_t tx_addr;
    uint8_t pmic[SR200_PMIC_REGS];
    bool pmic_written[SR200_PMIC_REGS];
} SR200Spi;

static void sr200_spi_rx_push(SR200Spi *s, uint8_t val)
{
    if (s->rx_count < SR200_SPI_FIFO_DEPTH) {
        s->rx_fifo[(s->rx_head + s->rx_count) % SR200_SPI_FIFO_DEPTH] = val;
        s->rx_count++;
    }
}

static uint8_t sr200_spi_rx_pop(SR200Spi *s)
{
    uint8_t val = 0;

    if (s->rx_count) {
        val = s->rx_fifo[s->rx_head];
        s->rx_head = (s->rx_head + 1) % SR200_SPI_FIFO_DEPTH;
        s->rx_count--;
    }
    return val;
}

static void sr200_spi_tx_byte(SR200Spi *s, uint8_t val)
{
    if (!s->tx_pending) {
        s->tx_addr = val;
        s->tx_pending = 1;
        sr200_spi_rx_push(s, 0);
        return;
    }

    s->tx_pending = 0;
    uint8_t idx = s->tx_addr & 0xFE;
    if (s->tx_addr & 0x01) {
        sr200_spi_rx_push(s, s->pmic_written[idx] ? s->pmic[idx] : 0xFF);
    } else {
        s->pmic[idx] = val;
        s->pmic_written[idx] = true;
        sr200_spi_rx_push(s, 0);
    }
}

static uint32_t sr200_spi_raw_status(SR200Spi *s)
{
    uint32_t raw = 0;

    if (s->regs[SPI_REG_SSIENR / 4]) {
        raw |= SPI_ISR_TXE;
    }
    if (s->rx_count > s->regs[SPI_REG_RXFTLR / 4]) {
        raw |= SPI_ISR_RXF;
    }
    return raw;
}

static void sr200_spi_update_irq(SR200Spi *s)
{
    qemu_set_irq(s->irq,
                 (sr200_spi_raw_status(s) & s->regs[SPI_REG_IMR / 4]) != 0);
}

static uint64_t sr200_spi_read(void *opaque, hwaddr addr, unsigned size)
{
    SR200Spi *s = opaque;

    switch (addr) {
    case SPI_REG_TXFLR:
        return 0;
    case SPI_REG_RXFLR:
        return s->rx_count;
    case SPI_REG_SR:
        return SPI_SR_TFE | SPI_SR_TFNF |
               (s->rx_count ? SPI_SR_RFNE : 0);
    case SPI_REG_ISR:
        return sr200_spi_raw_status(s) & s->regs[SPI_REG_IMR / 4];
    case SPI_REG_RISR:
        return sr200_spi_raw_status(s);
    case SPI_REG_DR:
        {
            uint8_t val = sr200_spi_rx_pop(s);
            sr200_spi_update_irq(s);
            return val;
        }
    default:
        return s->regs[addr / 4];
    }
}

static void sr200_spi_write(void *opaque, hwaddr addr, uint64_t value,
                            unsigned size)
{
    SR200Spi *s = opaque;

    switch (addr) {
    case SPI_REG_DR:
        sr200_spi_tx_byte(s, value & 0xFF);
        break;
    case SPI_REG_SSIENR:
        s->regs[addr / 4] = value & 1;
        if (!(value & 1)) {
            s->rx_count = 0;
            s->rx_head = 0;
            s->tx_pending = 0;
        }
        break;
    case SPI_REG_TXFLR:
    case SPI_REG_RXFLR:
    case SPI_REG_SR:
    case SPI_REG_ISR:
    case SPI_REG_RISR:
    case 0x38 ... 0x48: /* error interrupt clear registers (read-only clears) */
        break;
    default:
        s->regs[addr / 4] = value;
        break;
    }
    sr200_spi_update_irq(s);
}

static const MemoryRegionOps sr200_spi_ops = {
    .read = sr200_spi_read,
    .write = sr200_spi_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
    .impl = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static void sr200_add_spi(MemoryRegion *root, qemu_irq irq)
{
    SR200Spi *s = g_new0(SR200Spi, 1);
    MemoryRegion *mr = g_new0(MemoryRegion, 1);

    s->irq = irq;
    memory_region_init_io(mr, NULL, &sr200_spi_ops, s, "sr200.spi",
                          SR200_SPI_SIZE);
    memory_region_add_subregion_overlap(root, SR200_SPI_BASE, mr, 0);
}

static void sr200_add_ram(MemoryRegion *root, const char *name, hwaddr base,
                          uint64_t size)
{
    MemoryRegion *mr = g_new0(MemoryRegion, 1);

    memory_region_init_ram(mr, NULL, name, size, &error_fatal);
    memory_region_add_subregion(root, base, mr);
}

static void sr200_init(MachineState *machine)
{
    MemoryRegion *sysmem = get_system_memory();
    DeviceState *armv7m;
    DeviceState *uart1;
    Clock *sysclk;
    Clock *refclk;

    sr200_add_ram(sysmem, "sr200.code", SR200_CODE_BASE, SR200_CODE_SIZE);
    sr200_add_ram(sysmem, "sr200.data", SR200_DATA_BASE, SR200_DATA_SIZE);
    memory_region_add_subregion(sysmem, SR200_APSRAM_BASE, machine->ram);

    sysclk = clock_new(OBJECT(machine), "SYSCLK");
    /* the Zephyr SysTick of the SR257 CM85 counts at 800 MHz (SYS_CLOCK_HW_CYCLES_PER_SEC) */
    clock_set_hz(sysclk, 800 * 1000 * 1000);
    refclk = clock_new(OBJECT(machine), "REFCLK");
    clock_set_hz(refclk, 32768);

    armv7m = qdev_new(TYPE_ARMV7M);
    qdev_prop_set_uint32(armv7m, "num-irq", SR200_NUM_IRQ);
    /* The reset vector table is at the start of the code RAM (zephyr.bin is flat) */
    qdev_prop_set_uint32(armv7m, "init-svtor", SR200_CODE_VECTORS);
    qdev_prop_set_string(armv7m, "cpu-type", machine->cpu_type);
    qdev_connect_clock_in(armv7m, "cpuclk", sysclk);
    qdev_connect_clock_in(armv7m, "refclk", refclk);
    object_property_set_link(OBJECT(armv7m), "memory", OBJECT(sysmem),
                             &error_abort);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(armv7m), &error_fatal);

    serial_mm_init(sysmem, SR200_UART0_BASE, 2,
                   qdev_get_gpio_in(armv7m, SR200_UART0_IRQ), 115200,
                   serial_hd(0), DEVICE_LITTLE_ENDIAN);
    /*
     * The second -serial, if any: a host link that doesn't share the console. Its deep
     * receive FIFO lets a bulk transfer from the host take one interrupt per 4 KB.
     */
    uart1 = DEVICE(qdev_new(TYPE_SERIAL_MM));
    qdev_prop_set_uint8(uart1, "regshift", 2);
    qdev_prop_set_uint32(uart1, "baudbase", 115200);
    qdev_prop_set_uint32(uart1, "fifo-size", SR200_UART1_FIFO_SIZE);
    qdev_prop_set_chr(uart1, "chardev", serial_hd(1));
    qdev_prop_set_uint8(uart1, "endianness", DEVICE_LITTLE_ENDIAN);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(uart1), &error_fatal);
    sysbus_connect_irq(SYS_BUS_DEVICE(uart1), 0, qdev_get_gpio_in(armv7m, SR200_UART1_IRQ));
    memory_region_add_subregion(sysmem, SR200_UART1_BASE,
                                sysbus_mmio_get_region(SYS_BUS_DEVICE(uart1), 0));

    /*
     * SoC peripheral windows not modeled yet: read as zero, writes ignored.
     * Added at a lower priority so the real devices above win.
     */
    sr200_add_stub(sysmem, "sr200.periph0", 0x40000000, 0x04000000);
    sr200_add_stub(sysmem, "sr200.periph1", 0x50000000, 0x08000000);
    sr200_add_stub(sysmem, "sr200.periph2", 0x58000000, 0x08000000);
    sr200_add_stub(sysmem, "sr200.periph3", 0x80000000, 0x10000000);

    /* ULP stable (AON) and PLL lock status polls */
    sr200_add_ready_reg(sysmem, "sr200.aon-ulp-pwrst", 0x54300700);
    sr200_add_ready_reg(sysmem, "sr200.aon-status", 0x54301210);
    /* AON MC status: low 2 bits select the active PMIC MC state (3 = DVS3) */
    sr200_add_ready_reg(sysmem, "sr200.aon-mc-status", 0x5430052c);
    sr200_add_ready_reg(sysmem, "sr200.pll-status0", 0x5426801c);
    sr200_add_ready_reg(sysmem, "sr200.pll-status1", 0x5402125c);
    sr200_add_ready_reg(sysmem, "sr200.pll1-status", 0x54021278);
    sr200_add_ready_reg(sysmem, "sr200.pll2-status", 0x54021294);
    /*
     * eMMC controller (SDHCI, DTS sdhc@4062000), not modeled: its internal
     * clock is stable after a reset (clock control bit 1), and no card is
     * present (present state: bit 17 card state stable, bit 16 clear), so the
     * driver doesn't wait for its timeouts at boot. The reset register at
     * +0x2f reads 0: resets complete at once.
     */
    sr200_add_fixed_reg(sysmem, "sr200.emmc-clk-ctrl", SR200_EMMC_BASE + 0x2c,
                        2, 0x0003);
    sr200_add_fixed_reg(sysmem, "sr200.emmc-pstate", SR200_EMMC_BASE + 0x24,
                        4, 0x00020000);
    /*
     * APSRAM controller, not modeled: APSRAM is plain RAM. Its PHY scan is
     * done at once and passes (scan control 1 at +0x320: bit 4 done, status
     * bits 2:0 clear), so the driver doesn't wait for its timeout and report
     * a failed init at boot.
     */
    sr200_add_fixed_reg(sysmem, "sr200.apsram-scan-ctrl1",
                        SR200_APSRAM_CTRL_BASE + 0x320, 4, 0x00000010);

    sr200_add_spi(sysmem, qdev_get_gpio_in(armv7m, SR200_SPI_IRQ));

    torq_create_direct(SR200_TORQ_BASE,
                       qdev_get_gpio_in(armv7m, SR200_TORQ_IRQ),
                       SR200_APSRAM_BASE, machine->ram);

    /* Raw binaries (zephyr.bin) are loaded at the flash base */
    armv7m_load_kernel(ARMV7M(armv7m)->cpu, machine->kernel_filename,
                       SR200_CODE_VECTORS, SR200_KERNEL_MAX_SIZE);
}

static void sr200_machine_init(MachineClass *mc)
{
    static const char * const valid_cpu_types[] = {
        ARM_CPU_TYPE_NAME("cortex-m85"),
        NULL
    };

    mc->desc = "Synaptics SR200 board (Cortex-M85 + Torq NPU)";
    mc->init = sr200_init;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-m85");
    mc->valid_cpu_types = valid_cpu_types;
    mc->default_ram_size = SR200_APSRAM_SIZE;
    mc->default_ram_id = "sr200.apsram";
    mc->default_cpus = 1;
    mc->max_cpus = 1;
}

DEFINE_MACHINE_ARM("sr200", sr200_machine_init)
