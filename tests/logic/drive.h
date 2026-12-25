/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * drive.h - a model of an NVMe drive's side of the DMA (tests/README.md).
 *
 * It has what a drive has: the registers, and the bus. It takes the commands
 * from the submission rings, follows their addresses as the NVMe Base
 * Specification 2.1 says, moves the data and posts the completions. It knows
 * the offset between the bus and the 68k from the program that makes it, never
 * from the driver, so an address the driver gets wrong leads it astray.
 */
#ifndef NVME_LOGIC_DRIVE_H
#define NVME_LOGIC_DRIVE_H

#include <types.h>

#define DRIVE_REGISTER_BYTES 0x2000u /* BAR0: the registers and the doorbells of two queues */
#define DRIVE_TRANSFERS_MAX 64u      /* data transfers remembered */
#define DRIVE_RECEIVED_BYTES 0x30000u /* data kept of the last transfer to the drive */

/* One command's data, as the drive found it. */
struct DriveTransfer
{
    ULONG start;  /* the 68k address of its first byte */
    ULONG bytes;  /* how much lies there in one piece */
    ULONG lists;  /* PRP list pages followed */
    u8 opcode;    /* the command */
    BOOL broken;  /* an entry off its page, or the pieces do not follow each other */
};

/* The Host Memory Buffer the drive was given. */
struct DriveHostMemory
{
    BOOL enabled;  /* the drive may use it */
    BOOL returned; /* Memory Return was set: the same buffer as before */
    BOOL sound;    /* every chunk is whole pages in reach, and they add up to the size named */
    ULONG chunks;  /* descriptors */
    ULONG pages;   /* its size */
    ULONG list;    /* the 68k address of the descriptor list */
};

void drive_create(UBYTE *registers, bus_addr_t offset);
void drive_reach(ULONG start, ULONG end, BOOL memory);
BOOL drive_reaches(ULONG start, ULONG bytes);
void drive_enable(void);
BOOL drive_run(void);
UBYTE drive_pattern(ULONG position);

ULONG drive_transfers(const struct DriveTransfer **transfers);
void drive_transfers_clear(void);
const UBYTE *drive_received(void);
const struct DriveHostMemory *drive_host_memory(void);
ULONG drive_strays(void);

#endif /* NVME_LOGIC_DRIVE_H */
