// SPDX-License-Identifier: GPL-2.0-only
/*
 * start.c - LogicStart: what a controller's start asks of pcie.library
 * (hw_init() of nvme_probe.c), against a fake of that library.
 *
 * Steps, each a start of its own, the controller's old state left over:
 *   start=<high>,<low>   a board with this DMA offset, whose window holds all RAM
 *   start_window=<start>,<end>
 *                        a board that reaches this RAM alone, WINDOW_OFFSET higher
 *   start_no_window=<high>,<low>
 *                        a pcie.library that knows PRM_DMAOffset and not PRM_DMAWindow
 *   start_old            a pcie.library that does not know either
 *   start_unmapped       a board without BAR0
 *   start_owned          a board another driver has
 *   start_gone           a board that no longer answers
 *   stop                 give the board back
 *
 * The first argument is tree=<file>, a CM4's; Exec's list has the two blocks of
 * Fast RAM such a CM4 has, with no memory behind them.
 */

#include <nvme.device/src/nvme/nvme_probe.c>

#include <exec/execbase.h>
#include <exec/memory.h>

#include <emu68test/kv.h>
#include <emu68test/logic.h>

#define TEST_BAR0 0x1000u
#define PCIE_SLOTS 60u    /* more functions than pcie.library has */
#define RAM_BLOCKS 2u
#define WINDOW_OFFSET 0x40000000u /* the DMA offset of start_window= */
#define GONE_ID 0xFFFFu   /* what config space reads as without a device */

enum PcieLvo : LONG
{
    LVO_PCI_SET_MASTER = -0x90,
    LVO_GET_BOARD_ATTRS = -0xd2,
    LVO_SET_BOARD_ATTRS = -0xd8,
};

/* The board, the library's side of it, and what the start did. */
static struct
{
    struct NVMeDevice device;
    struct NVMeController ctrl;
    struct pci_dev board;
    bus_addr_t offset; /* what the library answers */
    ULONG window[2];   /* the same, PRM_DMAWindow */
    BOOL knowsOffset;  /* it knows PRM_DMAOffset */
    BOOL knowsWindow;  /* it knows PRM_DMAWindow */
    BOOL taken;        /* another driver owns the board */
    ULONG owner;       /* PRM_BoardOwner as last set */
    ULONG asked;       /* questions for the two tags in this step */
    ULONG masters;     /* pci_set_master() calls in this step */
    BOOL asksPreset;   /* the variables held what an old library has to leave */
    s32 error;         /* what hw_init() returned */
} test;

/**
 * stub_set_master() - pci_set_master(): count it.
 *
 * Return: TRUE.
 */
static BOOL stub_set_master(void)
{
    test.masters++;
    return TRUE;
}

/**
 * answer_offset() - PRM_DMAOffset.
 * @offset: the driver's variable.
 *
 * Return: 1 when the library knows the tag.
 */
static ULONG answer_offset(bus_addr_t *offset)
{
    test.asksPreset = test.asksPreset && *offset == 0;
    if (!test.knowsOffset)
        return 0;
    *offset = test.offset;
    return 1;
}

/**
 * answer_window() - PRM_DMAWindow.
 * @window: the driver's variable.
 *
 * Return: 1 when the library knows the tag.
 */
static ULONG answer_window(ULONG *window)
{
    test.asksPreset = test.asksPreset && window[0] == 0 && window[1] == ~0u;
    if (!test.knowsWindow)
        return 0;
    window[0] = test.window[0];
    window[1] = test.window[1];
    return 1;
}

/**
 * stub_get_attributes() - GetBoardAttrsA() for the tags the driver may ask for.
 * @board: the board.
 * @tags: the tags.
 *
 * Return: how many it knew.
 */
static ULONG stub_get_attributes(struct pci_dev *board asm("a0"), struct TagItem *tags asm("a1"))
{
    ULONG known = 0;

    if (board != &test.board)
        return 0;
    for (; tags->ti_Tag != TAG_DONE; tags++)
    {
        test.asked++;
        if (tags->ti_Tag == PRM_DMAOffset)
            known += answer_offset((bus_addr_t *)tags->ti_Data);
        else if (tags->ti_Tag == PRM_DMAWindow)
            known += answer_window((ULONG *)tags->ti_Data);
    }
    return known;
}

/**
 * stub_set_attributes() - SetBoardAttrsA(): claim the board or give it back.
 * @board: the board.
 * @tags: the tags.
 *
 * Return: FALSE when another driver has it.
 */
