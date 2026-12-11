/*
 * Unit tests of the TORQ device's emulation of the CPU data cache
 *
 * Copyright (c) 2026 Synaptics Inc.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/misc/torq-cache.h"
#include "hw/misc/torq-protocol.h"

#define PAGE 4096
#define LINE 64
#define RAM_SIZE (4 * PAGE)

/* Stand-ins for the QEMU memory API that torq-cache.c uses. */
static uint8_t ram[RAM_SIZE];
static MemoryRegion ram_region;
static RamCacheMaintFn handler;
static void *handler_opaque;

void *memory_region_get_ram_ptr(const MemoryRegion *mr)
{
    g_assert(mr == &ram_region);
    return ram;
}

uint64_t memory_region_size(const MemoryRegion *mr)
{
    g_assert(mr == &ram_region);
    return RAM_SIZE;
}

bool ram_cache_maint_set_handler(RamCacheMaintFn fn, void *opaque)
{
    if (fn && handler) {
        return false;
    }
    handler = fn;
    handler_opaque = opaque;
    return true;
}

/* What the guest CPU does: maintain a line, or map a page non-cacheable. */
static void maint(uint64_t offset, uint64_t size, RamCacheMaintOp op)
{
    handler(handler_opaque, &ram_region, offset, size, op);
}

static GArray *mappings_new(uint32_t permissions)
{
    GArray *mappings = g_array_new(false, false, sizeof(TorqMapping));
    TorqMapping mapping = {
        .iova = 0x100000,
        .offset = 0,
        .size = 2 * PAGE,
        .permissions = permissions,
    };

    g_array_append_val(mappings, mapping);
    return mappings;
}

/* A job whose NPU writes @value over the first @size bytes of RAM. */
static void run_job(TorqCache *cache, GArray *mappings, uint8_t value,
                    uint64_t size)
{
    torq_cache_expose_dram(cache, mappings);
    torq_cache_restore_cpu(cache);
    torq_cache_before_publish(cache, mappings);
    memset(ram, value, size);
    torq_cache_after_publish(cache);
}

static TorqCache *setup(void)
{
    TorqCache *cache;

    memset(ram, 0x11, sizeof(ram));
    cache = torq_cache_new(&ram_region, true, false, &error_abort);
    g_assert(cache);
    return cache;
}

static void test_stale_until_invalidated(void)
{
    TorqCache *cache = setup();
    g_autoptr(GArray) mappings = mappings_new(TORQ_MEM_READ | TORQ_MEM_WRITE);

    run_job(cache, mappings, 0xaa, 2 * LINE);
    /* the CPU still sees what it had before the job */
    g_assert_cmpuint(ram[0], ==, 0x11);
    g_assert_cmpuint(ram[LINE], ==, 0x11);
    maint(0, LINE, RAM_CACHE_INVALIDATE);
    g_assert_cmpuint(ram[0], ==, 0xaa);
    g_assert_cmpuint(ram[LINE - 1], ==, 0xaa);
    g_assert_cmpuint(ram[LINE], ==, 0x11);
    maint(LINE, LINE, RAM_CACHE_CLEAN_INVALIDATE);
    g_assert_cmpuint(ram[LINE], ==, 0xaa);
    /* a clean alone keeps a clean stale line stale */
    run_job(cache, mappings, 0xbb, LINE);
    maint(0, LINE, RAM_CACHE_CLEAN);
    g_assert_cmpuint(ram[0], ==, 0xaa);
    maint(0, LINE, RAM_CACHE_INVALIDATE);
    g_assert_cmpuint(ram[0], ==, 0xbb);
    torq_cache_free(cache);
}

static void test_npu_reads_dram(void)
{
    TorqCache *cache = setup();
    g_autoptr(GArray) mappings = mappings_new(TORQ_MEM_READ | TORQ_MEM_WRITE);

    run_job(cache, mappings, 0xaa, LINE);
    torq_cache_expose_dram(cache, mappings);
    g_assert_cmpuint(ram[0], ==, 0xaa);
    torq_cache_restore_cpu(cache);
    g_assert_cmpuint(ram[0], ==, 0x11);
    /* a job that doesn't write the line keeps it stale, with its DRAM */
    run_job(cache, mappings, 0xcc, 0);
    g_assert_cmpuint(ram[0], ==, 0x11);
    maint(0, LINE, RAM_CACHE_INVALIDATE);
    g_assert_cmpuint(ram[0], ==, 0xaa);
    torq_cache_free(cache);
}

