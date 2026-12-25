// SPDX-License-Identifier: GPL-2.0-only
/*
 * dma.c - LogicDma: every address the drive gets. The driver's own queues,
 * I/O, admin, Host Memory Buffer and passthrough code runs against the drive
 * of drive.c, which finds everything from the bus addresses alone.
 *
 * Steps:
 *   start=<high>,<low>                 a drive that sees RAM this much higher; both queue pairs made
 *   read|write=<place>,<offset>,<bytes>  one request, the buffer <offset> bytes into the place
 *   trim=<ranges>                      a Dataset Management command
 *   identify=<offset>                  an Identify into the RAM buffer
 *   timestamp                          the drive's clock set
 *   passthrough=<place>,<offset>,<bytes>  a Get Log Page of an application
 *   passthrough_none                   an Identify of an application without a buffer
 *   hostmem=<preferred>,<minimum>      the Host Memory Buffer set up, sizes in pages
 *   hostmem_free                       taken back
 *   reset                              the controller reset: new queues, the I/O pair made by callbacks
 *
 * The places: ram, which the drive reaches; far, addresses it reaches with no
 * memory behind them, for transfers larger than the program's RAM; slow, which
 * it does not reach, so the driver copies through a buffer of its own.
 */

#define __NOLIBBASE__
#define EXEC_BASE_NAME SysBase /* a local, the fake exec */
#include <proto/exec.h>

#include <exec/errors.h>
#include <devices/newstyle.h>
#include <devices/nvme.h>

#include <string.h>

#include <nvme/nvme_ctrl.h>
#include <nvme/nvme_admin.h>
#include <nvme/nvme_completion.h>
#include <nvme/nvme_hmb.h>
#include <nvme/nvme_io.h>
#include <nvme/nvme_passthru.h>
#include <nvme/nvme_probe.h>
#include <nvme/nvme_queue.h>
#include <nvme/kcompat.h>
#include <device.h>

#include <emu68test/kv.h>
#include <emu68test/logic.h>

#include "drive.h"

#define PAGE_BYTES ((ULONG)NVME_CTRL_PAGE_SIZE)
#define POOL_BYTES (2560u * 1024u)     /* the RAM the DMA pool takes from */
#define BUFFER_BYTES DRIVE_RECEIVED_BYTES /* the ram and the slow place */
#define FAR_START 0x50000000u          /* the far place */
#define FAR_BYTES 0x04000000u
#define BLOCK_BYTES 512u
#define BLOCK_SHIFT 9u
#define NAMESPACE_BLOCKS 0x100000u
#define TEST_TIME_MS 0x123456789ABull  /* the Amiga's clock */
#define LOG_PAGE_ERRORS 1u
#define META_PUDDLE 16384u
#define HOST_MEM_DESCRIPTORS 8u

/* A place for buffers. */
struct Place
{
    const char *name; /* in the steps */
    UBYTE *start;     /* its first byte, on a page */
    BOOL reachable;   /* by the drive */
    BOOL memory;      /* there is memory */
};

static struct
{
    struct NVMeDevice device;
    struct NVMeController ctrl;
    struct NVMeUnit unit;
    struct IOStdReq io;
    struct MemHeader pool; /* the DMA pool's RAM */
    struct MemHeader none; /* of the places: nothing left for the pool */
    struct Place places[3];
    u32 time;              /* the clock's counter; it stands still */
    bus_addr_t offset;     /* bus address less 68k address */
    LONG error;            /* of the last step */
    BOOL replied;          /* the request came back */
    BOOL data;             /* the data arrived whole */
    UBYTE *expected;       /* where the step's transfer starts; NULL: in the pool */
    BOOL reset;            /* the reset finished well */
} test;

static UBYTE registers[DRIVE_REGISTER_BYTES] __attribute__((aligned(4)));

/* ---- What the driver calls and the test answers ---- */

/**
 * nvme_reply() - The request is done.
 * @device: the device.
 * @io: the request.
 */
void nvme_reply(struct NVMeDevice *device, struct IOStdReq *io)
{
    (void)device;
    test.replied = io == &test.io;
}

