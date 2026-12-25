// SPDX-License-Identifier: GPL-2.0-only
/*
 * execmem.c - more functions for the harness's fake exec (execmem.h).
 */

#include <proto/exec.h>
#include <exec/execbase.h>

#include <stdlib.h>
#include <string.h>

#include <emu68test/kv.h>
#include <emu68test/logic.h>

#include "execmem.h"

enum ExecMemLvo : LONG
{
    LVO_ALLOCATE = -186,
    LVO_DEALLOCATE = -192,
    LVO_WAIT = -318,
    LVO_ALLOC_SIGNAL = -330,
    LVO_FREE_SIGNAL = -336,
    LVO_CACHE_PRE_DMA = -762,
    LVO_CACHE_POST_DMA = -768,
};

#define OPCODE_JMP_ABSOLUTE 0x4EF9u
#define BLOCKS_MAX 4u
#define TEST_SIGNAL 20 /* the signal bit AllocSignal() gives */
#define BLOCK_ALIGNMENT 4096u

static struct MemHeader *blocks[BLOCKS_MAX]; /* RAM a pool takes its arenas from */
static ULONG blockCount;
static LONG inUse; /* bytes taken from the arenas and not given back */
static void (*waiting)(void);
static BOOL (*reachable)(ULONG start, ULONG bytes);
static ULONG cacheStrays; /* cache operations on RAM the drive does not reach */

/**
 * is_block() - Tell a block of RAM from a pool's arena.
 * @header: the header.
 *
 * Return: TRUE for a block.
 */
static BOOL is_block(const struct MemHeader *header)
{
    for (ULONG i = 0; i < blockCount; i++)
        if (blocks[i] == header)
            return TRUE;
    return FALSE;
}

/**
 * stub_allocate() - Allocate(), by the real exec; what comes from an arena is counted.
 * @header: the block or arena.
 * @bytes: how much.
 *
 * Return: the memory, or NULL.
 */
static APTR stub_allocate(struct MemHeader *header asm("a0"), ULONG bytes asm("d0"))
{
    APTR memory = Allocate(header, bytes);

    if (memory != NULL && !is_block(header))
        inUse += (LONG)bytes;
    return memory;
}

/**
 * stub_deallocate() - Deallocate(), by the real exec.
 * @header: the block or arena.
 * @memory: the memory.
 * @bytes: how much.
 */
static void stub_deallocate(struct MemHeader *header asm("a0"), APTR memory asm("a1"), ULONG bytes asm("d0"))
{
    if (!is_block(header))
        inUse -= (LONG)bytes;
    Deallocate(header, memory, bytes);
}

/**
 * stub_wait() - Wait(): the time in which the drive works.
 * @signals: what is waited for.
 *
 * Return: @signals.
 */
static ULONG stub_wait(ULONG signals asm("d0"))
{
    waiting();
    return signals;
}

/**
 * stub_alloc_signal() - AllocSignal().
 *
 * Return: the one signal bit.
 */
static BYTE stub_alloc_signal(void)
{
    return TEST_SIGNAL;
}

/**
 * stub_free_signal() - FreeSignal().
 */
static void stub_free_signal(void)
{
}

/**
 * stub_cache_dma() - CachePreDMA() and CachePostDMA(): only what the drive reaches needs them.
 * @address: the buffer.
 * @length: its length, in and out: all of it is contiguous.
 *
 * Return: @address.
 */
static APTR stub_cache_dma(APTR address asm("a0"), const ULONG *length asm("a1"))
{
    if (!reachable((ULONG)address, *length))
        cacheStrays++;
    return address;
}

/**
 * model() - Add a function to the fake exec.
 * @lvo: its offset.
 * @code: the stub.
 */
static void model(LONG lvo, APTR code)
{
    UBYTE *slot = (UBYTE *)logic_exec() + lvo;

    *(UWORD *)slot = OPCODE_JMP_ABSOLUTE;
    memcpy(slot + sizeof(UWORD), &code, sizeof(code));
}

/**
 * execmem_install() - Add the functions.
 * @drive: called where a task would sleep.
 * @reaches: tells whether the drive reaches some RAM.
 */
void execmem_install(void (*drive)(void), BOOL (*reaches)(ULONG start, ULONG bytes))
{
    waiting = drive;
    reachable = reaches;
    model(LVO_ALLOCATE, (APTR)stub_allocate);
    model(LVO_DEALLOCATE, (APTR)stub_deallocate);
    model(LVO_WAIT, (APTR)stub_wait);
    model(LVO_ALLOC_SIGNAL, (APTR)stub_alloc_signal);
    model(LVO_FREE_SIGNAL, (APTR)stub_free_signal);
    model(LVO_CACHE_PRE_DMA, (APTR)stub_cache_dma);
    model(LVO_CACHE_POST_DMA, (APTR)stub_cache_dma);
}

/**
 * execmem_block() - Make a block of RAM for the DMA pool, page aligned.
 * @header: its header, filled in.
 * @bytes: its size, whole pages; 0 for a block that has nothing left.
 */
void execmem_block(struct MemHeader *header, ULONG bytes)
{
    memset(header, 0, sizeof(*header));
    header->mh_Attributes = MEMF_FAST | MEMF_PUBLIC;
    blocks[blockCount++] = header;
    if (bytes == 0)
        return;

    UBYTE *memory = AllocMem(bytes + BLOCK_ALIGNMENT, MEMF_PUBLIC | MEMF_CLEAR);
    if (memory == NULL)
    {
        kv_environment("no memory for a block of %lu bytes", (unsigned long)bytes);
        exit(kv_end(KV_RC_ENVIRONMENT));
    }
    struct MemChunk *chunk = (struct MemChunk *)(((ULONG)memory + BLOCK_ALIGNMENT - 1u) & ~(BLOCK_ALIGNMENT - 1u));
    chunk->mc_Next = NULL;
    chunk->mc_Bytes = bytes;
    header->mh_First = chunk;
    header->mh_Lower = chunk;
    header->mh_Upper = (UBYTE *)chunk + bytes;
    header->mh_Free = bytes;
}

/**
 * execmem_in_use() - What the driver holds of its DMA pool.
 *
 * Return: bytes.
 */
ULONG execmem_in_use(void)
{
    return (ULONG)inUse;
}

/**
 * execmem_cache_strays() - How many cache operations missed the RAM the drive reaches.
 *
 * Return: the number; on a real machine the buffer meant kept its dirty lines.
 */
ULONG execmem_cache_strays(void)
{
    return cacheStrays;
}