static void test_dirty_line(void)
{
    TorqCache *cache = setup();
    g_autoptr(GArray) mappings = mappings_new(TORQ_MEM_READ | TORQ_MEM_WRITE);

    /* the CPU writes a stale line: a clean writes it over the NPU's data */
    run_job(cache, mappings, 0xaa, 2 * LINE);
    ram[0] = 0x22;
    maint(0, LINE, RAM_CACHE_CLEAN);
    maint(0, LINE, RAM_CACHE_INVALIDATE);
    g_assert_cmpuint(ram[0], ==, 0x22);
    g_assert_cmpuint(ram[1], ==, 0x11);
    /* an invalidate without clean discards the CPU's write */
    ram[LINE] = 0x33;
    maint(LINE, LINE, RAM_CACHE_INVALIDATE);
    g_assert_cmpuint(ram[LINE], ==, 0xaa);
    torq_cache_free(cache);
}

static void test_uncached_pages(void)
{
    TorqCache *cache = setup();
    g_autoptr(GArray) mappings = mappings_new(TORQ_MEM_READ | TORQ_MEM_WRITE);

    /* mapping a page non-cacheable shows the CPU the DRAM */
    run_job(cache, mappings, 0xaa, LINE);
    maint(0, PAGE, RAM_CACHE_UNCACHED_MAP);
    g_assert_cmpuint(ram[0], ==, 0xaa);
    /* and the page doesn't go stale any more */
    run_job(cache, mappings, 0xbb, LINE);
    g_assert_cmpuint(ram[0], ==, 0xbb);
    /* until a clean, as when a cached buffer reuses the page */
    maint(0, LINE, RAM_CACHE_CLEAN);
    run_job(cache, mappings, 0xcc, LINE);
    g_assert_cmpuint(ram[0], ==, 0xbb);
    torq_cache_free(cache);
}

static void test_aliases_and_read_only(void)
{
    TorqCache *cache = setup();
    g_autoptr(GArray) mappings = mappings_new(TORQ_MEM_READ | TORQ_MEM_WRITE);
    g_autoptr(GArray) read_only = mappings_new(TORQ_MEM_READ);
    TorqMapping alias = g_array_index(mappings, TorqMapping, 0);

    /* two IOVA ranges of the same RAM record each line once */
    alias.iova = 0x200000;
    g_array_append_val(mappings, alias);
    run_job(cache, mappings, 0xaa, LINE);
    g_assert_cmpuint(ram[0], ==, 0x11);
    maint(0, LINE, RAM_CACHE_INVALIDATE);
    g_assert_cmpuint(ram[0], ==, 0xaa);
    /* the NPU can't write a read-only mapping: nothing to record */
    run_job(cache, read_only, 0xbb, LINE);
    g_assert_cmpuint(ram[0], ==, 0xbb);
    torq_cache_free(cache);
}

static void test_single_handler(void)
{
    TorqCache *cache = setup();
    Error *error = NULL;

    g_assert_null(torq_cache_new(&ram_region, true, false, &error));
    error_free(error);
    torq_cache_free(cache);
    g_assert_null(handler);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/torq-cache/stale-until-invalidated",
                    test_stale_until_invalidated);
    g_test_add_func("/torq-cache/npu-reads-dram", test_npu_reads_dram);
    g_test_add_func("/torq-cache/dirty-line", test_dirty_line);
    g_test_add_func("/torq-cache/uncached-pages", test_uncached_pages);
    g_test_add_func("/torq-cache/aliases-and-read-only",
                    test_aliases_and_read_only);
    g_test_add_func("/torq-cache/single-handler", test_single_handler);
    return g_test_run();
}
