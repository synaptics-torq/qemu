/*
 * TORQ device: emulation of the CPU data cache around NPU jobs
 *
 * Copyright (c) 2026 Synaptics Inc.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/misc/torq-cache.h"
#include "hw/misc/torq-protocol.h"

#define TORQ_CACHE_LINE 64
#define TORQ_CACHE_PAGE 4096
#define TORQ_CACHE_LINES (TORQ_CACHE_PAGE / TORQ_CACHE_LINE)

QEMU_BUILD_BUG_ON(TORQ_CACHE_LINES != 64);

/* The stale lines of one page of RAM, one bit per line in the masks. */
typedef struct TorqStalePage {
    uint64_t index;
    /* lines whose CPU view (guest RAM) differs from the DRAM */
    uint64_t stale;
    /* stale lines the CPU wrote after they went stale */
    uint64_t dirty;
    /* stale lines that show the DRAM content during a request */
    uint64_t exposed;
    uint8_t dram[TORQ_CACHE_PAGE];
    /* CPU view when the line went stale, to tell whether the CPU wrote it */
    uint8_t cpu[TORQ_CACHE_PAGE];
    /* CPU view of the exposed lines */
    uint8_t saved[TORQ_CACHE_PAGE];
} TorqStalePage;

/* A RAM range written by the NPU and its CPU view before the job's writes. */
typedef struct TorqSnapshot {
    uint64_t offset;
    uint64_t size;
    uint8_t *data;
} TorqSnapshot;

struct TorqCache {
    MemoryRegion *ram;
    uint8_t *host;
    uint64_t size;
    bool emulate;
    bool trace;
    bool handling;
    GHashTable *pages;
    GPtrArray *exposed;
    GArray *snapshots;
    uint8_t *maintained;
    /*
     * Pages the CPU maps non-cacheable, such as the buffers of an uncached
     * dma-buf heap: the CPU reads them from the DRAM, so they never go
     * stale. A clean of the page (as when a cached buffer reuses it) clears
     * the mark.
     */
    uint8_t *uncached;
};

static TorqStalePage *stale_page(TorqCache *cache, uint64_t index,
                                 bool create)
{
    TorqStalePage *page = g_hash_table_lookup(cache->pages,
                                              GSIZE_TO_POINTER(index));

    if (!page && create) {
        page = g_new0(TorqStalePage, 1);
        page->index = index;
        g_hash_table_insert(cache->pages, GSIZE_TO_POINTER(index), page);
    }
    return page;
}

static uint8_t *line_host(TorqCache *cache, TorqStalePage *page,
                          unsigned line)
{
    return cache->host + page->index * TORQ_CACHE_PAGE +
           line * TORQ_CACHE_LINE;
}

/* Whether the CPU wrote a stale line, given its current CPU view @cpu. */
static bool line_dirty(TorqStalePage *page, unsigned line, const uint8_t *cpu)
{
    return (page->dirty >> line & 1) ||
           memcmp(cpu, page->cpu + line * TORQ_CACHE_LINE, TORQ_CACHE_LINE);
}

static void drop_line(TorqStalePage *page, unsigned line)
{
    uint64_t bit = UINT64_C(1) << line;

    page->stale &= ~bit;
    page->dirty &= ~bit;
    page->exposed &= ~bit;
}

static void remove_if_clean(TorqCache *cache, TorqStalePage *page)
{
    if (!page->stale) {
        g_hash_table_remove(cache->pages, GSIZE_TO_POINTER(page->index));
    }
}

/* The CPU maps a page non-cacheable: its next reads see the DRAM. */
static void reveal_page(TorqCache *cache, uint64_t index)
{
    TorqStalePage *page = stale_page(cache, index, false);

    if (!page) {
        return;
    }
    for (unsigned line = 0; line < TORQ_CACHE_LINES; line++) {
        if (page->stale >> line & 1) {
            memcpy(line_host(cache, page, line),
                   page->dram + line * TORQ_CACHE_LINE, TORQ_CACHE_LINE);
            drop_line(page, line);
        }
    }
    remove_if_clean(cache, page);
}

