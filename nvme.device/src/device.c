// SPDX-License-Identifier: GPL-2.0-only
#ifdef __INTELLISENSE__
#include <clib/exec_protos.h>
#include <clib/pcie_protos.h>
#else
#define __NOLIBBASE__
#define EXEC_BASE_NAME SysBase /* a local in every function, from its context's sysBase */
#include <proto/exec.h>
#define PCIE_BASE_NAME pcielibBase
#include <proto/pcie.h>
#endif

#include <exec/resident.h>
#include <exec/io.h>
#include <exec/devices.h>
#include <exec/errors.h>
#include <dos/dos.h>

#include <libraries/openpci.h>
#include <devtree.h>
#include <emu68_features.h>
#include <minlist.h>

#include "device.h"
#include "nvme/nvme_probe.h"
#include "mount/mounter.h"
#include "vdrive/vdrive.h"

/*
 * Running the device as a program must return -1 rather than jump into code, which means
 * this has to sit at offset 0: LoadSeg() starts there.  .text.entry is placed first by
 * ldscripts/module.lds; `used` keeps it alive (it has no caller, and -Wl,-e is not an LTO
 * root).  See Emu68CommonModuleLayout.cmake.
 */
int doNotExecute(void);
int __attribute__((used, section(".text.entry"))) doNotExecute(void)
{
    return -1;
}

/* RT_ENDSKIP; supplied by the linker script at the end of .text. */
extern const UBYTE endOfCode;

static const char deviceName[] = DEVICE_NAME;
static const char deviceIdString[] = DEVICE_IDSTRING;
static const char vdName[] = VD_NAME;
static const char vdIdString[] = VD_IDSTRING;

#ifdef MOUNTER_LOG
/* MOUNTER_LOG sink: route the mounter submodule's diagnostics (%l-normalized
 * RawDoFmt format strings) to the debug backend (debug.h).  Prototype declared here
 * because the mounter only declares it internally. */
void mounter_log(const char *fmt, ...);
void mounter_log(const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    debug_vprintf(fmt, args);
    va_end(args);
}
#endif

/*
 * Forward declarations needed before _doInit and the Resident struct.
 */
static struct Library *_doInit(BPTR segList asm("a0"), struct ExecBase *SysBase asm("a6"));
APTR initFunction(struct NVMeDevice *base asm("d0"), ULONG segList asm("a0"), struct ExecBase *SysBase asm("a6"));
static const APTR funcTable[];
static s32 devEnsureProbed(struct NVMeDevice *base);
static void devMountUnits(struct NVMeDevice *base, struct ExecBase *SysBase);

static struct Resident const nvmeDeviceResident __attribute__((used, section(".text.modhdr"))) = {
    RTC_MATCHWORD,
    (struct Resident *)&nvmeDeviceResident,
    (APTR)&endOfCode,
    RTF_COLDSTART, /* no RTF_AUTOINIT — _doInit handles MakeLibrary */
    DEVICE_VERSION,
    NT_DEVICE,
    DEVICE_PRIORITY,
    (APTR)&deviceName,
    (APTR)&deviceIdString,
    (APTR)_doInit};

/*
 * _doInit - manual Resident init, called directly by exec.
 *
 * Exec passes: a0 = segment list BPTR, a6 = SysBase.
 * Returns the device base in d0 (via C return value).
 *
 * RTF_AUTOINIT would call MakeLibrary+AddDevice internally, but the device
 * would not yet be in the DeviceList when initFunction runs.  The mounter
 * needs to call OpenDevice("nvme.device", …) on itself, so AddDevice MUST
 * happen before MountDrive.  Manual init gives us that ordering.
 */
static struct Library *_doInit(BPTR segList asm("a0"), struct ExecBase *SysBase asm("a6"))
{
    if (!emu68_has_dcache_range_ops(SysBase))
    {
        Kprintf("[nvme] %s: rangeops build, but Emu68 lacks dcache-range-ops rev 1 - refusing to load. Install the standard driver package or update Emu68.\n", __func__);
        return NULL;
    }

