// Copyright 2026 Synaptics Inc.
//
// Licensed under the Apache License v2.0
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0


#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "hw/misc/torq-protocol.h"

#include <errno.h>
#include <poll.h>
#include <setjmp.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "cm/torq_cm.h"
#ifdef CONFIG_TORQ_AWS_FPGA
#include "hw/misc/torq-fpga.h"
#endif

#ifdef CONFIG_TORQ_MPACT
#include "hw/misc/torq_mpact.h"
#endif

typedef struct ServerRam {
    uint8_t *data;
    size_t size;
} ServerRam;

typedef struct DirtySpan {
    size_t mapping;
    size_t address;
    size_t size;
} DirtySpan;

static const uint32_t completion_registers[] = {
    TORQ_NSS_STATUS, TORQ_NSS_START, TORQ_CPU_CONTROL,
    TORQ_CDMA_STATUS, TORQ_CDMA_NSEC_STATUS, TORQ_CDMA_COMMAND,
    0x1fe200,
    0x1fc010, 0x1fc014, 0x1fc018, 0x1fc01c,
    0x1fc020, 0x1fc024, 0x1fc028, 0x1fc02c,
};

enum {
    COMPLETION_REGISTER_COUNT = sizeof(completion_registers) /
                                sizeof(completion_registers[0]),
};

/* A launch polls the backend without sleeping for this long, then every TORQ_POLL_NS. */
#define TORQ_SPIN_NS INT64_C(2000000)
#define TORQ_POLL_NS 100000

static int64_t monotonic_ns(void)
{
    struct timespec now;

    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000000000 + now.tv_nsec;
}

typedef struct TorqServer {
    int socket_fd;
    void *model;
#ifdef CONFIG_TORQ_AWS_FPGA
    TorqFpga *fpga;
#endif
    uint8_t *xram;
    ServerRam ram[TORQ_PROTOCOL_MAX_REGIONS];
    size_t ram_count;
    TorqMapping *mappings;
    /* for each mapping, whether another mapping has some of its RAM */
    bool *aliased;
    DirtySpan *dirty;
    size_t dirty_count;
    size_t dirty_capacity;
    size_t mapping_count;
    uint64_t generation;
    bool prepared;
    bool progress;
    bool memory_error;
    bool results_pending;
    bool completion_pending;
    uint32_t visible_registers[COMPLETION_REGISTER_COUNT];
    uint32_t irq;
    /* An FPGA job that does not complete in this time fails its launch (0: no limit). */
    uint32_t job_timeout_ms;
#ifdef CONFIG_TORQ_MPACT
    sigjmp_buf css_fault_jmp;
    bool css_fault_armed;
#endif
} TorqServer;

static int cmodel_consume_start(TorqServer *server)
{
    uint32_t start;
    int status = torq_cm_read32(server->model, TORQ_NSS_START, &start);

    if (status < 0 || !(start & 1)) {
        return status;
    }
    start &= ~1U;
    return torq_cm_write32(server->model, TORQ_NSS_START, &start);
}

#ifdef CONFIG_TORQ_MPACT
static void cmodel_css_fault(void *opaque)
{
    TorqServer *server = opaque;

    if (server->css_fault_armed) {
        server->css_fault_armed = false;
        siglongjmp(server->css_fault_jmp, 1);
    }
}
#endif

static int cmodel_read_nss_status(TorqServer *server, uint32_t *value)
{
#ifdef CONFIG_TORQ_MPACT
    server->css_fault_armed = true;
    if (sigsetjmp(server->css_fault_jmp, 0) != 0) {
        if (cmodel_consume_start(server) < 0) {
            return -1;
        }
        return torq_cm_read32(server->model, TORQ_NSS_STATUS, value);
    }
#endif
    int status = torq_cm_read32(server->model, TORQ_NSS_STATUS, value);
#ifdef CONFIG_TORQ_MPACT
    server->css_fault_armed = false;
#endif
    return status;
}