static void torq_cache_maint(void *opaque, MemoryRegion *mr,
                             ram_addr_t offset, uint64_t size,
                             RamCacheMaintOp op)
{
    TorqCache *cache = opaque;

    if (mr != cache->ram || offset >= cache->size) {
        return;
    }
    size = MIN(size, cache->size - offset);
    for (uint64_t index = offset / TORQ_CACHE_PAGE;
         index * TORQ_CACHE_PAGE < offset + size; index++) {
        if (cache->trace) {
            cache->maintained[index] |= op;
        }
        if (op == RAM_CACHE_UNCACHED_MAP) {
            cache->uncached[index] = 1;
            if (cache->emulate) {
                reveal_page(cache, index);
            }
        } else if (op & RAM_CACHE_CLEAN) {
            cache->uncached[index] = 0;
        }
    }
    if (!cache->emulate || op == RAM_CACHE_UNCACHED_MAP) {
        return;
    }
    for (uint64_t global = offset / TORQ_CACHE_LINE;
         global * TORQ_CACHE_LINE < offset + size; global++) {
        TorqStalePage *page = stale_page(cache, global / TORQ_CACHE_LINES,
                                         false);
        unsigned line = global % TORQ_CACHE_LINES;

        if (!page || !(page->stale >> line & 1)) {
            continue;
        }
        uint8_t *host = line_host(cache, page, line);
        bool dirty = line_dirty(page, line, host);

        if (op == RAM_CACHE_INVALIDATE ||
            (op == RAM_CACHE_CLEAN_INVALIDATE && !dirty)) {
            /* the CPU drops its line, and its next read sees the DRAM */
            memcpy(host, page->dram + line * TORQ_CACHE_LINE,
                   TORQ_CACHE_LINE);
            drop_line(page, line);
        } else if (dirty) {
            /* the clean writes the CPU's line back over the NPU's data */
            drop_line(page, line);
        }
        remove_if_clean(cache, page);
    }
}

TorqCache *torq_cache_new(MemoryRegion *ram, bool emulate, bool trace,
                          Error **errp)
{
    TorqCache *cache = g_new0(TorqCache, 1);

    cache->ram = ram;
    cache->host = memory_region_get_ram_ptr(ram);
    cache->size = memory_region_size(ram);
    cache->emulate = emulate;
    cache->trace = trace;
    cache->pages = g_hash_table_new_full(g_direct_hash, g_direct_equal,
                                         NULL, g_free);
    cache->exposed = g_ptr_array_new();
    cache->snapshots = g_array_new(false, false, sizeof(TorqSnapshot));
    if (trace) {
        cache->maintained = g_malloc0(DIV_ROUND_UP(cache->size,
                                                   TORQ_CACHE_PAGE));
    }
    cache->uncached = g_malloc0(DIV_ROUND_UP(cache->size, TORQ_CACHE_PAGE));
    if (!ram_cache_maint_set_handler(torq_cache_maint, cache)) {
        error_setg(errp, "another device already handles cache maintenance");
        torq_cache_free(cache);
        return NULL;
    }
    cache->handling = true;
    return cache;
}

void torq_cache_free(TorqCache *cache)
{
    if (!cache) {
        return;
    }
    if (cache->handling) {
        ram_cache_maint_set_handler(NULL, NULL);
    }
    for (size_t index = 0; index < cache->snapshots->len; index++) {
        g_free(g_array_index(cache->snapshots, TorqSnapshot, index).data);
    }
    g_array_unref(cache->snapshots);
    g_ptr_array_unref(cache->exposed);
    g_hash_table_unref(cache->pages);
    g_free(cache->maintained);
    g_free(cache->uncached);
    g_free(cache);
}