/**
 * nvme_reset_finish() - The reset is done.
 * @ctrl: the controller.
 * @ok: it went well.
 */
void nvme_reset_finish(struct NVMeController *ctrl, BOOL ok)
{
    (void)ctrl;
    test.reset = ok;
}

/**
 * nvme_unix_time_ms() - The Amiga's clock.
 * @SysBase: exec.
 *
 * Return: the test's time.
 */
s64 nvme_unix_time_ms(struct ExecBase *SysBase)
{
    (void)SysBase;
    return (s64)TEST_TIME_MS;
}

/**
 * work() - Let the drive and the completions run until both are idle.
 */
static void work(void)
{
    while (drive_run())
        nvme_process_completions(&test.ctrl);
}

/* ---- Buffers ---- */

/**
 * make_place() - Allocate a place.
 * @place: filled in.
 * @name: its name.
 * @reachable: by the drive.
 */
static void make_place(struct Place *place, const char *name, BOOL reachable)
{
    struct ExecBase *SysBase = logic_exec();
    const ULONG memory = (ULONG)AllocMem(BUFFER_BYTES + PAGE_BYTES, MEMF_PUBLIC | MEMF_CLEAR);

    *place = (struct Place){name, (UBYTE *)((memory + PAGE_BYTES - 1u) & ~(PAGE_BYTES - 1u)), reachable, TRUE};
}

/**
 * find_buffer() - Read "<place>,<offset>,<bytes>".
 * @operands: the text, or NULL.
 * @numbers: set to the offset and the size.
 *
 * Return: the place, or NULL.
 */
static const struct Place *find_buffer(const char *operands, ULONG numbers[2])
{
    for (ULONG i = 0; operands != NULL && i < LOGIC_COUNT_OF(test.places); i++)
    {
        const struct Place *place = &test.places[i];
        const ULONG length = strlen(place->name);

        if (strncmp(operands, place->name, length) != 0 || operands[length] != ',' ||
            !logic_numbers(operands + length + 1u, numbers, 2))
            continue;
        const ULONG room = place->memory ? BUFFER_BYTES : FAR_BYTES;
        return numbers[0] <= room && numbers[1] <= room - numbers[0] ? place : NULL;
    }
    return NULL;
}

/**
 * fill() - Fill a buffer with the pattern of drive.c.
 * @buffer: the buffer.
 * @bytes: its size.
 * @flip: XORed into each byte: 0 for the pattern, else something that is not it.
 */
static void fill(UBYTE *buffer, ULONG bytes, UBYTE flip)
{
    for (ULONG i = 0; i < bytes; i++)
        buffer[i] = drive_pattern(i) ^ flip;
}

/**
 * is_pattern() - Look for the pattern.
 * @buffer: the buffer.
 * @bytes: its size.
 *
 * Return: TRUE when all of it is there.
 */
static BOOL is_pattern(const UBYTE *buffer, ULONG bytes)
{
    for (ULONG i = 0; i < bytes; i++)
        if (buffer[i] != drive_pattern(i))
            return FALSE;
    return TRUE;
}

/**
 * arrived() - Look whether a request's data came through whole.
 * @place: where the buffer is.
 * @buffer: the buffer.
 * @bytes: its size.
 * @write: the data went to the drive.
 *
 * Return: TRUE if so, or where there is no memory to look at.
 */
static BOOL arrived(const struct Place *place, const UBYTE *buffer, ULONG bytes, BOOL write)
{
    if (!place->memory)
        return TRUE;
    return is_pattern(write ? drive_received() : buffer, bytes);
}

/**
 * begin() - Forget the last step.
 * @expected: where this step's transfer starts, or NULL for a buffer in the pool.
 */
static void begin(UBYTE *expected)
{
    drive_transfers_clear();
    test.error = 0;
    test.replied = FALSE;
    test.data = TRUE;
    test.expected = expected;
}

/* ---- Steps ---- */

/**
 * make_controller() - The controller as nvme_probe_controller() has it when the queues are made.
 */