static int cmodel_get_irq(TorqServer *server, uint32_t *irq)
{
#ifdef CONFIG_TORQ_MPACT
    server->css_fault_armed = true;
    if (sigsetjmp(server->css_fault_jmp, 0) != 0) {
        /*
         * CSS halted with a fault without raising MBX_IRQ_1, so we broke out of
         * _nss_run. Clear NSS.START so the C model does not re-enter _nss_run,
         * then sample the IRQ again so MBX_IRQ_2 reaches the host.
         */
        if (cmodel_consume_start(server) < 0) {
            return -1;
        }
        return torq_cm__get_irq(server->model, 0, 1, irq);
    }
#endif
    int status = torq_cm__get_irq(server->model, 0, 1, irq);
#ifdef CONFIG_TORQ_MPACT
    server->css_fault_armed = false;
#endif
    return status;
}

static int backend_read(TorqServer *server, uint32_t address, uint32_t *value)
{
#ifdef CONFIG_TORQ_AWS_FPGA
    if (server->fpga) {
        return torq_fpga_read32(server->fpga, address, value);
    }
#endif
    int status = (address == TORQ_NSS_STATUS)
        ? cmodel_read_nss_status(server, value)
        : torq_cm_read32(server->model, address, value);

    if (status >= 0 && address == TORQ_NSS_STATUS) {
        status = cmodel_consume_start(server);
    }
    return status;
}

static int backend_write(TorqServer *server, uint32_t address, uint32_t value)
{
#ifdef CONFIG_TORQ_AWS_FPGA
    if (server->fpga) {
        return torq_fpga_write32(server->fpga, address, value);
    }
#endif
    return torq_cm_write32(server->model, address, &value);
}

static int backend_reset(TorqServer *server)
{
#ifdef CONFIG_TORQ_AWS_FPGA
    if (server->fpga) {
        return torq_fpga_reset(server->fpga);
    }
#endif
    return torq_cm__reset(server->model);
}

/*
 * Each IOVA range has its own copy in xram. Copies a write of the job to the
 * other ranges that map the same RAM, so that the job reads it back through
 * any of them.
 */
static void update_aliases(TorqServer *server, size_t source, size_t address,
                           size_t size)
{
    const TorqMapping *from = &server->mappings[source];
    uint64_t start = from->offset + (address - from->iova);
    uint64_t end = start + size;

    for (size_t index = 0; index < server->mapping_count; index++) {
        const TorqMapping *to = &server->mappings[index];
        uint64_t first = start > to->offset ? start : to->offset;
        uint64_t last = end < to->offset + to->size ? end :
                                                      to->offset + to->size;

        if (index != source && to->region == from->region && first < last) {
            memcpy(server->xram + to->iova + (first - to->offset),
                   server->xram + address + (first - start), last - first);
        }
    }
}

