/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * execmem.h - what LogicDma adds to the harness's fake exec: Allocate() and
 * Deallocate(), which emu68-common's DMA pools are made of, the signals a task
 * waits for the drive with, and a look at the address of each cache operation.
 */
#ifndef NVME_LOGIC_EXECMEM_H
#define NVME_LOGIC_EXECMEM_H

#include <exec/types.h>
#include <exec/memory.h>

void execmem_install(void (*drive)(void), BOOL (*reaches)(ULONG start, ULONG bytes));
void execmem_block(struct MemHeader *header, ULONG bytes);
ULONG execmem_in_use(void);
ULONG execmem_cache_strays(void);

#endif /* NVME_LOGIC_EXECMEM_H */