static void make_controller(void)
{
    struct NVMeController *ctrl = &test.ctrl;
    struct ExecBase *SysBase = logic_exec();

    ctrl->device = &test.device;
    ctrl->sysBase = SysBase;
    ctrl->clock.count = (const volatile __le32 *)&test.time;
    ctrl->bar0 = registers;
    ctrl->dma_offset = test.offset;
    ctrl->state = NVME_CTRL_LIVE;
    ctrl->max_transfer_bytes = NVME_MAX_TRANSFER_BYTES;
    ctrl->sqsize = NVME_IO_QUEUE_SIZE - 1u;
    ctrl->oncs = NVME_CTRL_ONCS_TIMESTAMP;
    ctrl->hmmaxd = HOST_MEM_DESCRIPTORS;
    NewMinList(&ctrl->io_pending);
    NewMinList(&ctrl->ctx_stalled);
    NewMinList(&ctrl->retry_list);
    ctrl->dma_ctx.sysBase = SysBase;
    ctrl->dma_ctx.regions[ctrl->dma_ctx.count++] =
        (struct dma_mem_region){(ULONG)test.pool.mh_Lower, (ULONG)test.pool.mh_Upper, &test.pool};
    drive_reach((ULONG)test.pool.mh_Lower, (ULONG)test.pool.mh_Upper, TRUE);
    for (ULONG i = 0; i < LOGIC_COUNT_OF(test.places); i++)
    {
        const struct Place *place = &test.places[i];
        const ULONG start = (ULONG)place->start;
        const ULONG end = start + (place->memory ? BUFFER_BYTES : FAR_BYTES);

        if (!place->reachable)
            continue;
        ctrl->dma_ctx.regions[ctrl->dma_ctx.count++] = (struct dma_mem_region){start, end, &test.none};
        drive_reach(start, end, place->memory);
    }
    ctrl->metaPool = CreatePool(MEMF_PUBLIC | MEMF_CLEAR, META_PUDDLE, META_PUDDLE);
    ctrl->dmaPool = dma_pool_create(&ctrl->dma_ctx);
    slab_cache_init(&ctrl->req_slab, SysBase, ctrl->metaPool, NULL, sizeof(struct nvme_request), 0, 64);
    slab_cache_init(&ctrl->ctx_slab, SysBase, ctrl->metaPool, NULL, sizeof(struct nvme_io_context), 0, 16);
    slab_cache_init(&ctrl->prp_large_slab, SysBase, ctrl->metaPool, ctrl->dmaPool, PAGE_BYTES, PAGE_BYTES, 16);
    slab_cache_init(&ctrl->prp_small_slab, SysBase, ctrl->metaPool, ctrl->dmaPool, NVME_SMALL_POOL_SIZE,
                    NVME_SMALL_POOL_SIZE, 64);
    test.unit = (struct NVMeUnit){.ctrl = ctrl, .sysBase = SysBase, .device = &test.device, .nsid = 1,
                                  .blockSize = BLOCK_BYTES, .blockShift = BLOCK_SHIFT,
                                  .logicalSectors = NAMESPACE_BLOCKS};
}

/**
 * step_start() - Make the drive, the controller and its queues.
 * @context: unused.
 * @prefix: unused.
 * @operands: the DMA offset's halves.
 *
 * Return: FALSE for operands it does not understand.
 */
static BOOL step_start(void *context, const char *prefix, const char *operands)
{
    ULONG halves[2];

    (void)context;
    (void)prefix;
    if (test.ctrl.bar0 != NULL || !logic_numbers(operands, halves, LOGIC_COUNT_OF(halves)))
        return FALSE;
    test.offset = ((bus_addr_t)halves[0] << 32) | halves[1];
    logic_dma_exec(&(struct LogicDevice){work, drive_reaches});
    logic_ram_block(&test.pool, POOL_BYTES);
    logic_ram_block(&test.none, 0);
    make_place(&test.places[0], "ram", TRUE);
    test.places[1] = (struct Place){"far", (UBYTE *)FAR_START, TRUE, FALSE};
    make_place(&test.places[2], "slow", FALSE);
    drive_create(registers, test.offset);
    make_controller();
    begin(NULL);
    test.error = nvme_setup_admin_queue(&test.ctrl);
    drive_enable();
    if (test.error == 0)
        test.error = nvme_setup_io_queue(&test.ctrl);
    return TRUE;
}