static int local_memory(TorqServer *server, size_t address, size_t size,
                        uint8_t *data, bool writing)
{
    uint32_t permission = writing ? TORQ_MEM_WRITE : TORQ_MEM_READ;

    if (address >= TORQ_IOVA_LIMIT || size > TORQ_IOVA_LIMIT - address) {
        goto fail;
    }
    while (size) {
        size_t index;

        for (index = 0; index < server->mapping_count; index++) {
            TorqMapping *mapping = &server->mappings[index];
            if (address >= mapping->iova &&
                address - mapping->iova < mapping->size) {
                break;
            }
        }
        if (index == server->mapping_count) {
            goto fail;
        }
        TorqMapping *mapping = &server->mappings[index];
        if (!(mapping->permissions & permission)) {
            goto fail;
        }
        size_t count = mapping->size - (address - mapping->iova);
        if (count > size) {
            count = size;
        }
        if (writing) {
            DirtySpan *previous = server->dirty_count ?
                &server->dirty[server->dirty_count - 1] : NULL;
            if (previous && previous->mapping == index &&
                previous->address + previous->size == address) {
                previous->size += count;
            } else {
                if (server->dirty_count == server->dirty_capacity) {
                    size_t capacity = server->dirty_capacity ?
                        server->dirty_capacity * 2 : 64;
                    DirtySpan *spans = realloc(server->dirty,
                                               capacity * sizeof(*spans));
                    if (!spans) {
                        goto fail;
                    }
                    server->dirty = spans;
                    server->dirty_capacity = capacity;
                }
                server->dirty[server->dirty_count++] = (DirtySpan) {
                    .mapping = index,
                    .address = address,
                    .size = count,
                };
            }
            memcpy(server->xram + address, data, count);
            if (server->aliased[index]) {
                update_aliases(server, index, address, count);
            }
        } else {
            memcpy(data, server->xram + address, count);
        }
        size -= count;
        address += count;
        data += count;
    }
    return 0;

fail:
    server->memory_error = true;
    fprintf(stderr, "TORQ: invalid %s at IOVA 0x%zx, size 0x%zx\n",
            writing ? "write" : "read", address, size);
    if (!writing) {
        memset(data, 0, size);
    }
    return -EFAULT;
}

static int read_memory(void *context, uint32_t tag, size_t address,
                       size_t size, uint8_t *data)
{
    (void)tag;
    return local_memory(context, address, size, data, false);
}

static int write_memory(void *context, uint32_t tag, size_t address,
                        size_t size, uint8_t *data)
{
    (void)tag;
    return local_memory(context, address, size, data, true);
}

static int register_ram(TorqServer *server, const TorqMessage *message,
                         const void *payload, int shared_fd)
{
    const TorqRamRegion *region = payload;
    struct stat status;
    void *data;

    if (server->prepared || message->size != sizeof(*region) ||
        shared_fd < 0 || message->value != server->ram_count ||
        server->ram_count == TORQ_PROTOCOL_MAX_REGIONS ||
        fstat(shared_fd, &status) || !region->size ||
        region->fd_offset > (uint64_t)status.st_size ||
        region->size > (uint64_t)status.st_size - region->fd_offset ||
        region->fd_offset % sysconf(_SC_PAGESIZE)) {
        return -EINVAL;
    }
    data = mmap(NULL, region->size, PROT_READ | PROT_WRITE, MAP_SHARED,
                shared_fd, region->fd_offset);
    if (data == MAP_FAILED) {
        return -errno;
    }
    server->ram[server->ram_count++] = (ServerRam) {
        .data = data,
        .size = region->size,
    };
    return 0;
}

static int compare_ram_offset(const void *first, const void *second)
{
    const TorqMapping *left = *(const TorqMapping *const *)first;
    const TorqMapping *right = *(const TorqMapping *const *)second;

    if (left->region != right->region) {
        return left->region < right->region ? -1 : 1;
    }
    return (left->offset > right->offset) - (left->offset < right->offset);
}

/*
 * Returns one flag per mapping, set when another mapping has some of its RAM,
 * or NULL without memory. In RAM order, a mapping overlaps an earlier one if it
 * starts before the furthest end so far.
 */
static bool *find_aliases(const TorqMapping *mappings, size_t count)
{
    bool *aliased = calloc(count + 1, sizeof(*aliased));
    const TorqMapping **sorted = malloc((count + 1) * sizeof(*sorted));
    const TorqMapping *furthest = NULL;

    if (!aliased || !sorted) {
        free(aliased);
        free(sorted);
        return NULL;
    }
    for (size_t index = 0; index < count; index++) {
        sorted[index] = &mappings[index];
    }
    qsort(sorted, count, sizeof(*sorted), compare_ram_offset);
    for (size_t index = 0; index < count; index++) {
        const TorqMapping *current = sorted[index];
        bool same_region = furthest && furthest->region == current->region;

        if (same_region &&
            current->offset < furthest->offset + furthest->size) {
            aliased[current - mappings] = true;
            aliased[furthest - mappings] = true;
        }
        if (!same_region || current->offset + current->size >
                            furthest->offset + furthest->size) {
            furthest = current;
        }
    }
    free(sorted);
    return aliased;
}

