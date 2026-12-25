// SPDX-License-Identifier: GPL-2.0-only
/*
 * drive.c - the drive's side of the DMA (drive.h). The section numbers are
 * those of the NVMe Base Specification 2.1.
 */

#include <string.h>

#include <nvme/nvme_ctrl.h>

#include "drive.h"

#define PAGE_BYTES ((ULONG)NVME_CTRL_PAGE_SIZE)
#define PAGE_OFFSET(address) ((ULONG)(address) & (PAGE_BYTES - 1u))
#define ENTRIES_PER_PAGE (PAGE_BYTES / (ULONG)sizeof(__le64))
#define DRIVE_QUEUES 2u            /* admin and the one I/O queue */
#define DRIVE_REGIONS_MAX 4u
#define DOORBELL_BYTES 4u          /* CAP.DSTRD is 0 */
#define IDENTIFY_BYTES 4096u
#define TIMESTAMP_BYTES 8u
#define BLOCK_SHIFT 9u             /* the namespace has blocks of 512 bytes */
#define TO_DRIVE 1u                /* bits 1:0 of an opcode: the drive reads the data */
#define FROM_DRIVE 2u              /* and here it writes them */

/* RAM the drive reaches, as 68k addresses. */
struct DriveRegion
{
    ULONG start; /* first byte */
    ULONG end;   /* one past the last */
    BOOL memory; /* there is memory; without it the addresses are only compared */
};

/* A queue pair. */
struct DriveQueue
{
    bus_addr_t sq;   /* the submission ring */
    bus_addr_t cq;   /* the completion ring */
    ULONG sqDepth;   /* its entries */
    ULONG cqDepth;   /* its entries */
    ULONG head;      /* next command to take */
    ULONG tail;      /* next completion to post */
    u16 phase;       /* the phase tag of this lap */
};

static struct
{
    UBYTE *registers;
    bus_addr_t offset; /* a bus address less the 68k address of the same byte */
    struct DriveRegion regions[DRIVE_REGIONS_MAX];
    ULONG regionCount;
    struct DriveQueue queues[DRIVE_QUEUES];
    struct DriveTransfer transfers[DRIVE_TRANSFERS_MAX];
    ULONG transferCount;
    UBYTE received[DRIVE_RECEIVED_BYTES];
    struct DriveHostMemory hostMemory;
    ULONG strays; /* addresses that lead to no RAM */
} drive;

/**
 * drive_create() - Make a drive that is not enabled yet.
 * @registers: its BAR0, DRIVE_REGISTER_BYTES of memory.
 * @offset: how much higher the bus has the 68k's RAM.
 */
void drive_create(UBYTE *registers, bus_addr_t offset)
{
    memset(&drive, 0, sizeof(drive));
    drive.registers = registers;
    drive.offset = offset;
}

/**
 * drive_reach() - Let the drive reach some RAM.
 * @start: its first byte, a 68k address.
 * @end: one past its last.
 * @memory: there is memory; FALSE for made-up addresses, which are never touched.
 */
void drive_reach(ULONG start, ULONG end, BOOL memory)
{
    if (drive.regionCount < DRIVE_REGIONS_MAX)
        drive.regions[drive.regionCount++] = (struct DriveRegion){start, end, memory};
}

/**
 * drive_pattern() - The data the drive hands out.
 * @position: the byte's place in the transfer.
 *
 * Return: the byte.
 */
UBYTE drive_pattern(ULONG position)
{
    return (UBYTE)(position * 7u + (position >> 8) + 3u);
}

/**
 * drive_transfers() - The data transfers since drive_transfers_clear().
 * @transfers: set to the first.
 *
 * Return: how many.
 */
ULONG drive_transfers(const struct DriveTransfer **transfers)
{
    *transfers = drive.transfers;
    return drive.transferCount;
}

/**
 * drive_transfers_clear() - Forget them.
 */
void drive_transfers_clear(void)
{
    drive.transferCount = 0;
    memset(drive.received, 0, sizeof(drive.received));
}

/**
 * drive_received() - The data of the last command that brought some.
 *
 * Return: its first DRIVE_RECEIVED_BYTES.
 */
const UBYTE *drive_received(void)
{
    return drive.received;
}