    /* MakeLibrary macro uses old-style '()' function pointer — suppress the warning */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wstrict-prototypes"
    struct NVMeDevice *base = (struct NVMeDevice *)MakeLibrary(
        (APTR *)funcTable,
        NULL,
        (APTR)initFunction,
        sizeof(struct NVMeDevice),
        (ULONG)segList);
#pragma GCC diagnostic pop

    if (!base)
        return NULL;

    AddDevice((struct Device *)base);

    if (devEnsureProbed(base) == ERR_NO_ERROR)
        devMountUnits(base, SysBase);

    return (struct Library *)base;
}

static void nvme_close_libraries(struct NVMeDevice *base)
{
    struct ExecBase *SysBase = base->sysBase;
    if (base->pcieBase != NULL)
    {
        CloseLibrary(base->pcieBase);
        base->pcieBase = NULL;
    }

    if (base->utilityBase != NULL)
    {
        CloseLibrary(base->utilityBase);
        base->utilityBase = NULL;
    }
}

static s32 nvme_open_libraries(struct NVMeDevice *base)
{
    struct ExecBase *SysBase = base->sysBase;
    if (base->utilityBase != NULL && base->pcieBase != NULL)
        return ERR_NO_ERROR; /* already open */

    nvme_close_libraries(base);

    APTR DeviceTreeBase = OpenResource((CONST_STRPTR) "devicetree.resource");
    base->timer = DeviceTreeBase != NULL ? DT_GetSystemTimer(DeviceTreeBase) : NULL;
    if (base->timer == NULL)
    {
        Kprintf("[nvme] %s: no system timer\n", __func__);
        return ERR_LIBRARY_ERROR;
    }

    base->utilityBase = OpenLibrary((CONST_STRPTR) "utility.library", LIB_MIN_VERSION);
    if (base->utilityBase == NULL)
    {
        Kprintf("[nvme] %s: failed to open utility.library\n", __func__);
        return ERR_LIBRARY_ERROR;
    }

    /* The library has this name since its version 3 (bcmpcie.library before);
     * it finds the machine's PCIe host bridge by itself. */
    base->pcieBase = OpenLibrary((CONST_STRPTR) "pcie.library", 3);
    if (base->pcieBase == NULL)
    {
        Kprintf("[nvme] %s: Failed to open %s\n", __func__, "pcie.library 3");
        nvme_close_libraries(base);
        return ERR_LIBRARY_ERROR;
    }

    struct Library *pcielibBase = base->pcieBase;
    if (!pci_bus()) /* non-zero while a bus is up */
    {
        Kprintf("[nvme] %s: pcie.library has no PCIe bus\n", __func__);
        nvme_close_libraries(base);
        return ERR_LIBRARY_ERROR;
    }

    return ERR_NO_ERROR;
}

/* Probe once: open support libraries and enumerate all PCIe NVMe controllers,
 * populating base->units.  Shared by the init-time automount and the first
 * OpenDevice; on library failure probed stays FALSE so a later open retries. */
static s32 devEnsureProbed(struct NVMeDevice *base)
{
    if (base->probed)
        return ERR_NO_ERROR;

    s32 err = nvme_open_libraries(base);
    if (err != ERR_NO_ERROR)
        return err;

    /* Best-effort: if no controllers are found the unit list stays empty
     * and all opens will return IOERR_OPENFAIL. */
    nvme_probe_all(base);
    base->probed = TRUE;
    return ERR_NO_ERROR;
}

/* MBR/GPT/superfloppy automount recipes; values in config.h.  RDB partitions
 * carry their own filesystem/handler info and don't use these. */
static const struct MountFS fatRecipe = {
    .dosType = NVME_FAT_DOSTYPE,
    .handler = (const UBYTE *)NVME_FAT_HANDLER,
    .dosName = (const UBYTE *)NVME_LEGACY_DOSNAME,
    .buffers = NVME_LEGACY_BUFFERS,
    .maxTransfer = NVME_LEGACY_MAXTRANSFER,
};

static const struct MountFS ntfsRecipe = {
    .dosType = NVME_NTFS_DOSTYPE,
    .handler = (const UBYTE *)NVME_NTFS_HANDLER,
    .dosName = (const UBYTE *)NVME_LEGACY_DOSNAME,
    .buffers = NVME_LEGACY_BUFFERS,
    .maxTransfer = NVME_LEGACY_MAXTRANSFER,
    .stackSize = NVME_NTFS_STACK,
};

