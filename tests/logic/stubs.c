// SPDX-License-Identifier: GPL-2.0-only
/*
 * stubs.c - the driver functions a logic program does not build: weak, so the
 * real one wins in a program that links its source. They return what does no
 * harm.
 */

#include <nvme/nvme_ctrl.h>
#include <nvme/nvme_admin.h>
#include <nvme/nvme_aen.h>
#include <nvme/nvme_hmb.h>
#include <nvme/nvme_probe.h>
#include <nvme/nvme_queue.h>
#include <nvme/nvme_quirks.h>
#include <nvme/nvme_scan.h>
#include <nvme/kcompat.h>
#include <device.h>
#include <vdrive/vdrive.h>

#define WEAK __attribute__((weak))

/**
 * UnitTask() - No unit task.
 * @ctrl: the controller.
 * @parent: the task that starts it.
 */
WEAK void UnitTask(struct NVMeController *ctrl, struct Task *parent)
{
    (void)ctrl;
    (void)parent;
}

/**
 * AdminWorker() - No admin task.
 * @ctrl: the controller.
 * @parent: the task that starts it.
 */
WEAK void AdminWorker(struct NVMeController *ctrl, struct Task *parent)
{
    (void)ctrl;
    (void)parent;
}

/**
 * nvme_admin_queue() - No work for the admin task.
 * @ctrl: the controller.
 * @work: the job.
 */
WEAK void nvme_admin_queue(struct NVMeController *ctrl, enum nvme_admin_work work)
{
    (void)ctrl;
    (void)work;
}

/**
 * nvme_admin_wake() - No admin task to wake.
 * @ctrl: the controller.
 */
WEAK void nvme_admin_wake(struct NVMeController *ctrl)
{
    (void)ctrl;
}

/**
 * nvme_change_ctrl_state() - Take the state as given.
 * @ctrl: the controller.
 * @new_state: the state.
 *
 * Return: TRUE.
 */
WEAK BOOL nvme_change_ctrl_state(struct NVMeController *ctrl,
                                 enum nvme_ctrl_state new_state)
{
    ctrl->state = new_state;
    return TRUE;
}

/**
 * nvme_configure_host_options() - Nothing to set.
 * @ctrl: the controller.
 *
 * Return: 0.
 */
WEAK int nvme_configure_host_options(struct NVMeController *ctrl)
{
    (void)ctrl;
    return 0;
}

/**
 * nvme_configure_irq_coalesce() - Nothing to set.
 * @ctrl: the controller.
 *
 * Return: 0.
 */
WEAK int nvme_configure_irq_coalesce(struct NVMeController *ctrl)
{
    (void)ctrl;
    return 0;
}

/**
 * nvme_configure_timestamp() - No clock to set.
 * @ctrl: the controller.
 *
 * Return: 0.
 */
WEAK int nvme_configure_timestamp(struct NVMeController *ctrl)
{
    (void)ctrl;
    return 0;
}

/**
 * nvme_disable_host_mem() - No Host Memory Buffer.
 * @ctrl: the controller.
 */
WEAK void nvme_disable_host_mem(struct NVMeController *ctrl)
{
    (void)ctrl;
}

/**
 * nvme_free_host_mem() - No Host Memory Buffer.
 * @ctrl: the controller.
 */
WEAK void nvme_free_host_mem(struct NVMeController *ctrl)
{
    (void)ctrl;
}

/**
 * nvme_setup_host_mem() - No Host Memory Buffer.
 * @ctrl: the controller.
 */
WEAK void nvme_setup_host_mem(struct NVMeController *ctrl)
{
    (void)ctrl;
}

/**
 * nvme_enable_aen() - No events.
 * @ctrl: the controller.
 */
WEAK void nvme_enable_aen(struct NVMeController *ctrl)
{
    (void)ctrl;
}

/**
 * nvme_submit_aer() - No events.
 * @ctrl: the controller.
 */
WEAK void nvme_submit_aer(struct NVMeController *ctrl)
{
    (void)ctrl;
}

/**
 * nvme_flush_queue_inflight() - Nothing in flight.
 * @q: the queue.
 */
WEAK void nvme_flush_queue_inflight(struct nvme_queue *q)
{
    (void)q;
}

/**
 * nvme_init_identify() - Nothing to identify.
 * @ctrl: the controller.
 *
 * Return: 0.
 */
