// Copyright 2026 Synaptics Inc.
//
// SPDX-License-Identifier: GPL-2.0-or-later

#include "qemu/osdep.h"
#include "libqtest.h"
#include "libqos/pci.h"
#include "libqos/qos-smmuv3.h"
#include "qobject/qdict.h"

#define TORQ_BASE UINT64_C(0xf7600000)
#define SMMU_BASE UINT64_C(0xf7800000)
#define TORQ_IRQ_PENDING UINT64_C(0xf7e59208)
#define TORQ_IRQ_BIT (1U << 20)

/*
 * The server is built apart from QEMU (hardware/device_model_server of
 * torq-compiler): the tests run only with its path in TORQ_DEVICE_MODEL_SERVER.
 */
static const char *server;

static QTestState *torq_start(void)
{
    return qtest_initf("-global torq.server=%s "
                       "-machine astra_sl,memory-backend=ram -m 512M "
                       "-object memory-backend-shm,id=ram,size=512M,share=on "
                       "-nodefaults -display none", server);
}

static void torq_registers(void)
{
    QTestState *qts = torq_start();

    qtest_writeq(qts, TORQ_BASE, UINT64_C(0x12345678abcdef01));
    g_assert_cmphex(qtest_readq(qts, TORQ_BASE), ==,
                    UINT64_C(0x12345678abcdef01));
    qtest_quit(qts);
}

/* The LRAM takes byte and halfword accesses. */
static void torq_lram_small_accesses(void)
{
    QTestState *qts = torq_start();

    qtest_writel(qts, TORQ_BASE + 0x48, 0x12345678);
    qtest_writeb(qts, TORQ_BASE + 0x49, 0xab);
    g_assert_cmphex(qtest_readl(qts, TORQ_BASE + 0x48), ==, 0x1234ab78);
    qtest_writew(qts, TORQ_BASE + 0x4a, 0xcdef);
    g_assert_cmphex(qtest_readl(qts, TORQ_BASE + 0x48), ==, 0xcdefab78);
    g_assert_cmphex(qtest_readb(qts, TORQ_BASE + 0x49), ==, 0xab);
    g_assert_cmphex(qtest_readw(qts, TORQ_BASE + 0x4a), ==, 0xcdef);
    /* the last word of the LRAM, and the registers, which only take words */
    qtest_writel(qts, TORQ_BASE + 0x7fffc, 0);
    qtest_writeb(qts, TORQ_BASE + 0x7ffff, 0x5a);
    g_assert_cmphex(qtest_readl(qts, TORQ_BASE + 0x7fffc), ==, 0x5a000000);
    qtest_writel(qts, TORQ_BASE + 0x1f0004, 0);
    qtest_writeb(qts, TORQ_BASE + 0x1f0007, 0x10);
    g_assert_cmphex(qtest_readl(qts, TORQ_BASE + 0x1f0004), ==, 0);
    qtest_quit(qts);
}

static void torq_cdma(void)
{
    QTestState *qts = torq_start();

    qtest_writel(qts, TORQ_BASE, 0x89abcdef);
    qtest_writel(qts, TORQ_BASE + 0x1ff010, 0);
    qtest_writel(qts, TORQ_BASE + 0x1ff018, 4);
    qtest_writel(qts, TORQ_BASE + 0x1ff020, 0x00040004);
    qtest_writel(qts, TORQ_BASE + 0x1ff008, 1);
    qtest_writel(qts, TORQ_BASE + 0x1fe20c, 1);
    qtest_writel(qts, TORQ_BASE + 0x1fc004, 1 << 12);
    qtest_writel(qts, TORQ_BASE + 0x1ff000, 1);
    g_assert_false(qtest_readl(qts, TORQ_BASE + 0x1ff004) & (1U << 16));
    qtest_clock_step(qts, 1000);
    g_assert_cmphex(qtest_readl(qts, TORQ_BASE + 4), ==, 0x89abcdef);
    g_assert_true(qtest_readl(qts, TORQ_BASE + 0x1ff004) & (1U << 16));
    qtest_quit(qts);
}