static int prepare(TorqServer *server, const TorqMessage *message,
                    void **payload)
{
    TorqMapping *mappings = *payload;
    size_t count = message->size / sizeof(*mappings);

    if (server->completion_pending ||
        message->size % sizeof(*mappings) ||
        message->generation <= server->generation) {
        return -EINVAL;
    }
    for (size_t index = 0; index < count; index++) {
        TorqMapping *mapping = &mappings[index];
        if (mapping->region >= server->ram_count || !mapping->size ||
            mapping->iova >= TORQ_IOVA_LIMIT ||
            mapping->size > TORQ_IOVA_LIMIT - mapping->iova ||
            mapping->offset > server->ram[mapping->region].size ||
            mapping->size > server->ram[mapping->region].size -
                            mapping->offset ||
            !mapping->permissions ||
            (mapping->permissions & ~(TORQ_MEM_READ | TORQ_MEM_WRITE)) ||
            (index && mappings[index - 1].iova + mappings[index - 1].size >
                      mapping->iova)) {
            return -EINVAL;
        }
    }
    bool *aliased = find_aliases(mappings, count);
    if (!aliased) {
        return -ENOMEM;
    }
    free(server->aliased);
    server->aliased = aliased;
    free(server->mappings);
    server->mappings = mappings;
    *payload = NULL;
    server->mapping_count = count;
    server->dirty_count = 0;
    for (size_t index = 0; index < count; index++) {
        TorqMapping *mapping = &mappings[index];
        memcpy(server->xram + mapping->iova,
               server->ram[mapping->region].data + mapping->offset,
               mapping->size);
#ifdef CONFIG_TORQ_AWS_FPGA
        if (server->fpga &&
            torq_fpga_memory(server->fpga, mapping->iova, mapping->size,
                             server->xram + mapping->iova, true)) {
            return -EIO;
        }
#endif
    }
    server->generation = message->generation;
    server->prepared = true;
    server->memory_error = false;
    return 0;
}

static int publish(TorqServer *server, uint32_t irq)
{
#ifdef CONFIG_TORQ_AWS_FPGA
    if (server->fpga && server->results_pending &&
        !torq_fpga_busy(server->fpga)) {
        for (size_t index = 0; index < server->mapping_count; index++) {
            TorqMapping *mapping = &server->mappings[index];
            if ((mapping->permissions & TORQ_MEM_WRITE) &&
                torq_fpga_memory(server->fpga, mapping->iova, mapping->size,
                                 server->ram[mapping->region].data +
                                 mapping->offset, false)) {
                return -1;
            }
        }
        server->results_pending = false;
    }
#endif
    for (size_t index = 0; index < server->dirty_count; index++) {
        DirtySpan *span = &server->dirty[index];
        TorqMapping *mapping = &server->mappings[span->mapping];
        memcpy(server->ram[mapping->region].data + mapping->offset +
               span->address - mapping->iova,
               server->xram + span->address, span->size);
    }
    server->dirty_count = 0;
    server->results_pending = false;
    TorqMessage event = {
        .type = TORQ_MSG_IRQ,
        .value = irq,
        .generation = server->generation,
        .status = server->memory_error ? -EFAULT : 0,
    };
    server->irq = irq;
    return torq_message_send(server->socket_fd, &event, NULL, -1);
}

