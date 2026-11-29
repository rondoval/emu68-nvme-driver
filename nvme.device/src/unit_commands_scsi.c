// SPDX-License-Identifier: GPL-2.0-only
/*
 * unit_commands_scsi.c — HD_SCSICMD on a namespace unit.
 *
 * The SCSI target is the mounter's (mounter/scsi/scsi_target.h), the one
 * nvmevd.device and usbscsi.device emulate too: it answers everything but the
 * block operations, which go to the namespace here as NVMe Read, Write, Flush
 * and Dataset Management (Deallocate). Every HD_SCSICMD ends in
 * ScsiTargetDone(): at once, or from the CQE path through nvme_io_finish() and
 * nvme_scsi_finish(), so scsi_Actual, scsi_Status, the sense data and io_Error
 * are always set.
 *
 * Only handle_scsi_cmd() and nvme_scsi_finish() are exposed.
 */
#ifdef __INTELLISENSE__
#include <clib/exec_protos.h>
#else
#define __NOLIBBASE__
#define EXEC_BASE_NAME SysBase /* a local in every function, from its context's sysBase */
#include <proto/exec.h>
#endif

#include <exec/errors.h>
#include <exec/io.h>
#include <devices/scsidisk.h>
#include <devices/trackdisk.h>

#include "device.h"
#include "nvme/nvme_ctrl.h" /* struct NVMeController */
#include "nvme/nvme_io.h"

#define SCSI_VENDOR "NVMe" /* INQUIRY vendor: NVMe has none apart from the model */
#define SCSI_PRODUCT_UNKNOWN "Storage Device" /* product before Identify Controller */
#define SCSI_REVISION_UNKNOWN "0001"

/*
 * nvme_scsi_identity_update - rebuild a controller's INQUIRY strings.
 *
 * @ctrl: the controller; its scsi_identity is written in full
 *
 * Vendor "NVMe", then the model, firmware revision and serial number of
 * Identify Controller, cut to the INQUIRY fields; placeholders and no serial
 * number before Identify Controller has answered. Called wherever id_strings
 * change, so every SCSI command of the controller's units reads them ready.
 */
void nvme_scsi_identity_update(struct NVMeController *ctrl)
{
    const struct NVMeIdentifyStrings *strings = &ctrl->id_strings;

    if (strings->model[0])
        ScsiIdentitySet(&ctrl->scsi_identity, SCSI_VENDOR, strings->model, strings->firmware, strings->serial);
    else
        ScsiIdentitySet(&ctrl->scsi_identity, SCSI_VENDOR, SCSI_PRODUCT_UNKNOWN, SCSI_REVISION_UNKNOWN, NULL);
}

/*
 * scsi_target - describe a namespace unit as a SCSI target.
 *
 * @unit:   the unit
 * @target: written in full
 *
 * A fixed medium of the namespace's blocks, online unless the namespace is
 * gone; the controller's INQUIRY strings (nvme_scsi_identity_update()); MDTS
 * as the optimal transfer (the I/O path splits anything larger); UNMAP with
 * NVME_DSM_MAX_RANGES descriptors when the controller has Dataset Management,
 * thin provisioned when the namespace says so (NSFEAT), else resource
 * provisioned.
 */
static void scsi_target(const struct NVMeUnit *unit, struct ScsiTarget *target)
{
    const struct NVMeController *ctrl = unit->ctrl;

    target->blocks = unit->logicalSectors;
    target->identity = &ctrl->scsi_identity;
    target->geometry = NULL; /* the shared rule's, as TD_GETGEOMETRY's */
    target->optimalTransfer = ctrl->max_transfer_bytes >> unit->blockShift;
    target->unmapDescriptors = (ctrl->oncs & NVME_CTRL_ONCS_DSM) ? NVME_DSM_MAX_RANGES : 0;
    target->blockShift = (UBYTE)unit->blockShift;
    target->flags = (UBYTE)(((unit->flags & NVME_UNIT_DEAD) ? 0 : TARGET_ONLINE) |
                            ((unit->features & NVME_NS_THIN) ? TARGET_THIN_PROVISIONED : 0));
}

/*
 * scsi_unmap_submit - send an UNMAP's descriptors as one Dataset Management.
 *
 * @unit:     the unit
 * @io:       the client's request
 * @transfer: the UNMAP, its descriptors checked by the target (within the
 *            namespace, at most NVME_DSM_MAX_RANGES)
 *
 * A descriptor of no blocks is left out; with none left the command succeeds
 * at once.
 *
 * Returns NVME_IO_ASYNC once submitted; 0 when there was nothing to
 * deallocate; else the IOERR_* or TDERR_* of the failed submission
 */