/**
 * drive_host_memory() - The Host Memory Buffer as the last Set Features left it.
 *
 * Return: the buffer.
 */
const struct DriveHostMemory *drive_host_memory(void)
{
    return &drive.hostMemory;
}

/**
 * drive_strays() - How many addresses led the drive to no RAM of the 68k.
 *
 * Return: the number; a real drive reads or overwrites something there.
 */
ULONG drive_strays(void)
{
    return drive.strays;
}

/**
 * find_region() - Find the region that holds some RAM.
 * @start: its first byte, a 68k address in 64 bits: a wrong bus address gives one past 4 GiB.
 * @bytes: its size.
 *
 * Return: the region, or NULL.
 */
static const struct DriveRegion *find_region(u64 start, ULONG bytes)
{
    for (ULONG i = 0; i < drive.regionCount; i++)
        if (start >= drive.regions[i].start && start + bytes <= drive.regions[i].end)
            return &drive.regions[i];
    return NULL;
}

/**
 * drive_reaches() - Tell whether the drive reaches some RAM.
 * @start: its first byte, a 68k address.
 * @bytes: its size.
 *
 * Return: TRUE when it reaches all of it.
 */
BOOL drive_reaches(ULONG start, ULONG bytes)
{
    return find_region(start, bytes) != NULL;
}

/**
 * region_of() - Find the RAM behind a bus address.
 * @address: the bus address.
 * @bytes: how much the drive wants there.
 *
 * Return: the region that holds all of it, or NULL, counted as a stray.
 */
static const struct DriveRegion *region_of(bus_addr_t address, ULONG bytes)
{
    const struct DriveRegion *region = find_region(address - drive.offset, bytes);

    if (region == NULL)
        drive.strays++;
    return region;
}

/**
 * at() - The memory behind a bus address.
 * @address: the bus address.
 * @bytes: how much the drive reads or writes there.
 *
 * Return: the 68k's pointer to it, or NULL where there is no memory.
 */
static APTR at(bus_addr_t address, ULONG bytes)
{
    const struct DriveRegion *region = region_of(address, bytes);

    if (region == NULL)
        return NULL;
    if (!region->memory)
    {
        drive.strays++; /* a structure of the driver's in the made-up RAM */
        return NULL;
    }
    return (APTR)(ULONG)(address - drive.offset);
}

/**
 * drive_register() - Read a register the driver wrote.
 * @offset: its place in BAR0.
 *
 * Return: the value.
 */
static u32 drive_register(ULONG offset)
{
    return mmio_read32((volatile UBYTE *)drive.registers + offset);
}

/**
 * drive_register64() - Read a register of 64 bits.
 * @offset: its place in BAR0.
 *
 * Return: the value.
 */
static u64 drive_register64(ULONG offset)
{
    return ((u64)drive_register(offset + (ULONG)sizeof(u32)) << 32) | drive_register(offset);
}

/**
 * drive_enable() - CC.EN: take the admin queue from AQA, ASQ and ACQ (3.1.4), forget the rest.
 */
void drive_enable(void)
{
    const u32 attributes = drive_register(NVME_REG_AQA);

    memset(drive.queues, 0, sizeof(drive.queues));
    memset(&drive.hostMemory, 0, sizeof(drive.hostMemory));
    drive.queues[0] = (struct DriveQueue){.sq = drive_register64(NVME_REG_ASQ), .cq = drive_register64(NVME_REG_ACQ),
                                          .sqDepth = (attributes & 0xfffu) + 1u,
                                          .cqDepth = ((attributes >> 16) & 0xfffu) + 1u, .phase = 1};
}

/**
 * move_data() - Move one piece of a command's data.
 * @transfer: the transfer so far; the piece is added.
 * @address: where the piece is, a bus address.
 * @bytes: its length, within one page.
 */