static int sample_irq(TorqServer *server, uint32_t *irq)
{
    *irq = 0;
    server->progress = false;
#ifdef CONFIG_TORQ_AWS_FPGA
    if (server->fpga) {
        if (torq_fpga_get_irq(server->fpga, irq)) {
            return -1;
        }
        server->progress = torq_fpga_busy(server->fpga);
        return 0;
    }
#endif
    uint32_t control, enabled;

    if (torq_cm_read32(server->model, TORQ_NSS_CONTROL, &control) < 0 ||
        torq_cm_read32(server->model, TORQ_HOST_IEN, &enabled) < 0 ||
        cmodel_get_irq(server, irq) < 0) {
        return -1;
    }
    if ((control & enabled & 0xff) && cmodel_consume_start(server) < 0) {
        return -1;
    }
    return 0;
}

static int advance(TorqServer *server)
{
    uint32_t irq;

    if (server->completion_pending) {
        server->progress = false;
        return 0;
    }
    if (sample_irq(server, &irq)) {
        return -1;
    }
    return server->progress ? 0 : publish(server, irq);
}

static int launch(TorqServer *server, uint32_t address, uint32_t value,
                   uint64_t *duration_ns)
{
    uint32_t irq;

    if (server->completion_pending) {
        return -EBUSY;
    }
    for (size_t index = 0; index < COMPLETION_REGISTER_COUNT; index++) {
        uint32_t reg = completion_registers[index];
        int status = backend_read(server, reg,
                                   &server->visible_registers[index]);
        if (status < 0) {
            return status;
        }
        if (reg == address) {
            server->visible_registers[index] = value;
        }
        if (address == TORQ_NSS_START && reg == TORQ_NSS_STATUS) {
            server->visible_registers[index] &= ~value;
        }
        if (address == TORQ_CDMA_COMMAND && reg == TORQ_CDMA_STATUS) {
            server->visible_registers[index] &= ~((1U << 16) | 1U);
        }
        if (address == TORQ_CDMA_COMMAND && reg == TORQ_CDMA_NSEC_STATUS) {
            server->visible_registers[index] &= ~((1U << 17) | 3U);
        }
    }
    int status = backend_write(server, address, value);
    if (status < 0) {
        return status;
    }
    server->results_pending = true;
    int64_t launched_ns = monotonic_ns();
    for (;;) {
        if (sample_irq(server, &irq)) {
            return -EIO;
        }
        if (!server->progress) {
            break;
        }
        int64_t waited_ns = monotonic_ns() - launched_ns;
#ifdef CONFIG_TORQ_AWS_FPGA
        /* A C-model job runs while it is sampled, so only FPGA jobs can hang here. */
        if (server->fpga && server->job_timeout_ms &&
            waited_ns > (int64_t)server->job_timeout_ms * 1000000) {
            return -ETIMEDOUT;
        }
#endif
        /*
         * The FPGA duration is measured when the completion is observed: poll without
         * sleeping at first, so short jobs are measured to one poll, then back off.
         */
        if (waited_ns > TORQ_SPIN_NS) {
            struct timespec delay = { .tv_nsec = TORQ_POLL_NS };

            while (nanosleep(&delay, &delay)) {
                if (errno != EINTR) {
                    return -errno;
                }
            }
        }
    }
    *duration_ns = 1000;
#ifdef CONFIG_TORQ_AWS_FPGA
    if (server->fpga) {
        *duration_ns = torq_fpga_elapsed_ns(server->fpga);
    }
#endif
    server->completion_pending = true;
    return 0;
}