static void torq_virtual_completion(void)
{
    QTestState *qts = qtest_initf(
        "-global torq.server=%s "
        "-machine astra_sl,memory-backend=ram -m 512M "
        "-object memory-backend-shm,id=ram,size=512M,share=on "
        "-global torq.time-scale=2.5 -nodefaults -display none", server);
    int64_t started;

    qtest_writel(qts, TORQ_BASE, 0x90010100);
    qtest_writel(qts, TORQ_BASE + 4, 0);
    qtest_writel(qts, TORQ_BASE + 0x1f0004, 1U << 28);
    qtest_writel(qts, TORQ_BASE + 0x1f0008, 1);
    qtest_writel(qts, TORQ_BASE + 0x1fc004, 1);
    qtest_writel(qts, UINT64_C(0xf7e59108), TORQ_IRQ_BIT);
    started = qtest_clock_step(qts, 10000);
    qtest_writel(qts, TORQ_BASE + 0x1f0010, 1);
    g_assert_cmpint(qtest_clock_set(qts, started), ==, started);
    g_assert_false(qtest_readl(qts, TORQ_BASE + 0x1f000c) & 1);
    g_assert_false(qtest_readl(qts, TORQ_IRQ_PENDING) & TORQ_IRQ_BIT);
    qtest_clock_step(qts, 2499);
    g_assert_false(qtest_readl(qts, TORQ_BASE + 0x1f000c) & 1);
    g_assert_true(qtest_readl(qts, TORQ_BASE + 0x1f0010) & 1);
    g_assert_false(qtest_readl(qts, TORQ_IRQ_PENDING) & TORQ_IRQ_BIT);
    g_assert_cmpint(qtest_clock_step(qts, 1), ==, started + 2500);
    g_assert_true(qtest_readl(qts, TORQ_BASE + 0x1f000c) & 1);
    g_assert_false(qtest_readl(qts, TORQ_BASE + 0x1f0010) & 1);
    g_assert_true(qtest_readl(qts, TORQ_IRQ_PENDING) & TORQ_IRQ_BIT);
    qtest_writel(qts, TORQ_BASE + 0x1f000c, 1);
    qtest_writel(qts, TORQ_BASE + 0x1f0010, 1);
    qtest_writel(qts, UINT64_C(0xf7e10378), 0);
    qtest_clock_step(qts, 2500);
    g_assert_cmphex(qtest_readl(qts, TORQ_BASE + 0x1fd000), ==, 3);
    g_assert_false(qtest_readl(qts, TORQ_BASE + 0x1f000c) & 1);
    qtest_quit(qts);
}

static void torq_concurrent_guest(void)
{
    /* Launch NSS, count polling iterations, store the count, then WFI. */
    const uint32_t code[] = {
        0xd2800200, 0xf2beefe0, 0x52800021, 0xb9000001,
        0xd2800002, 0x91000442, 0xb85fc001, 0x3607ffc1,
        0xd2820003, 0xf2a80003, 0xf9000062, 0xd503207f, 0x17ffffff,
    };
    QTestState *qts = qtest_initf(
        "-global torq.server=%s "
        "-machine astra_sl,memory-backend=ram -m 512M -smp 1 "
        "-object memory-backend-shm,id=ram,size=512M,share=on "
        "-global torq.time-scale=10 -accel tcg "
        "-icount shift=0,sleep=off -S "
        "-device loader,addr=0x40000000,cpu-num=0 "
        "-nodefaults -display none", server);
    int64_t end = g_get_monotonic_time() + 20 * G_TIME_SPAN_SECOND;
    uint64_t iterations;

    for (size_t index = 0; index < ARRAY_SIZE(code); index++) {
        qtest_writel(qts, UINT64_C(0x40000000) + index * 4, code[index]);
    }
    qtest_writel(qts, TORQ_BASE, 0x90010100);
    qtest_writel(qts, TORQ_BASE + 4, 0);
    qtest_writel(qts, TORQ_BASE + 0x1f0004, 1U << 28);
    qtest_writel(qts, TORQ_BASE + 0x1f0008, 1);
    qtest_writel(qts, TORQ_BASE + 0x1fc004, 1);
    qtest_qmp_assert_success(qts, "{'execute': 'cont'}");
    do {
        iterations = qtest_readq(qts, UINT64_C(0x40001000));
        g_assert_cmpint(g_get_monotonic_time(), <, end);
        if (!iterations) {
            g_usleep(1000);
        }
    } while (!iterations);
    g_assert_cmpuint(iterations, >, 1);
    g_assert_true(qtest_readl(qts, TORQ_BASE + 0x1f000c) & 1);
    qtest_quit(qts);
}