/**
 * transfer() - One read or write request.
 * @operands: the buffer.
 * @opcode: the command.
 *
 * Return: FALSE for operands it does not understand.
 */
static BOOL transfer(const char *operands, u8 opcode)
{
    ULONG numbers[2];
    const struct Place *place = find_buffer(operands, numbers);
    const BOOL write = opcode == nvme_cmd_write;

    if (place == NULL)
        return FALSE;
    UBYTE *buffer = place->start + numbers[0];
    const ULONG bytes = numbers[1];

    begin(place->reachable ? buffer : NULL);
    if (place->memory)
        fill(buffer, bytes, write ? 0 : 0xff);
    memset(&test.io, 0, sizeof(test.io));
    test.io.io_Command = write ? CMD_WRITE : CMD_READ;
    test.io.io_Length = bytes;
    const BYTE started = nvme_io_submit_rw(&test.unit, &test.io, 0, bytes >> BLOCK_SHIFT, opcode, buffer);
    work();
    test.error = started == NVME_IO_ASYNC ? test.io.io_Error : started;
    test.data = arrived(place, buffer, bytes, write);
    return TRUE;
}

/**
 * step_read() - One read request.
 * @context: unused.
 * @prefix: unused.
 * @operands: the buffer.
 *
 * Return: FALSE for operands it does not understand.
 */
static BOOL step_read(void *context, const char *prefix, const char *operands)
{
    (void)context;
    (void)prefix;
    return transfer(operands, nvme_cmd_read);
}

/**
 * step_write() - One write request.
 * @context: unused.
 * @prefix: unused.
 * @operands: the buffer.
 *
 * Return: FALSE for operands it does not understand.
 */
static BOOL step_write(void *context, const char *prefix, const char *operands)
{
    (void)context;
    (void)prefix;
    return transfer(operands, nvme_cmd_write);
}

/**
 * step_trim() - A Dataset Management command, its ranges as TD_TRIM's code makes them.
 * @context: unused.
 * @prefix: unused.
 * @operands: how many ranges.
 *
 * Return: FALSE for operands it does not understand.
 */
static BOOL step_trim(void *context, const char *prefix, const char *operands)
{
    ULONG count;

    (void)context;
    (void)prefix;
    if (!logic_numbers(operands, &count, 1) || count > NVME_DSM_MAX_RANGES)
        return FALSE;
    struct nvme_dsm_range *ranges = dma_zalloc(test.ctrl.dmaPool, PAGE_BYTES, sizeof(*ranges) * NVME_DSM_MAX_RANGES);

    if (ranges == NULL)
        return FALSE;
    begin(NULL);
    fill((UBYTE *)ranges, count * sizeof(*ranges), 0);
    memset(&test.io, 0, sizeof(test.io));
    const BYTE started = nvme_io_submit_dsm(&test.unit, &test.io, ranges, (u16)count);
    work();
    test.error = started == NVME_IO_ASYNC ? test.io.io_Error : started;
    test.data = is_pattern(drive_received(), count * sizeof(*ranges));
    return TRUE;
}

/**
 * step_identify() - An admin command of the driver's with a page of data.
 * @context: unused.
 * @prefix: unused.
 * @operands: where in the RAM buffer it goes.
 *
 * Return: FALSE for operands it does not understand.
 */
static BOOL step_identify(void *context, const char *prefix, const char *operands)
{
    ULONG offset;
    struct nvme_command command = {.identify = {.opcode = nvme_admin_identify}};

    (void)context;
    (void)prefix;
    if (!logic_numbers(operands, &offset, 1) || offset > PAGE_BYTES)
        return FALSE;
    UBYTE *buffer = test.places[0].start + offset;

    begin(buffer);
    test.error = nvme_submit_sync_cmd(&test.ctrl, &command, NULL, buffer, PAGE_BYTES);
    test.data = is_pattern(buffer, PAGE_BYTES);
    return TRUE;
}