/* exFATFileSystem sizes its own cache and ignores de_NumBuffers and
 * de_MaxTransfer; the values are kept for uniformity with the other two.  A
 * drive with no exFATFileSystem in L: is skipped by the mounter's own
 * availability check, exactly as before. */
static const struct MountFS exfatRecipe = {
    .dosType = NVME_EXFAT_DOSTYPE,
    .handler = (const UBYTE *)NVME_EXFAT_HANDLER,
    .dosName = (const UBYTE *)NVME_LEGACY_DOSNAME,
    .buffers = NVME_LEGACY_BUFFERS,
    .maxTransfer = NVME_LEGACY_MAXTRANSFER,
    .stackSize = NVME_EXFAT_STACK,
};

/* Mount every probed namespace: RDB partitions plus MBR/GPT/superfloppy
 * filesystems via the recipes above.  Uses the mounter's explicit
 * {count, unit...} list: unit numbers are contiguous 0..nextUnitNumber-1
 * right after nvme_probe_all() and may exceed the classic 0-7 scan range.
 *
 * A virtual drive (MBR 0x76 or Emu68's GPT type) is not mounted on its
 * namespace: each becomes a unit of nvmevd.device, made by the first one found
 * (mounter/vdrive/vdrive.h), and the RDB inside mounts there.  The namespaces are
 * refreshed first, so their virtual drives are fenced before any filesystem
 * starts. */
/*
 * nvme_reply - reply a finished client request.
 *
 * nvmevd.device's own requests go back to it (VDriveComplete), which completes
 * the request behind each on the spot; they come back no other way, so every
 * reply path calls this.  Every other request is ReplyMsg()ed.  Task context
 * only (the unit task, or a client's BeginIO), never an interrupt.  The request
 * is not touched afterwards.
 */
void nvme_reply(struct NVMeDevice *device, struct IOStdReq *io)
{
    if (!VDriveComplete(device->vd, (struct IORequest *)io))
    {
        struct ExecBase *SysBase = device->sysBase;
        ReplyMsg((struct Message *)io);
    }
}

/*
 * devFindUnit - look up a unit by its global unit number.
 *
 * Forbid around the walk: AdminWorker may concurrently add (rescan discovered
 * a new namespace) or remove (namespace went away) nodes via
 * nvme_alloc_nvmeunit / nvme_ns_remove — both mutate base->units under their
 * own Forbid.  No need to hold past the walk: extracting a pointer is safe
 * because the unit struct outlives the list membership (deferred-free at
 * controller expunge).
 *
 * Returns the unit, or NULL when there is no such unit number.
 */
static struct NVMeUnit *devFindUnit(struct NVMeDevice *base, LONG unitNumber)
{
    struct ExecBase *SysBase = base->sysBase;
    struct NVMeUnit *unit = NULL;
    Forbid();
    for (struct MinNode *n = base->units.mlh_Head; n->mln_Succ != NULL; n = n->mln_Succ)
    {
        struct NVMeUnit *u = (struct NVMeUnit *)n;
        if (u->unitNumber == unitNumber)
        {
            unit = u;
            break;
        }
    }
    Permit();
    return unit;
}

/*
 * devRefreshVirtualDrives - rescan every unit for virtual drives.
 *
 * VDriveRefresh() creates nvmevd.device on the first one and fences each
 * drive's blocks on its namespace.  The nvmevd.device units to mount go to
 * virtualUnits, which has room for VDRIVE_SLOTS per unit.
 *
 * Returns how many units it listed.
 */
static ULONG devRefreshVirtualDrives(struct NVMeDevice *base, ULONG count, ULONG *virtualUnits)
{
    const struct VDriveConfig config = {
        .SysBase = base->sysBase,
        .name = vdName,
        .idString = vdIdString,
        .version = DEVICE_VERSION,
        .revision = DEVICE_REVISION,
        .parentName = deviceName,
    };
    ULONG listed = 0;
    for (ULONG i = 0; i < count; i++)
    {
        struct NVMeUnit *unit = devFindUnit(base, (LONG)i);
        if (unit == NULL)
            continue;
        /* one past the highest online slot: a slot below it is offline only
         * for a drive of 2^32 blocks or more, and mounts nothing */
        ULONG slots = VDriveRefresh(&base->vd, &config, i, &unit->vdParent);
        for (ULONG slot = 0; slot < slots; slot++)
            virtualUnits[listed++] = VDRIVE_UNIT(i, slot);
    }
    return listed;
}