static int process(TorqServer *server, TorqMessage *message, void **payload,
                    int shared_fd)
{
    uint32_t address = message->value >> 32;
    uint32_t value = message->value;
    TorqMessage reply = { .type = TORQ_MSG_REPLY, .id = message->id };

    if ((message->type != TORQ_MSG_RAM && shared_fd >= 0) ||
        (message->type != TORQ_MSG_RAM &&
         message->type != TORQ_MSG_PREPARE && message->size)) {
        return -1;
    }
    switch (message->type) {
    case TORQ_MSG_RAM:
        reply.status = register_ram(server, message, *payload, shared_fd);
        break;
    case TORQ_MSG_PREPARE:
        reply.status = prepare(server, message, payload);
        break;
    case TORQ_MSG_READ:
        if (address >= 0x200000 || (address & 3) ||
            (torq_execution_read(address) && !server->prepared)) {
            reply.status = -EINVAL;
            break;
        }
        if (server->completion_pending) {
            size_t index;

            for (index = 0; index < COMPLETION_REGISTER_COUNT; index++) {
                if (completion_registers[index] == address) {
                    reply.value = server->visible_registers[index];
                    break;
                }
            }
            if (index < COMPLETION_REGISTER_COUNT) {
                break;
            }
        }
        reply.status = backend_read(server, address, &value);
        reply.value = value;
        if (torq_execution_read(address)) {
            if (advance(server)) {
                return -1;
            }
        }
        break;
    case TORQ_MSG_WRITE:
        if (address >= 0x200000 || (address & 3) ||
            (torq_execution_write(address, value) && !server->prepared)) {
            reply.status = -EINVAL;
            break;
        }
        if (torq_execution_write(address, value)) {
            reply.status = launch(server, address, value, &reply.value);
            break;
        }
        if (server->completion_pending) {
            for (size_t index = 0; index < COMPLETION_REGISTER_COUNT; index++) {
                if (completion_registers[index] == address) {
                    reply.status = -EBUSY;
                    break;
                }
            }
            if (reply.status) {
                break;
            }
        }
        reply.status = backend_write(server, address, value);
        server->progress = server->prepared && !server->completion_pending;
        /* Lower the IRQ before the reply, else the guest re-enters its handler on a stale level. */
        if (!reply.status &&
            (address == TORQ_NSS_STATUS || address == TORQ_CSS_MBX_IRQ_2) &&
            server->prepared && advance(server)) {
            return -1;
        }
        break;
    case TORQ_MSG_COMMIT:
        if (!server->completion_pending ||
            message->generation != server->generation) {
            reply.status = -EINVAL;
            break;
        }
        server->completion_pending = false;
        if (advance(server)) {
            return -1;
        }
        break;
    case TORQ_MSG_RESET:
        reply.status = backend_reset(server);
        server->prepared = false;
        server->progress = false;
        server->memory_error = false;
        server->completion_pending = false;
        server->results_pending = false;
        server->dirty_count = 0;
        if (publish(server, 0)) {
            return -1;
        }
        break;
    case TORQ_MSG_INVALIDATE:
        if (server->completion_pending) {
            reply.status = -EBUSY;
            break;
        }
        server->prepared = false;
        server->progress = false;
        break;
    case TORQ_MSG_STOP:
        torq_message_send(server->socket_fd, &reply, NULL, -1);
        return 1;
    default:
        reply.status = -ENOTSUP;
        break;
    }
    if (server->memory_error) {
        reply.status = -EFAULT;
    }
    reply.generation = server->generation;
    return torq_message_send(server->socket_fd, &reply, NULL, -1);
}