static BYTE scsi_unmap_submit(struct NVMeUnit *unit, struct IOStdReq *io, const struct ScsiTransfer *transfer)
{
    struct NVMeController *ctrl = unit->ctrl;

    /* The slots past the ranges used stay zero, as nvme_setup_dsm() needs;
     * nvme_io_submit_dsm() takes the page over whatever it returns. */
    struct nvme_dsm_range *ranges =
        dma_zalloc(ctrl->dmaPool, NVME_CTRL_PAGE_SIZE, sizeof(*ranges) * NVME_DSM_MAX_RANGES);
    if (!ranges)
        return TDERR_NoMem;

    u16 count = 0;
    for (UWORD i = 0; i < transfer->descriptorCount; i++)
    {
        const struct SCSIUnmapDescriptor *descriptor = &transfer->descriptors[i];
        if (!descriptor->blocks)
            continue;
        ranges[count].cattr = le32(0);
        ranges[count].nlb = le32(descriptor->blocks);
        ranges[count].slba = le64(descriptor->lba);
        count++;
    }
    if (!count)
    {
        dma_free(ctrl->dmaPool, ranges);
        return 0;
    }
    return nvme_io_submit_dsm(unit, io, ranges, count);
}

/*
 * scsi_transfer_submit - send the block operation the target handed back.
 *
 * Returns NVME_IO_ASYNC once submitted; 0 when it finished at once; else the
 * IOERR_* or TDERR_* of the failed submission
 */
static BYTE scsi_transfer_submit(struct NVMeUnit *unit, struct IOStdReq *io, const struct ScsiTransfer *transfer)
{
    switch (transfer->operation)
    {
    case TRANSFER_READ:
        return nvme_io_submit_rw(unit, io, transfer->lba, transfer->blocks, nvme_cmd_read, transfer->data);
    case TRANSFER_WRITE:
        return nvme_io_submit_rw(unit, io, transfer->lba, transfer->blocks, nvme_cmd_write, transfer->data);
    case TRANSFER_FLUSH:
        return nvme_io_submit_flush(unit, io);
    case TRANSFER_UNMAP:
        return scsi_unmap_submit(unit, io, transfer);
    }
    return IOERR_NOCMD;
}

/*
 * scsi_operation - tell which block operation an HD_SCSICMD carries.
 *
 * For the sense data of a failure: a READ (any length) is a read, the rest
 * the target hands back write to the medium.
 */
static enum ScsiOperation scsi_operation(const struct SCSICmd *scsi)
{
    struct ScsiCdbRange range;
    if (ScsiCdbRange(scsi->scsi_Command, scsi->scsi_CmdLength, &range) && range.kind == CDB_READ)
        return TRANSFER_READ;
    return TRANSFER_WRITE;
}

/*
 * nvme_scsi_finish - complete an HD_SCSICMD whose block operation is done.
 *
 * @io:    the client's request, an HD_SCSICMD on a namespace unit
 * @error: the operation's io_Error: 0, IOERR_ABORTED, or a failure
 *
 * An abort is io_Error IOERR_ABORTED with no data and no sense; the rest goes
 * through ScsiTargetDone() with the sense ScsiSenseOf() gives @error. On
 * success scsi_Actual is the full transfer, as the target set it, and io_Actual
 * the SCSICmd's size. The caller replies @io.
 */
void nvme_scsi_finish(struct IOStdReq *io, BYTE error)
{
    struct NVMeUnit *unit = (struct NVMeUnit *)io->io_Unit;
    struct SCSICmd *scsi = (struct SCSICmd *)io->io_Data;

    if (error == IOERR_ABORTED)
    {
        scsi->scsi_Actual = 0;
        io->io_Error = IOERR_ABORTED;
        io->io_Actual = 0;
        return;
    }
    ScsiTargetDone(&unit->scsiSense, io, ScsiSenseOf(scsi_operation(scsi), error));
    io->io_Actual = io->io_Error ? 0 : io->io_Length;
}

/*
 * handle_scsi_cmd - run an HD_SCSICMD on a namespace unit (unit task).
 *
 * The target answers it, or hands back a block operation, which is submitted;
 * a submission that fails, or one with nothing to do, finishes it at once
 * (nvme_scsi_finish()).
 *
 * Returns NVME_IO_ASYNC when the CQE path completes it; else its io_Error, set
 * in @io, for the caller's reply; IOERR_BADADDRESS without io_Data
 */
BYTE handle_scsi_cmd(struct IOStdReq *io)
{
    struct NVMeUnit *unit = (struct NVMeUnit *)io->io_Unit;

    /* io_Length is not looked at: hdwrench.library (HDToolBox 3.9) sets it to
     * the CDB's length */
    if (!io->io_Data)
        return IOERR_BADADDRESS;

    KprintfT("[nvme] %s: SCSI cmd 0x%02lx (unit %ld)\n", __func__,
             (ULONG)(((struct SCSICmd *)io->io_Data)->scsi_CmdLength && ((struct SCSICmd *)io->io_Data)->scsi_Command
                         ? ((struct SCSICmd *)io->io_Data)->scsi_Command[0]
                         : 0),
             unit->unitNumber);
    struct ScsiTarget target;
    scsi_target(unit, &target);

    struct ScsiTransfer transfer;
    if (ScsiTargetCommand(&target, &unit->scsiSense, io, &transfer) == TARGET_DONE)
    {
        io->io_Actual = io->io_Error ? 0 : io->io_Length;
        return io->io_Error;
    }
    BYTE error = scsi_transfer_submit(unit, io, &transfer);
    if (error == NVME_IO_ASYNC)
        return NVME_IO_ASYNC;
    nvme_scsi_finish(io, error);
    return io->io_Error;
}