/*
 * devMountPass - mount the partitions on some units of one device.
 *
 * name is the device, and the creator of the filesystem entries the pass
 * adds; results gets each unit's outcome.  Namespaces and virtual drives
 * both report DG_DIRECT_ACCESS and are disks of their own, so one unit's
 * RDBFF_LAST says nothing about the next; extraFlags adds what one kind
 * needs.
 */
static void devMountPass(struct ExecBase *SysBase, const char *name, const ULONG *units,
                         LONG *results, ULONG count, ULONG extraFlags)
{
    const struct MountStruct ms = {
        .deviceName = (const UBYTE *)name,
        .units = units,
        .unitCount = count,
        .unitResults = results,
        .creatorName = (const UBYTE *)name,
        .configDev = NULL, /* no autoconfig board; pre-DOS, MountDrive() makes a fake
                              one carrying the DiagArea and boot point that booting
                              a node needs (mounter/mount/bootpoint.S) */
        .SysBase = SysBase,
        .flags = MSF_NO_CD | MSF_IGNORE_LAST | extraFlags,
        .fs = {
            [MOUNTFS_FAT]   = &fatRecipe,
            [MOUNTFS_NTFS]  = &ntfsRecipe,
            [MOUNTFS_EXFAT] = &exfatRecipe,
        },
        .dmaAlign = DMA_ALIGN_MIN, /* recipe FS buffers go to Fast RAM; misaligned ones
                                      take the driver's bounce path */
    };

    LONG mounted = MountDrive(&ms, NULL);
    (void)mounted; /* only read by Kprintf when the debug backend is on */
    Kprintf("[nvme] %s: %s: mounted %ld partition(s) on %lu unit(s)\n", __func__, name,
            mounted, count);
    for (ULONG i = 0; i < count; i++)
        KprintfT("[nvme] %s: %s unit %lu: %ld\n", __func__, name, units[i], results[i]);
}

/*
 * devMountUnits - mount every unit's partitions, then those of its virtual drives.
 *
 * Runs once, from _doInit's task.  The virtual drives are found first, so
 * their blocks are fenced before any filesystem on a namespace starts.
 */
static void devMountUnits(struct NVMeDevice *base, struct ExecBase *SysBase)
{
    ULONG count = base->nextUnitNumber;
    if (count == 0)
        return;

    /* One block: the namespaces' unit numbers, room for every virtual unit they
     * can have, then a result for each.  The mounter takes the unit numbers as
     * pure input and reports into the results. */
    ULONG size = count * (1 + VDRIVE_SLOTS);
    ULONG bytes = size * (sizeof(ULONG) + sizeof(LONG));
    ULONG *units = AllocMem(bytes, MEMF_PUBLIC);
    if (units == NULL)
        return;
    LONG *results = (LONG *)(units + size);

    for (ULONG i = 0; i < count; i++)
        units[i] = i;
    ULONG virtualCount = devRefreshVirtualDrives(base, count, units + count);

    devMountPass(SysBase, deviceName, units, results, count, 0);
    /* a virtual drive holds one RDB disk, as on Emu68's SD card */
    if (virtualCount > 0)
        devMountPass(SysBase, vdName, units + count, results + count, virtualCount,
                     MSF_NO_LEGACY);

    FreeMem(units, bytes);
}

/*
 * nvme_device_reset_prepare - reset_guard prepare: the ColdReboot path only
 * (the keyboard path is deferred, nvme_device_reset_defer).
 *
 * From an ordinary task, as C:Reboot calls it, each controller gets the
 * keyboard path's shutdown, Host Memory Buffer released first.
 * The release is an admin command submitted and waited for from the calling task,
 * which nvme allows from any task but the unit task.  From an interrupt,
 * inside Disable() or on a unit task, only the interrupt-safe CC.SHN handshake
 * runs.
 */
