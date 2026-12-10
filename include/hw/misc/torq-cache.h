/*
 * TORQ device: emulation of the CPU data cache around NPU jobs
 *
 * Copyright (c) 2026 Synaptics Inc.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_TORQ_CACHE_H
#define HW_MISC_TORQ_CACHE_H

#include "system/memory.h"

/*
 * QEMU doesn't model CPU caches, so a guest that forgets the cache
 * maintenance of a non-coherent DMA buffer works here and fails on the real
 * board. TorqCache emulates the worst case for the CPU's view of what the
 * NPU writes: every line the NPU writes is in the CPU's cache with its old
 * content, so the CPU (which reads guest RAM directly) keeps seeing that old
 * content until it invalidates the line (DC IVAC or DC CIVAC). Meanwhile the
 * NPU sees the new content (the DRAM), which TorqCache keeps aside.
 *
 * A line the CPU writes after the NPU wrote it is dirty in the CPU's cache: a
 * clean writes it back over the NPU's data, an invalidate without clean
 * discards it.
 *
 * Pages the CPU maps non-cacheable (the buffers of an uncached dma-buf heap)
 * never go stale: the CPU reads them from the DRAM.
 *
 * Lines the CPU writes but doesn't clean before a job are not emulated: the
 * NPU still sees them.
 */
typedef struct TorqCache TorqCache;

/*
 * @emulate: keep the CPU's view stale as described above.
 * @trace: print, at each job, which mapped pages the guest maintained since
 * the previous job.
 * Installs the RAM cache maintenance handler; fails if another one exists.
 */
TorqCache *torq_cache_new(MemoryRegion *ram, bool emulate, bool trace,
                          Error **errp);
void torq_cache_free(TorqCache *cache);

/*
 * Around the job's PREPARE request, which copies the mapped RAM to the NPU
 * model: show the NPU the DRAM content of the stale lines, then give the
 * CPU its view back. @mappings is a GArray of TorqMapping.
 */
void torq_cache_expose_dram(TorqCache *cache, GArray *mappings);
void torq_cache_restore_cpu(TorqCache *cache);

/*
 * Around the request that publishes the job's writes to RAM: record what the
 * NPU wrote to the writable mappings as stale lines, and give the CPU its old
 * view back.
 */
void torq_cache_before_publish(TorqCache *cache, GArray *mappings);
void torq_cache_after_publish(TorqCache *cache);

/*
 * With @trace: print the maintenance seen since the last call on the
 * mappings of the previous job (@previous, may be NULL) and of job @job.
 */
void torq_cache_report(TorqCache *cache, uint64_t job, GArray *previous,
                       GArray *mappings);

#endif