static void torq_snapshot(bool alias)
{
    QTestState *qts = torq_start();
    uint64_t table = QSMMU_SPACE_OFFS_NS + QSMMU_L2_PTE_VAL;
    uint64_t target = QSMMU_SPACE_OFFS_NS + QSMMU_L3_PTE_VAL;
    uint8_t empty_tables[4 * 4096] = { 0 };
    QDict *response;

    g_assert_cmpuint(qsmmu_build_translation(qts, QSMMU_TM_S1_ONLY,
                                             QSMMU_SPACE_NONSECURE, 1), ==, 0);
    qtest_memwrite(qts, QSMMU_SPACE_OFFS_NS + QSMMU_VTTB,
                    empty_tables, sizeof(empty_tables));
    qtest_writeq(qts, QSMMU_SPACE_OFFS_NS + QSMMU_VTTB,
                  (QSMMU_SPACE_OFFS_NS + QSMMU_L0_PTE_VAL) |
                  QSMMU_NON_LEAF_PTE_MASK);
    qtest_writeq(qts, QSMMU_SPACE_OFFS_NS + QSMMU_L0_PTE_VAL,
                  (QSMMU_SPACE_OFFS_NS + QSMMU_L1_PTE_VAL) |
                  QSMMU_NON_LEAF_PTE_MASK);
    qtest_writeq(qts, QSMMU_SPACE_OFFS_NS + QSMMU_L1_PTE_VAL,
                  table | QSMMU_NON_LEAF_PTE_MASK);
    qtest_writeq(qts, table + sizeof(uint64_t),
                  target | QSMMU_LEAF_PTE_RW_MASK);
    if (alias) {
        qtest_writeq(qts, table + 2 * sizeof(uint64_t),
                      target | QSMMU_LEAF_PTE_RW_MASK);
    }
    qsmmu_program_regs(qts, SMMU_BASE, QSMMU_SPACE_NONSECURE);
    qtest_readl(qts, TORQ_BASE + 0x1f000c);
    response = qtest_qmp(qts, "{'execute': 'query-status'}");
    g_assert_nonnull(qdict_get_qdict(response, "return"));
    /*
     * Two IOVAs that alias one RAM page don't stop the VM: the server gets a
     * copy per IOVA range and keeps the copies the same
     * (test_alias_reads_back_write in the server's tests). Only the FPGA
     * backend warns about them.
     */
    g_assert_cmpstr(qdict_get_str(qdict_get_qdict(response, "return"),
                                   "status"), !=, "io-error");
    g_assert_cmpuint(qtest_readl(qts, SMMU_BASE + 0x100a8), ==, 0);
    qobject_unref(response);
    qtest_quit(qts);
}

static void torq_snapshot_valid(void)
{
    torq_snapshot(false);
}

static void torq_snapshot_alias(void)
{
    torq_snapshot(true);
}

/* Stops QEMU's child, the TORQ server, so that it no longer replies. */
static bool torq_stop_server(QTestState *qts)
{
    g_autofree char *parent = g_strdup_printf("%d", (int)qtest_pid(qts));
    char *argv[] = { (char *)"pkill", (char *)"-STOP", (char *)"-P", parent,
                     NULL };
    int status;

    if (!g_spawn_sync(NULL, argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL,
                      NULL, NULL, &status, NULL)) {
        return false;
    }
    g_assert_true(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    return true;
}

/*
 * A server that stops replying is killed and restarted after timeout-ms, like
 * a crashed one, and the VM keeps running; without restarts, the VM stops.
 */
static void torq_unresponsive(bool restart)
{
    QTestState *qts = qtest_initf(
        "-global torq.server=%s "
        "-machine astra_sl,memory-backend=ram -m 512M "
        "-object memory-backend-shm,id=ram,size=512M,share=on "
        "-global torq.timeout-ms=2000 -global torq.restart=%s "
        "-nodefaults -display none", server, restart ? "on" : "off");
    QDict *response;

    if (!torq_stop_server(qts)) {
        g_test_skip("pkill is not available");
        qtest_quit(qts);
        return;
    }
    /* the read fails after timeout-ms */
    g_assert_cmphex(qtest_readl(qts, TORQ_BASE), ==, UINT32_MAX);
    response = qtest_qmp(qts, "{'execute': 'query-status'}");
    g_assert_cmpstr(qdict_get_str(qdict_get_qdict(response, "return"),
                                   "status"), ==,
                    restart ? "running" : "io-error");
    qobject_unref(response);
    if (restart) {
        /* the new server replies */
        qtest_writel(qts, TORQ_BASE, 0x89abcdef);
        g_assert_cmphex(qtest_readl(qts, TORQ_BASE), ==, 0x89abcdef);
    }
    qtest_quit(qts);
}

static void torq_unresponsive_restart(void)
{
    torq_unresponsive(true);
}

static void torq_unresponsive_stop(void)
{
    torq_unresponsive(false);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    server = getenv("TORQ_DEVICE_MODEL_SERVER");
    if (!server) {
        g_test_skip("TORQ_DEVICE_MODEL_SERVER is not set");
        return 0;
    }
    qtest_add_func("/torq/registers", torq_registers);
    qtest_add_func("/torq/lram-small-accesses", torq_lram_small_accesses);
    qtest_add_func("/torq/cdma", torq_cdma);
    qtest_add_func("/torq/virtual-completion", torq_virtual_completion);
    qtest_add_func("/torq/concurrent-guest", torq_concurrent_guest);
    qtest_add_func("/torq/snapshot", torq_snapshot_valid);
    qtest_add_func("/torq/alias", torq_snapshot_alias);
    qtest_add_func("/torq/unresponsive-restart", torq_unresponsive_restart);
    qtest_add_func("/torq/unresponsive-stop", torq_unresponsive_stop);
    return g_test_run();
}