static void nvme_device_reset_prepare(APTR user)
{
    struct NVMeDevice *base = user;

    nvme_reset_prepare_all(base, reset_guard_can_wait(&base->resetGuard));
}

/*
 * nvme_device_reset_defer - reset_guard defer callback: Ctrl-Amiga-Amiga.
 *
 * Interrupt context, called from the keyboard reset handler.  Nothing is
 * shut down here: the filesystems on our units still have to write their
 * pending data, from their own tasks, after their own handlers ran.  The
 * unit tasks see resetWarned on their next tick and drain
 * (nvme_reset_warn_tick); the last controller to shut down reports done.
 * With no controller there is nothing to wait for.
 */
static void nvme_device_reset_defer(APTR user)
{
    struct NVMeDevice *base = user;
    UWORD controllers = 0;

    for (struct MinNode *node = base->controllers.mlh_Head; node->mln_Succ != NULL; node = node->mln_Succ)
        controllers++;
    base->resetPendingCtrls = controllers;
    base->resetWarned = 1;

    if (controllers == 0)
        reset_guard_done(&base->resetGuard);
}

/*
 * nvme_device_reset_ctrl_done - one controller has shut down after the
 * warning (AdminWorker); the last one tells keyboard.device we are done.
 */
void nvme_device_reset_ctrl_done(struct NVMeDevice *base)
{
    struct ExecBase *SysBase = base->sysBase;
    BOOL last;

    Forbid();
    last = base->resetPendingCtrls > 0 && --base->resetPendingCtrls == 0;
    Permit();

    if (last)
        reset_guard_done(&base->resetGuard);
}

APTR initFunction(struct NVMeDevice *base asm("d0"), ULONG segList asm("a0"), struct ExecBase *SysBase asm("a6"))
{
    base->sysBase = SysBase;
    base->segList = segList;
    base->device.dd_Library.lib_IdString = (APTR)deviceIdString;
    base->device.dd_Library.lib_Version = DEVICE_VERSION;
    base->device.dd_Library.lib_Revision = DEVICE_REVISION;
    base->device.dd_Library.lib_Node.ln_Type = NT_DEVICE;
    base->device.dd_Library.lib_Node.ln_Name = (APTR)deviceName;
    base->device.dd_Library.lib_Flags = LIBF_SUMUSED | LIBF_CHANGED;

    _NewMinList(&base->controllers);
    _NewMinList(&base->units);
    base->probed = FALSE;
    base->vd = NULL;
    base->utilityBase = NULL;
    base->pcieBase = NULL;

    base->resetWarned = 0;
    base->resetPendingCtrls = 0;
    if (reset_guard_install(&base->resetGuard, SysBase, nvme_device_reset_prepare, base,
                            (CONST_STRPTR) "nvme.device"))
        reset_guard_set_defer(&base->resetGuard, nvme_device_reset_defer);
    else
        Kprintf("[nvme] %s: reset guard install failed\n", __func__);

    return base;
}

/*
 * openLib - open nvme.device for a given unit number.
 *
 * On the first call ever: opens support libraries, runs nvme_probe_all()
 * to enumerate all PCIe NVMe controllers and pre-populate the unit list.
 *
 * The unit is looked up by unitNumber in the pre-populated base->units
 * list.  If not found the unit number is invalid (no such controller /
 * namespace) and IOERR_OPENFAIL is returned.
 */