int main(int argc, char **argv)
{
    TorqServer server = { 0 };
    TorqMessage message;
    void *payload;
    int shared_fd;
    int result = EXIT_FAILURE;
    char *end;

    const char *socket_option = NULL;
    const char *backend = "cmodel";
    const char *job_timeout_option = NULL;

    for (int index = 1; index + 1 < argc; index += 2) {
        if (!strcmp(argv[index], "--fd")) {
            socket_option = argv[index + 1];
        } else if (!strcmp(argv[index], "--backend")) {
            backend = argv[index + 1];
        } else if (!strcmp(argv[index], "--job-timeout-ms")) {
            job_timeout_option = argv[index + 1];
        } else {
            socket_option = NULL;
            break;
        }
    }
    if (!socket_option || argc % 2 != 1) {
        fprintf(stderr,
            "Usage: %s --fd SOCKET_FD [--backend cmodel|aws-fpga] [--job-timeout-ms MS]\n",
                argv[0]);
        return EXIT_FAILURE;
    }
    errno = 0;
    long socket_fd = strtol(socket_option, &end, 10);
    if (errno || end == socket_option || *end || socket_fd < 0 ||
        socket_fd > INT32_MAX) {
        return EXIT_FAILURE;
    }
    if (job_timeout_option) {
        errno = 0;
        unsigned long job_timeout_ms = strtoul(job_timeout_option, &end, 10);
        if (errno || end == job_timeout_option || *end || job_timeout_ms > UINT32_MAX) {
            fprintf(stderr, "TORQ: invalid --job-timeout-ms %s\n", job_timeout_option);
            return EXIT_FAILURE;
        }
        server.job_timeout_ms = job_timeout_ms;
    }
    server.socket_fd = socket_fd;
    signal(SIGPIPE, SIG_IGN);
    pid_t parent = getppid();
#ifdef __linux__
    if (prctl(PR_SET_PDEATHSIG, SIGTERM) || getppid() != parent) {
        return EXIT_FAILURE;
    }
#endif
    server.xram = mmap(NULL, TORQ_IOVA_LIMIT, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (server.xram == MAP_FAILED) {
        perror("TORQ XRAM allocation");
        return EXIT_FAILURE;
    }
    if (!strcmp(backend, "cmodel")) {
        server.model = torq_cm_open(server.xram, 0, TORQ_IOVA_LIMIT);
        if (!server.model ||
            torq_cm__set_ext_mem_if(server.model, &server,
                                   read_memory, write_memory) < 0) {
            goto out;
        }
#ifdef CONFIG_TORQ_MPACT
        torq_cm__set_css_cpu_code(server.model, torq_mpact_run_cpu);
        torq_mpact_set_fault_cb(cmodel_css_fault, &server);
#endif
    } else {
#ifdef CONFIG_TORQ_AWS_FPGA
        if (!strcmp(backend, "aws-fpga")) {
            server.fpga = torq_fpga_open();
        }
        if (!server.fpga) {
            fprintf(stderr, "TORQ: cannot open AWS FPGA backend\n");
            goto out;
        }
#else
        fprintf(stderr,
            "TORQ: this server was built without AWS FPGA support\n");
        goto out;
#endif
    }
    message = (TorqMessage) {
        .type = TORQ_MSG_HELLO,
        .value = TORQ_PROTOCOL_VERSION,
    };
    if (torq_message_send(server.socket_fd, &message, NULL, -1)) {
        goto out;
    }
    for (;;) {
        if (server.progress) {
            if (advance(&server)) {
                break;
            }
        }
        struct pollfd descriptor = { .fd = server.socket_fd, .events = POLLIN };
        int ready = poll(&descriptor, 1, server.progress ? 1 : 1000);
        if (getppid() != parent) {
            break;
        }
        if (ready < 0 && errno == EINTR) {
            continue;
        }
        if (!ready) {
            continue;
        }
        if (ready < 0) {
            break;
        }
        if (torq_message_receive(server.socket_fd, &message, &payload,
                                  &shared_fd)) {
            break;
        }
        int status = process(&server, &message, &payload, shared_fd);
        free(payload);
        if (shared_fd >= 0) {
            close(shared_fd);
        }
        if (status) {
            if (status > 0) {
                result = EXIT_SUCCESS;
            }
            break;
        }
    }

out:
    if (server.model) {
        torq_cm_close(server.model);
    }
#ifdef CONFIG_TORQ_AWS_FPGA
    if (server.fpga) {
        torq_fpga_close(server.fpga);
    }
#endif
    for (size_t index = 0; index < server.ram_count; index++) {
        munmap(server.ram[index].data, server.ram[index].size);
    }
    free(server.aliased);
    free(server.mappings);
    free(server.dirty);
    munmap(server.xram, TORQ_IOVA_LIMIT);
    close(server.socket_fd);
    return result;
}