/**
 * step_timestamp() - Set the drive's clock.
 * @context: unused.
 * @prefix: unused.
 * @operands: none.
 *
 * Return: FALSE when there are operands.
 */
static BOOL step_timestamp(void *context, const char *prefix, const char *operands)
{
    const __le64 expected = le64(TEST_TIME_MS);

    (void)context;
    (void)prefix;
    begin(NULL);
    test.error = nvme_configure_timestamp(&test.ctrl);
    test.data = memcmp(drive_received(), &expected, sizeof(expected)) == 0;
    return operands == NULL;
}

/**
 * passthrough() - Send an application's admin command.
 * @command: the command.
 */
static void passthrough(struct NVMePassthruCmd *command)
{
    memset(&test.io, 0, sizeof(test.io));
    test.io.io_Command = NSCMD_NVME_ADMIN_PASS;
    test.io.io_Data = command;
    logic_calls_clear();
    nvme_passthru_process(&test.ctrl, &test.io);

    const struct LogicCall *calls;
    const ULONG count = logic_calls(&calls);
    for (ULONG i = 0; i < count; i++)
        if (calls[i].kind == LOGIC_REPLYMSG && calls[i].target == &test.io)
            test.replied = TRUE;
    test.error = test.io.io_Error;
}

/**
 * step_passthrough() - A Get Log Page into an application's buffer.
 * @context: unused.
 * @prefix: unused.
 * @operands: the buffer.
 *
 * Return: FALSE for operands it does not understand.
 */
static BOOL step_passthrough(void *context, const char *prefix, const char *operands)
{
    ULONG numbers[2];
    const struct Place *place = find_buffer(operands, numbers);

    (void)context;
    (void)prefix;
    if (place == NULL || !place->memory || numbers[1] < sizeof(ULONG))
        return FALSE;
    UBYTE *buffer = place->start + numbers[0];
    const ULONG words = numbers[1] / sizeof(ULONG) - 1u; /* 0's based */
    struct NVMePassthruCmd command = {.pt_Opcode = nvme_admin_get_log_page, .pt_Addr = buffer,
                                      .pt_DataLen = numbers[1], .pt_Cdw10 = LOG_PAGE_ERRORS | (words << 16),
                                      .pt_Cdw11 = words >> 16};

    begin(place->reachable ? buffer : NULL);
    fill(buffer, numbers[1], 0xff);
    passthrough(&command);
    test.data = is_pattern(buffer, numbers[1]);
    return TRUE;
}

/**
 * step_passthrough_none() - An Identify without a buffer.
 * @context: unused.
 * @prefix: unused.
 * @operands: none.
 *
 * Return: FALSE when there are operands.
 */
static BOOL step_passthrough_none(void *context, const char *prefix, const char *operands)
{
    struct NVMePassthruCmd command = {.pt_Opcode = nvme_admin_identify};

    (void)context;
    (void)prefix;
    begin(NULL);
    passthrough(&command);
    return operands == NULL;
}

/**
 * step_hostmem() - Give the drive a Host Memory Buffer.
 * @context: unused.
 * @prefix: unused.
 * @operands: the preferred and the smallest size, in pages.
 *
 * Return: FALSE for operands it does not understand.
 */
static BOOL step_hostmem(void *context, const char *prefix, const char *operands)
{
    ULONG sizes[2];

    (void)context;
    (void)prefix;
    if (!logic_numbers(operands, sizes, LOGIC_COUNT_OF(sizes)))
        return FALSE;
    begin(NULL);
    test.ctrl.hmpre = sizes[0];
    test.ctrl.hmmin = sizes[1];
    nvme_setup_host_mem(&test.ctrl);
    return TRUE;
}

/**
 * step_hostmem_free() - Take the Host Memory Buffer back.
 * @context: unused.
 * @prefix: unused.
 * @operands: none.
 *
 * Return: FALSE when there are operands.
 */