static void openLib(struct IOStdReq *io asm("a1"), LONG unitNumber asm("d0"),
                    ULONG flags asm("d1"), struct NVMeDevice *base asm("a6"))
{
    (void)flags; /* no open flags are honoured; only the trace log reads them */
    KprintfT("[nvme] %s: opening unit %ld flags=0x%lx\n", __func__, unitNumber, flags);

    /* Probe once: enumerate all NVMe controllers and build the unit list */
    if (devEnsureProbed(base) != ERR_NO_ERROR)
    {
        Kprintf("[nvme] %s: failed to open support libraries\n", __func__);
        io->io_Error = IOERR_OPENFAIL;
        io->io_Device = NULL; /* a CloseDevice() after the failed open must not reach closeLib */
        io->io_Unit = NULL;
        return;
    }

    /* The pre-allocated unit; any later state change is gated by
     * NVME_UNIT_DEAD, which UnitOpen re-checks. */
    struct NVMeUnit *unit = devFindUnit(base, unitNumber);

    if (unit == NULL)
    {
        io->io_Error = IOERR_OPENFAIL;
        io->io_Device = NULL; /* a CloseDevice() after the failed open must not reach closeLib */
        io->io_Unit = NULL;
        return;
    }
    KprintfT("[nvme] %s: found unit %ld, opening\n", __func__, unitNumber);

    s32 result = UnitOpen(unit, unitNumber);

    if (result == ERR_NO_ERROR)
    {
        KprintfT("[nvme] %s: unit %ld opened (openCnt=%lu)\n", __func__, unitNumber, (ULONG)unit->unit.unit_OpenCnt);
        io->io_Unit = (struct Unit *)unit;
        base->device.dd_Library.lib_OpenCnt++;
        base->device.dd_Library.lib_Flags &= (UBYTE)~LIBF_DELEXP;
        io->io_Message.mn_Node.ln_Type = NT_REPLYMSG;
    }
    else
    {
        Kprintf("[nvme] %s: UnitOpen failed (%ld)\n", __func__, result);
        io->io_Error = IOERR_OPENFAIL;
        io->io_Device = NULL; /* a CloseDevice() after the failed open must not reach closeLib */
        io->io_Unit = NULL;
    }
}

static ULONG expungeLib(struct NVMeDevice *base asm("a6"))
{
    struct ExecBase *SysBase = base->sysBase;

    /* nvmevd.device holds open every namespace that had a virtual drive.  When
     * nobody else does, it goes first, unless one of its own units is open.  Its
     * CloseDevice calls come back through closeLib, which must not expunge from
     * under this call. */
    if (base->vd != NULL &&
        base->device.dd_Library.lib_OpenCnt == VDriveHeldOpens(base->vd))
    {
        base->device.dd_Library.lib_Flags &= (UBYTE)~LIBF_DELEXP;
        if (VDriveDestroy(base->vd))
            base->vd = NULL;
    }

    if (base->device.dd_Library.lib_OpenCnt > 0)
    {
        base->device.dd_Library.lib_Flags |= LIBF_DELEXP;
        return 0;
    }

    /* The ColdReboot vector may have been re-patched on top of our stub —
     * then the code must stay resident. */
    if (!reset_guard_remove(&base->resetGuard))
    {
        KprintfT("[nvme] %s: reset guard not removable, staying resident\n", __func__);
        return 0;
    }

    nvme_unprobe_all(base);

    nvme_close_libraries(base);

    ULONG segList = base->segList;

    Forbid();
    Remove((struct Node *)base);
    Permit();

    ULONG size = (ULONG)(base->device.dd_Library.lib_NegSize +
                         base->device.dd_Library.lib_PosSize);
    APTR pointer = (APTR)((ULONG)base - base->device.dd_Library.lib_NegSize);
    FreeMem(pointer, size);

    return segList;
}

static ULONG closeLib(struct IOStdReq *io asm("a1"), struct NVMeDevice *base asm("a6"))
{
    struct NVMeUnit *unit = (struct NVMeUnit *)io->io_Unit;
    KprintfT("[nvme] %s: closing unit %ld\n", __func__, unit->unitNumber);

    /* UnitClose handles hardware teardown on last close; the NVMeUnit
     * struct itself is NOT freed — it lives until expungeLib. */
    UnitClose(unit);

    base->device.dd_Library.lib_OpenCnt--;

    if (base->device.dd_Library.lib_OpenCnt == 0)
    {
        if (base->device.dd_Library.lib_Flags & LIBF_DELEXP)
            return expungeLib(base);
    }

    return 0;
}

static APTR extFunc(struct NVMeDevice *base asm("a6"))
{
    return base;
}

static const APTR funcTable[] = {
    (APTR)openLib,
    (APTR)closeLib,
    (APTR)expungeLib,
    (APTR)extFunc,
    (APTR)beginIO,
    (APTR)abortIO,
    (APTR)-1};