/* Show the NPU the DRAM content of the stale lines in a RAM range. */
static void expose_range(TorqCache *cache, uint64_t offset, uint64_t size)
{
    for (uint64_t index = offset / TORQ_CACHE_PAGE;
         index * TORQ_CACHE_PAGE < offset + size; index++) {
        TorqStalePage *page = stale_page(cache, index, false);
        uint64_t start = index * TORQ_CACHE_PAGE;

        if (!page || !(page->stale & ~page->exposed)) {
            continue;
        }
        if (!page->exposed) {
            g_ptr_array_add(cache->exposed, page);
        }
        for (unsigned line = 0; line < TORQ_CACHE_LINES; line++) {
            uint64_t at = start + line * TORQ_CACHE_LINE;
            unsigned from = line * TORQ_CACHE_LINE;

            if (!(page->stale >> line & 1) || (page->exposed >> line & 1) ||
                at + TORQ_CACHE_LINE <= offset || at >= offset + size) {
                continue;
            }
            memcpy(page->saved + from, cache->host + at, TORQ_CACHE_LINE);
            memcpy(cache->host + at, page->dram + from, TORQ_CACHE_LINE);
            page->exposed |= UINT64_C(1) << line;
        }
    }
}

void torq_cache_expose_dram(TorqCache *cache, GArray *mappings)
{
    if (!cache->emulate) {
        return;
    }
    for (size_t index = 0; index < mappings->len; index++) {
        TorqMapping *mapping = &g_array_index(mappings, TorqMapping, index);

        expose_range(cache, mapping->offset, mapping->size);
    }
}

void torq_cache_restore_cpu(TorqCache *cache)
{
    for (size_t index = 0; index < cache->exposed->len; index++) {
        TorqStalePage *page = g_ptr_array_index(cache->exposed, index);

        for (unsigned line = 0; line < TORQ_CACHE_LINES; line++) {
            if (page->exposed >> line & 1) {
                memcpy(line_host(cache, page, line),
                       page->saved + line * TORQ_CACHE_LINE, TORQ_CACHE_LINE);
            }
        }
        page->exposed = 0;
    }
    g_ptr_array_set_size(cache->exposed, 0);
}

static gint snapshot_compare(gconstpointer first, gconstpointer second)
{
    const TorqSnapshot *left = first;
    const TorqSnapshot *right = second;

    return (left->offset > right->offset) - (left->offset < right->offset);
}

void torq_cache_before_publish(TorqCache *cache, GArray *mappings)
{
    if (!cache->emulate) {
        return;
    }
    g_assert(!cache->snapshots->len);
    /* the union of the writable RAM ranges, so that aliases count once */
    for (size_t index = 0; index < mappings->len; index++) {
        TorqMapping *mapping = &g_array_index(mappings, TorqMapping, index);
        TorqSnapshot range = {
            .offset = mapping->offset,
            .size = mapping->size,
        };

        if (mapping->permissions & TORQ_MEM_WRITE) {
            g_array_append_val(cache->snapshots, range);
        }
    }
    g_array_sort(cache->snapshots, snapshot_compare);
    size_t kept = 0;
    for (size_t index = 0; index < cache->snapshots->len; index++) {
        TorqSnapshot *range = &g_array_index(cache->snapshots, TorqSnapshot,
                                             index);
        TorqSnapshot *last = kept ?
            &g_array_index(cache->snapshots, TorqSnapshot, kept - 1) : NULL;

        if (last && range->offset <= last->offset + last->size) {
            last->size = MAX(last->size,
                             range->offset + range->size - last->offset);
        } else {
            g_array_index(cache->snapshots, TorqSnapshot, kept++) = *range;
        }
    }
    g_array_set_size(cache->snapshots, kept);
    for (size_t index = 0; index < kept; index++) {
        TorqSnapshot *range = &g_array_index(cache->snapshots, TorqSnapshot,
                                             index);

        range->data = g_memdup2(cache->host + range->offset, range->size);
        expose_range(cache, range->offset, range->size);
    }
}