WEAK int nvme_init_identify(struct NVMeController *ctrl)
{
    (void)ctrl;
    return 0;
}

/**
 * nvme_int_enable() - No interrupt.
 * @ctrl: the controller.
 *
 * Return: 0.
 */
WEAK s32 nvme_int_enable(struct NVMeController *ctrl)
{
    (void)ctrl;
    return 0;
}

/**
 * nvme_int_shutdown() - No interrupt.
 * @ctrl: the controller.
 */
WEAK void nvme_int_shutdown(struct NVMeController *ctrl)
{
    (void)ctrl;
}

/**
 * nvme_int_rearm() - No interrupt.
 * @ctrl: the controller.
 */
WEAK void nvme_int_rearm(struct NVMeController *ctrl)
{
    (void)ctrl;
}

/**
 * nvme_lookup_quirks() - No quirks.
 * @pdev: the board.
 *
 * Return: 0.
 */
WEAK unsigned long nvme_lookup_quirks(const struct pci_dev *pdev)
{
    (void)pdev;
    return 0;
}

/**
 * nvme_quiesce_admin_queue() - Nothing to stop.
 * @ctrl: the controller.
 */
WEAK void nvme_quiesce_admin_queue(struct NVMeController *ctrl)
{
    (void)ctrl;
}

/**
 * nvme_unquiesce_admin_queue() - Nothing to start.
 * @ctrl: the controller.
 */
WEAK void nvme_unquiesce_admin_queue(struct NVMeController *ctrl)
{
    (void)ctrl;
}

/**
 * nvme_quiesce_io_queues() - Nothing to stop.
 * @ctrl: the controller.
 */
WEAK void nvme_quiesce_io_queues(struct NVMeController *ctrl)
{
    (void)ctrl;
}

/**
 * nvme_unquiesce_io_queues() - Nothing to start.
 * @ctrl: the controller.
 */
WEAK void nvme_unquiesce_io_queues(struct NVMeController *ctrl)
{
    (void)ctrl;
}

/**
 * nvme_reset_rebuild_io_async() - No queues.
 * @ctrl: the controller.
 */
WEAK void nvme_reset_rebuild_io_async(struct NVMeController *ctrl)
{
    (void)ctrl;
}

/**
 * nvme_setup_admin_queue() - No queue.
 * @ctrl: the controller.
 *
 * Return: 0.
 */
WEAK s32 nvme_setup_admin_queue(struct NVMeController *ctrl)
{
    (void)ctrl;
    return 0;
}

/**
 * nvme_setup_io_queue() - No queue.
 * @ctrl: the controller.
 *
 * Return: 0.
 */
WEAK s32 nvme_setup_io_queue(struct NVMeController *ctrl)
{
    (void)ctrl;
    return 0;
}

/**
 * nvme_teardown_queue() - No queue.
 * @q: the queue.
 */
WEAK void nvme_teardown_queue(struct nvme_queue *q)
{
    (void)q;
}

/**
 * nvme_scan_namespaces() - No namespaces.
 * @ctrl: the controller.
 */
WEAK void nvme_scan_namespaces(struct NVMeController *ctrl)
{
    (void)ctrl;
}

/**
 * nvme_scsi_identity_update() - No INQUIRY strings.
 * @ctrl: the controller.
 */
WEAK void nvme_scsi_identity_update(struct NVMeController *ctrl)
{
    (void)ctrl;
}

/**
 * nvme_scsi_finish() - No SCSI requests.
 * @io: the request.
 * @error: its outcome.
 */
WEAK void nvme_scsi_finish(struct IOStdReq *io, BYTE error)
{
    (void)io;
    (void)error;
}

/**
 * VDriveAnyFenced() - No virtual drives.
 * @device: their device.
 *
 * Return: FALSE.
 */
WEAK BOOL VDriveAnyFenced(struct VDrive *device)
{
    (void)device;
    return FALSE;
}

/**
 * VDriveWriteAllowed() - Every write is allowed.
 * @parent: the unit's virtual drives.
 * @io: the request.
 * @offset: where it writes.
 * @length: how much.
 *
 * Return: TRUE.
 */
WEAK BOOL VDriveWriteAllowed(struct VDriveParent *parent, const struct IORequest *io,
                             uint64_t offset, uint64_t length)
{
    (void)parent;
    (void)io;
    (void)offset;
    (void)length;
    return TRUE;
}