static void move_data(struct DriveTransfer *transfer, bus_addr_t address, ULONG bytes)
{
    const struct DriveRegion *region = region_of(address, bytes);
    const ULONG place = (ULONG)(address - drive.offset);
    const ULONG done = transfer->bytes;

    if (done == 0)
        transfer->start = place;
    if (region == NULL || place != transfer->start + done)
        transfer->broken = TRUE;
    transfer->bytes += bytes;
    if (region == NULL || !region->memory)
        return;

    UBYTE *data = (UBYTE *)place;
    if ((transfer->opcode & TO_DRIVE) != 0 && transfer->bytes <= DRIVE_RECEIVED_BYTES)
        memcpy(drive.received + done, data, bytes);
    for (ULONG i = 0; (transfer->opcode & FROM_DRIVE) != 0 && i < bytes; i++)
        data[i] = drive_pattern(done + i);
}

/**
 * move_page() - Move the data of a PRP entry after the first, which starts on its page (4.3.1).
 * @transfer: the transfer so far.
 * @address: the entry.
 * @left: what is left of the command's data.
 *
 * Return: what is left behind this page.
 */
static ULONG move_page(struct DriveTransfer *transfer, bus_addr_t address, ULONG left)
{
    const ULONG bytes = left < PAGE_BYTES ? left : PAGE_BYTES;

    if (PAGE_OFFSET(address) != 0)
        transfer->broken = TRUE;
    move_data(transfer, address, bytes);
    return left - bytes;
}

/**
 * follow_list() - Follow a PRP list (4.3.1): the last entry of a full page leads to the next page.
 * @transfer: the transfer so far.
 * @list: the list, from PRP2.
 * @left: the data the list describes.
 */
static void follow_list(struct DriveTransfer *transfer, bus_addr_t list, ULONG left)
{
    while (left > 0)
    {
        const ULONG room = ENTRIES_PER_PAGE - PAGE_OFFSET(list) / (ULONG)sizeof(__le64);
        const ULONG pages = (left + PAGE_BYTES - 1u) / PAGE_BYTES;
        const ULONG here = pages <= room ? pages : room - 1u; /* entries of data in this page */
        const __le64 *entries = at(list, (pages <= room ? here : room) * (ULONG)sizeof(__le64));

        transfer->lists++;
        if (entries == NULL)
        {
            transfer->broken = TRUE;
            return;
        }
        for (ULONG i = 0; i < here; i++)
            left = move_page(transfer, le64(entries[i]), left);
        if (left == 0)
            return;
        list = le64(entries[here]);
        if (PAGE_OFFSET(list) != 0)
            transfer->broken = TRUE;
    }
}

/**
 * transfer_data() - Move a command's data (4.1.1: what PRP1 and PRP2 mean).
 * @command: the command.
 * @bytes: its length.
 */
static void transfer_data(const struct nvme_command *command, ULONG bytes)
{
    struct DriveTransfer transfer = {.opcode = command->common.opcode};
    const bus_addr_t first = le64(command->common.dptr.prp1);
    const bus_addr_t second = le64(command->common.dptr.prp2);
    const ULONG room = PAGE_BYTES - PAGE_OFFSET(first);

    if (bytes == 0)
        return;
    move_data(&transfer, first, bytes < room ? bytes : room);
    const ULONG left = bytes < room ? 0 : bytes - room;
    if (left > PAGE_BYTES)
        follow_list(&transfer, second, left);
    else if (left > 0)
        move_page(&transfer, second, left);
    if (drive.transferCount < DRIVE_TRANSFERS_MAX)
        drive.transfers[drive.transferCount++] = transfer;
}

/**
 * take_host_memory() - Set Features, Host Memory Buffer: read the descriptor list and look at each chunk.
 * @features: the command.
 */
static void take_host_memory(const struct nvme_features *features)
{
    const u32 flags = le32(features->dword11);
    const ULONG count = le32(features->dword15);
    const bus_addr_t list = ((u64)le32(features->dword14) << 32) | le32(features->dword13);

    memset(&drive.hostMemory, 0, sizeof(drive.hostMemory));
    if ((flags & NVME_HOST_MEM_ENABLE) == 0)
        return;
    const struct nvme_host_mem_buf_desc *chunks = at(list, count * (ULONG)sizeof(*chunks));
    ULONG pages = 0;
    BOOL sound = chunks != NULL;

    for (ULONG i = 0; chunks != NULL && i < count; i++)
    {
        const bus_addr_t start = le64(chunks[i].addr);
        const ULONG size = le32(chunks[i].size);

        if (PAGE_OFFSET(start) != 0 || at(start, size * PAGE_BYTES) == NULL)
            sound = FALSE;
        pages += size;
    }
    drive.hostMemory = (struct DriveHostMemory){
        .enabled = TRUE, .returned = (flags & NVME_HOST_MEM_RETURN) != 0,
        .sound = sound && pages == le32(features->dword12), .chunks = count, .pages = pages,
        .list = (ULONG)(list - drive.offset)};
}