static BOOL stub_set_attributes(struct pci_dev *board asm("a0"), struct TagItem *tags asm("a1"))
{
    if (board != &test.board || tags->ti_Tag != PRM_BoardOwner || test.taken)
        return FALSE;
    test.owner = tags->ti_Data;
    return TRUE;
}

/**
 * begin() - Prepare a start: a board that works, and a controller with an old offset in it.
 */
static void begin(void)
{
    test.board.vendor = 1;
    test.board.device = 1;
    test.board.base_address[0] = TEST_BAR0;
    test.knowsOffset = TRUE;
    test.knowsWindow = TRUE;
    test.taken = FALSE;
    test.offset = 0;
    test.window[0] = 0;
    test.window[1] = ~0u;
    test.ctrl.dma_offset = ~0ull;
}

/**
 * run() - Start the controller.
 *
 * Return: TRUE, the step is known.
 */
static BOOL run(void)
{
    test.asked = 0;
    test.masters = 0;
    test.asksPreset = TRUE;
    test.error = hw_init(&test.ctrl);
    return TRUE;
}

/**
 * begin_with_offset() - Prepare the start of a board with a DMA offset.
 * @operands: the offset's halves.
 *
 * Return: FALSE for operands it does not understand.
 */
static BOOL begin_with_offset(const char *operands)
{
    ULONG halves[2];

    if (!logic_numbers(operands, halves, LOGIC_COUNT_OF(halves)))
        return FALSE;
    begin();
    test.offset = ((bus_addr_t)halves[0] << 32) | halves[1];
    return TRUE;
}

/**
 * step_start() - A board with a DMA offset.
 * @context: unused.
 * @prefix: unused.
 * @operands: the offset's halves.
 *
 * Return: FALSE for operands it does not understand.
 */
static BOOL step_start(void *context, const char *prefix, const char *operands)
{
    (void)context;
    (void)prefix;
    return begin_with_offset(operands) && run();
}

/**
 * step_start_window() - A board that reaches a part of the RAM.
 * @context: unused.
 * @prefix: unused.
 * @operands: the window's start and end.
 *
 * Return: FALSE for operands it does not understand.
 */
static BOOL step_start_window(void *context, const char *prefix, const char *operands)
{
    (void)context;
    (void)prefix;
    begin();
    test.offset = WINDOW_OFFSET;
    return logic_numbers(operands, test.window, LOGIC_COUNT_OF(test.window)) && run();
}

/**
 * step_start_no_window() - A library that knows the offset's tag alone.
 * @context: unused.
 * @prefix: unused.
 * @operands: the offset's halves.
 *
 * Return: FALSE for operands it does not understand.
 */
static BOOL step_start_no_window(void *context, const char *prefix, const char *operands)
{
    (void)context;
    (void)prefix;
    if (!begin_with_offset(operands))
        return FALSE;
    test.knowsWindow = FALSE;
    return run();
}

/**
 * step_tree() - Serve the device tree, which says what of Exec's memory is Emu68's.
 * @context: unused.
 * @prefix: unused.
 * @operands: the blob's file.
 *
 * Return: FALSE for a file that is no tree.
 */
static BOOL step_tree(void *context, const char *prefix, const char *operands)
{
    (void)context;
    (void)prefix;
    return operands != NULL && logic_devicetree_file(operands) != NULL;
}

/**
 * step_start_old() - A library from before the two tags.
 * @context: unused.
 * @prefix: unused.
 * @operands: none.
 *
 * Return: FALSE when there are operands.
 */
static BOOL step_start_old(void *context, const char *prefix, const char *operands)
{
    (void)context;
    (void)prefix;
    begin();
    test.knowsOffset = FALSE;
    test.knowsWindow = FALSE;
    return operands == NULL && run();
}

/**
 * step_start_unmapped() - A board without BAR0.
 * @context: unused.
 * @prefix: unused.
 * @operands: none.
 *
 * Return: FALSE when there are operands.
 */
static BOOL step_start_unmapped(void *context, const char *prefix, const char *operands)
{
    (void)context;
    (void)prefix;
    begin();
    test.board.base_address[0] = 0;
    return operands == NULL && run();
}

/**
 * step_start_owned() - A board another driver has.
 * @context: unused.
 * @prefix: unused.
 * @operands: none.
 *
 * Return: FALSE when there are operands.
 */
static BOOL step_start_owned(void *context, const char *prefix, const char *operands)
{
    (void)context;
    (void)prefix;
    begin();
    test.taken = TRUE;
    return operands == NULL && run();
}