/* Record the NPU's write of one line: the CPU's view was @cpu before it. */
static void record_line(TorqCache *cache, uint64_t at, const uint8_t *cpu)
{
    TorqStalePage *page = stale_page(cache, at / TORQ_CACHE_PAGE, false);
    unsigned line = at % TORQ_CACHE_PAGE / TORQ_CACHE_LINE;
    unsigned from = line * TORQ_CACHE_LINE;
    uint64_t bit = UINT64_C(1) << line;
    bool was_stale = page && (page->stale & bit);
    uint8_t *host = cache->host + at;

    if (was_stale) {
        /* handled here: the restore must not bring the old view back */
        page->exposed &= ~bit;
    }
    if (cache->uncached[at / TORQ_CACHE_PAGE] ||
        !memcmp(host, cpu, TORQ_CACHE_LINE)) {
        /* the CPU reads the DRAM, or the DRAM now holds what it sees */
        if (was_stale) {
            drop_line(page, line);
        }
        return;
    }
    bool dirty = was_stale && line_dirty(page, line, cpu);

    page = page ? page : stale_page(cache, at / TORQ_CACHE_PAGE, true);
    memcpy(page->dram + from, host, TORQ_CACHE_LINE);
    memcpy(page->cpu + from, cpu, TORQ_CACHE_LINE);
    memcpy(host, cpu, TORQ_CACHE_LINE);
    page->stale |= bit;
    page->dirty = dirty ? page->dirty | bit : page->dirty & ~bit;
}

static gboolean page_is_clean(gpointer key, gpointer value, gpointer opaque)
{
    TorqStalePage *page = value;

    return !page->stale;
}

void torq_cache_after_publish(TorqCache *cache)
{
    if (!cache->emulate) {
        return;
    }
    for (size_t index = 0; index < cache->snapshots->len; index++) {
        TorqSnapshot *range = &g_array_index(cache->snapshots, TorqSnapshot,
                                             index);

        for (uint64_t at = 0; at < range->size; at += TORQ_CACHE_LINE) {
            record_line(cache, range->offset + at, range->data + at);
        }
        g_free(range->data);
    }
    g_array_set_size(cache->snapshots, 0);
    torq_cache_restore_cpu(cache);
    g_hash_table_foreach_remove(cache->pages, page_is_clean, NULL);
}

static void report_mappings(TorqCache *cache, uint64_t job, const char *when,
                            GArray *mappings)
{
    for (size_t first = 0; first < mappings->len;) {
        TorqMapping *start = &g_array_index(mappings, TorqMapping, first);
        uint64_t end = start->iova;
        uint64_t pages = 0, cleaned = 0, invalidated = 0, stale = 0;
        uint64_t uncached = 0;
        size_t next = first;

        /* one line per IOVA-contiguous run with the same permissions */
        for (; next < mappings->len; next++) {
            TorqMapping *mapping = &g_array_index(mappings, TorqMapping, next);

            if (mapping->iova != end ||
                mapping->permissions != start->permissions) {
                break;
            }
            end += mapping->size;
            for (uint64_t index = mapping->offset / TORQ_CACHE_PAGE;
                 index * TORQ_CACHE_PAGE < mapping->offset + mapping->size;
                 index++) {
                TorqStalePage *page = stale_page(cache, index, false);

                pages++;
                cleaned += !!(cache->maintained[index] & RAM_CACHE_CLEAN);
                invalidated +=
                    !!(cache->maintained[index] & RAM_CACHE_INVALIDATE);
                stale += page ? ctpop64(page->stale) : 0;
                uncached += cache->uncached[index];
            }
        }
        fprintf(stderr, "torq-cache: job %" PRIu64 " %s: iova 0x%" PRIx64
                " size 0x%" PRIx64 " %s%s pages %" PRIu64 " cleaned %" PRIu64
                " invalidated %" PRIu64 " uncached %" PRIu64
                " stale lines %" PRIu64 "\n",
                job, when, start->iova, end - start->iova,
                start->permissions & TORQ_MEM_READ ? "r" : "-",
                start->permissions & TORQ_MEM_WRITE ? "w" : "-",
                pages, cleaned, invalidated, uncached, stale);
        first = next;
    }
}

void torq_cache_report(TorqCache *cache, uint64_t job, GArray *previous,
                       GArray *mappings)
{
    if (!cache->trace) {
        return;
    }
    if (previous) {
        report_mappings(cache, job - 1, "after", previous);
    }
    report_mappings(cache, job, "before", mappings);
    fprintf(stderr, "torq-cache: job %" PRIu64 " stale pages %u\n", job,
            g_hash_table_size(cache->pages));
    memset(cache->maintained, 0, DIV_ROUND_UP(cache->size, TORQ_CACHE_PAGE));
}