/**
 * set_features() - Set Features: its data, if the feature has some.
 * @command: the command.
 */
static void set_features(const struct nvme_command *command)
{
    switch (le32(command->features.fid))
    {
    case NVME_FEAT_HOST_MEM_BUF:
        take_host_memory(&command->features);
        break;
    case NVME_FEAT_TIMESTAMP:
        transfer_data(command, TIMESTAMP_BYTES);
        break;
    case NVME_FEAT_HOST_BEHAVIOR:
        transfer_data(command, sizeof(struct nvme_feat_host_behavior));
        break;
    default:
        break;
    }
}

/**
 * admin_command() - Do an admin command.
 * @command: the command.
 */
static void admin_command(const struct nvme_command *command)
{
    struct DriveQueue *queue = &drive.queues[1];

    switch (command->common.opcode)
    {
    case nvme_admin_create_cq:
        *queue = (struct DriveQueue){.cq = le64(command->create_cq.prp1),
                                     .cqDepth = le16(command->create_cq.qsize) + 1u, .phase = 1};
        break;
    case nvme_admin_create_sq:
        queue->sq = le64(command->create_sq.prp1);
        queue->sqDepth = le16(command->create_sq.qsize) + 1u;
        break;
    case nvme_admin_set_features:
        set_features(command);
        break;
    case nvme_admin_identify:
        transfer_data(command, IDENTIFY_BYTES);
        break;
    case nvme_admin_get_log_page:
        transfer_data(command, (((ULONG)le16(command->get_log_page.numdu) << 16) +
                                le16(command->get_log_page.numdl) + 1u) * (ULONG)sizeof(u32));
        break;
    default:
        break;
    }
}

/**
 * io_command() - Do an I/O command.
 * @command: the command.
 */
static void io_command(const struct nvme_command *command)
{
    switch (command->common.opcode)
    {
    case nvme_cmd_read:
    case nvme_cmd_write:
        transfer_data(command, ((ULONG)le16(command->rw.length) + 1u) << BLOCK_SHIFT);
        break;
    case nvme_cmd_dsm:
        transfer_data(command, (le32(command->dsm.nr) + 1u) * (ULONG)sizeof(struct nvme_dsm_range));
        break;
    default:
        break;
    }
}

/**
 * complete() - Post a command's completion, successful.
 * @queue: its queue pair.
 * @command: the command.
 */
static void complete(struct DriveQueue *queue, const struct nvme_command *command)
{
    struct nvme_completion *entry = at(queue->cq + queue->tail * sizeof(*entry), sizeof(*entry));

    if (entry == NULL)
        return;
    memset(entry, 0, sizeof(*entry));
    entry->command_id = command->common.command_id;
    entry->status = le16(queue->phase);
    if (++queue->tail == queue->cqDepth)
    {
        queue->tail = 0;
        queue->phase ^= 1u;
    }
}

/**
 * drive_run() - Do every command whose doorbell was rung.
 *
 * Return: TRUE when there was one.
 */
BOOL drive_run(void)
{
    BOOL worked = FALSE;

    for (ULONG id = 0; id < DRIVE_QUEUES; id++)
    {
        struct DriveQueue *queue = &drive.queues[id];
        const u32 bell = drive_register(NVME_REG_DBS + 2u * id * DOORBELL_BYTES);

        while (queue->sqDepth != 0 && queue->head != bell)
        {
            const struct nvme_command *slot = at(queue->sq + queue->head * sizeof(*slot), sizeof(*slot));

            if (slot == NULL)
                return worked; /* the ring is not where the drive was told */
            const struct nvme_command command = *slot;
            queue->head = (queue->head + 1u) % queue->sqDepth;
            if (id == 0)
                admin_command(&command);
            else
                io_command(&command);
            complete(queue, &command);
            worked = TRUE;
        }
    }
    return worked;
}