/**
 * step_start_gone() - A board that no longer answers.
 * @context: unused.
 * @prefix: unused.
 * @operands: none.
 *
 * Return: FALSE when there are operands.
 */
static BOOL step_start_gone(void *context, const char *prefix, const char *operands)
{
    (void)context;
    (void)prefix;
    begin();
    test.board.vendor = GONE_ID;
    test.board.device = GONE_ID;
    return operands == NULL && run();
}

/**
 * step_stop() - Give the board back.
 * @context: unused.
 * @prefix: unused.
 * @operands: none.
 *
 * Return: FALSE when there are operands.
 */
static BOOL step_stop(void *context, const char *prefix, const char *operands)
{
    (void)context;
    (void)prefix;
    test.asked = 0;
    test.masters = 0;
    hw_release(&test.ctrl);
    return operands == NULL;
}

/**
 * print_state() - Print what the start did.
 * @context: unused.
 * @prefix: the step's prefix.
 */
static void print_state(const void *context, const char *prefix)
{
    char key[LOGIC_KEY_TEXT];

    (void)context;
    logic_key(key, prefix, ".error");
    kv_num(key, test.error);
    logic_key(key, prefix, ".offset_high");
    kv_hex(key, u64_hi32(test.ctrl.dma_offset));
    logic_key(key, prefix, ".offset_low");
    kv_hex(key, u64_lo32(test.ctrl.dma_offset));
    logic_print_number(prefix, ".asked", test.asked);
    logic_print_flag(prefix, ".preset", test.asksPreset);
    logic_print_number(prefix, ".masters", test.masters);
    logic_print_flag(prefix, ".owned", test.owner == (ULONG)&test.device.device.dd_Library.lib_Node);
    logic_print_flag(prefix, ".mapped", test.ctrl.bar0 == (volatile void *)TEST_BAR0);
    logic_print_number(prefix, ".blocks", test.ctrl.dma_ctx.count);
    for (u32 i = 0; i < test.ctrl.dma_ctx.count; i++)
    {
        logic_key(key, prefix, ".block.%lu", (unsigned long)i);
        kv_hex(key, test.ctrl.dma_ctx.regions[i].start);
    }
}

static const struct FakeFunction functions[] = {
    {LVO_PCI_SET_MASTER, (APTR)stub_set_master},
    {LVO_GET_BOARD_ATTRS, (APTR)stub_get_attributes},
    {LVO_SET_BOARD_ATTRS, (APTR)stub_set_attributes},
};

static const struct LogicStep steps[] = {
    {"tree", step_tree},
    {"start", step_start},
    {"start_window", step_start_window},
    {"start_no_window", step_start_no_window},
    {"start_old", step_start_old},
    {"start_unmapped", step_start_unmapped},
    {"start_owned", step_start_owned},
    {"start_gone", step_start_gone},
    {"stop", step_stop},
};

/**
 * add_ram() - Give Exec's list a CM4's two blocks of Fast RAM, and nothing else.
 */
static void add_ram(void)
{
    static struct MemHeader blocks[RAM_BLOCKS] = {
        {.mh_Attributes = MEMF_FAST | MEMF_PUBLIC, .mh_Lower = (APTR)0x01000000, .mh_Upper = (APTR)0x31A00000},
        {.mh_Attributes = MEMF_FAST | MEMF_PUBLIC, .mh_Lower = (APTR)0x40000000, .mh_Upper = (APTR)0x79800000},
    };
    struct ExecBase *SysBase = logic_exec();

    NewMinList((struct MinList *)&SysBase->MemList);
    for (ULONG i = 0; i < RAM_BLOCKS; i++)
        AddTail(&SysBase->MemList, &blocks[i].mh_Node);
}

/**
 * main() - Run the steps of the command line.
 * @argc: its words.
 * @argv: the program's name, then the steps.
 *
 * Return: the harness's code.
 */
int main(int argc, char **argv)
{
    static const struct LogicProgram program = {"start", steps, LOGIC_COUNT_OF(steps), print_state};

    add_ram();
    test.device.sysBase = logic_exec();
    test.device.pcieBase = fake_library_create("pcie.library", PCIE_SLOTS, sizeof(struct Library), NULL, functions,
                                               LOGIC_COUNT_OF(functions));
    test.ctrl.device = &test.device;
    test.ctrl.sysBase = test.device.sysBase;
    test.ctrl.pci_dev = &test.board;
    return logic_main(&program, NULL, argc, argv);
}
