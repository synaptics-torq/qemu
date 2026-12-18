// Copyright 2026 Synaptics Inc.
//
// Licensed under the Apache License v2.0
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0


#ifndef HW_MISC_TORQ_MPACT_H
#define HW_MISC_TORQ_MPACT_H

#ifdef __cplusplus
extern "C" {
#endif

/*
 * CSS entry point executed by the MPACT (CoralNPU) RISC-V simulator.
 *
 * Registered with the C model via torq_cm__set_css_cpu_code(). When the model
 * wants to run the CSS software it invokes this function, which boots the CSS
 * firmware on a real MPACT core and routes the core's memory / register
 * accesses through the behavioral C model.
 *
 * @cpu is the C model's CSS CPU instance (opaque; the css_cpu_t struct).
 *
 * Only available when QEMU is built with MPACT CSS simulation support
 * (--with-torq-mpact-sim-lib / --with-torq-mpact-sim-incdir).
 */
void torq_mpact_run_cpu(void *cpu);

/*
 * Callback invoked when CSS software halts with a fault (MBX_DAT_0 !=
 * 0xFFFFFFFF). The server uses this to stop the enclosing C-model NSS job
 * instead of letting NSS wait forever for MBX_IRQ_1.
 */
typedef void (*torq_mpact_fault_cb)(void *opaque);
void torq_mpact_set_fault_cb(torq_mpact_fault_cb cb, void *opaque);

#ifdef __cplusplus
}
#endif

#endif /* HW_MISC_TORQ_MPACT_H */