static BOOL step_hostmem_free(void *context, const char *prefix, const char *operands)
{
    (void)context;
    (void)prefix;
    begin(NULL);
    nvme_disable_host_mem(&test.ctrl);
    nvme_free_host_mem(&test.ctrl);
    return operands == NULL;
}

/**
 * step_reset() - Reset the controller: its queues go and are made again, as nvme_reset_controller() does it.
 * @context: unused.
 * @prefix: unused.
 * @operands: none.
 *
 * Return: FALSE when there are operands.
 */
static BOOL step_reset(void *context, const char *prefix, const char *operands)
{
    (void)context;
    (void)prefix;
    begin(NULL);
    test.reset = FALSE;
    nvme_teardown_queue(&test.ctrl.io_q);
    nvme_teardown_queue(&test.ctrl.admin_q);
    memset(registers, 0, sizeof(registers));
    test.error = nvme_setup_admin_queue(&test.ctrl);
    drive_enable();
    nvme_reset_rebuild_io_async(&test.ctrl);
    work();
    nvme_restore_host_mem(&test.ctrl);
    if (!test.reset)
        test.error = -1;
    return operands == NULL;
}

/* ---- State ---- */

/**
 * print_transfers() - Print the step's data transfers.
 * @prefix: the step's prefix.
 */
static void print_transfers(const char *prefix)
{
    const struct DriveTransfer *transfers;
    const ULONG count = drive_transfers(&transfers);
    const struct DriveTransfer none = {0};
    const struct DriveTransfer *first = count > 0 ? &transfers[0] : &none;
    const char *place = "elsewhere";

    if (count == 0)
        place = "none";
    else if (test.expected != NULL && first->start == (ULONG)test.expected)
        place = "buffer";
    else if (first->start >= (ULONG)test.pool.mh_Lower && first->start < (ULONG)test.pool.mh_Upper)
        place = "pool";
    logic_print_number(prefix, ".transfers", count);
    logic_print_text(prefix, ".place", place);
    logic_print_number(prefix, ".bytes", first->bytes);
    logic_print_number(prefix, ".lists", first->lists);
    logic_print_flag(prefix, ".broken", first->broken);
}

/**
 * print_state() - Print what the drive saw and what the driver holds.
 * @context: unused.
 * @prefix: the step's prefix.
 */
static void print_state(const void *context, const char *prefix)
{
    const struct DriveHostMemory *memory = drive_host_memory();
    char key[LOGIC_KEY_TEXT];

    (void)context;
    logic_key(key, prefix, ".error");
    kv_num(key, test.error);
    logic_print_flag(prefix, ".replied", test.replied);
    logic_print_flag(prefix, ".data", test.data);
    print_transfers(prefix);
    logic_print_number(prefix, ".strays", drive_strays());
    logic_print_number(prefix, ".cache_strays", logic_cache_strays());
    logic_print_number(prefix, ".held", logic_dma_held());
    logic_print_flag(prefix, ".hostmem", memory->enabled);
    logic_print_flag(prefix, ".hostmem_sound", memory->sound);
    logic_print_flag(prefix, ".hostmem_returned", memory->returned);
    logic_print_number(prefix, ".hostmem_chunks", memory->chunks);
    logic_print_number(prefix, ".hostmem_pages", memory->pages);
}

static const struct LogicStep steps[] = {
    {"start", step_start},
    {"read", step_read},
    {"write", step_write},
    {"trim", step_trim},
    {"identify", step_identify},
    {"timestamp", step_timestamp},
    {"passthrough", step_passthrough},
    {"passthrough_none", step_passthrough_none},
    {"hostmem", step_hostmem},
    {"hostmem_free", step_hostmem_free},
    {"reset", step_reset},
};

/**
 * main() - Run the steps of the command line.
 * @argc: its words.
 * @argv: the program's name, then the steps.
 *
 * Return: the harness's code.
 */
int main(int argc, char **argv)
{
    static const struct LogicProgram program = {"dma", steps, LOGIC_COUNT_OF(steps), print_state};

    return logic_main(&program, NULL, argc, argv);
}
