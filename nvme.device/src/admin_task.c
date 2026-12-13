// SPDX-License-Identifier: GPL-2.0-only
/*
 * admin_task.c — long-lived AdminWorker task.
 *
 * The unit task (ctrl->unit_task) drains the data plane: IRQ -> CQ drain,
 * IOStdReq dispatch, watchdog, controller reset.  It must NEVER call
 * nvme_submit_sync_cmd or nvme_wait_freeze — those Wait() on completions
 * that only the unit task itself can deliver, so a self-call deadlocks.
 *
 * AdminWorker is the second permanent thread per controller and hosts
 * everything that needs blocking sync admin I/O:
 *   - NVMe passthrough (NSCMD_NVME_*_PASS), as messages in adminPort:
 *     freeze (if CSE), submit_sync, unfreeze, ReplyMsg.
 *   - The jobs in enum nvme_admin_work, asked for with nvme_admin_queue():
 *     namespace rescan, firmware activation polling, the Ctrl-Amiga-Amiga
 *     shutdown, the drive's clock and its Host Memory Buffer after a reset.
 *
 * A job is a bit in ctrl->admin_work plus one shared work signal, not a
 * message: it carries nothing and needs no reply, and a job asked for twice
 * before it starts must run once, which a bit gives for free.
 *
 * Lifecycle: drv_task_spawn at probe (after the unit task's), drv_task_join
 * at teardown (before the unit task's, see below).
 *
 * Stop order matters: stopping the unit task first leaves AdminWorker
 * blocked waiting on a completion that will never arrive.  AdminWorker
 * MUST be joined first.
 */
#ifdef __INTELLISENSE__
#include <clib/exec_protos.h>
#else
#define __NOLIBBASE__
#define EXEC_BASE_NAME SysBase /* a local in every function, from its context's sysBase */
#include <proto/exec.h>
#endif

#include <dos/dos.h> /* SIGBREAKF_CTRL_F / SIGBREAKF_CTRL_C */

#include "device.h"             /* AdminWorker proto, ProcessCommand, NVMeController */
#include "nvme/nvme_ctrl.h"     /* struct NVMeController, NVME_CTRL_* flags */
#include "nvme/nvme_admin.h"    /* nvme_configure_timestamp */
#include "nvme/nvme_fw.h"       /* nvme_fw_act_work */
#include "nvme/nvme_hmb.h"      /* nvme_restore_host_mem */
#include "nvme/nvme_passthru.h" /* nvme_passthru_process */
#include "nvme/nvme_probe.h"    /* nvme_ctrl_reset_shutdown */
#include "nvme/nvme_scan.h"     /* nvme_scan_namespaces */

void nvme_admin_wake(struct NVMeController *ctrl)
{
    struct ExecBase *SysBase = ctrl->sysBase;

    /* AdminWorker clears admin_task before it exits, and under Forbid() it
     * cannot run between the look and the Signal(): a task found here still
     * exists. */
    Forbid();
    if (ctrl->admin_task)
        Signal(ctrl->admin_task, 1UL << ctrl->work_signal);
    Permit();
}

void nvme_admin_queue(struct NVMeController *ctrl, enum nvme_admin_work work)
{
    set_bit(work, &ctrl->admin_work);
    nvme_admin_wake(ctrl);
}

/*
 * admin_passthru_drain - serve the passthrough requests in adminPort.
 *
 * Not while the admin queue is quiesced (e.g. during a controller reset): the
 * requests then stay in the port, and nvme_unquiesce_admin_queue() wakes
 * AdminWorker to serve them.
 */
static void admin_passthru_drain(struct NVMeController *ctrl)
{
    struct ExecBase *SysBase = ctrl->sysBase;

    if (test_bit(NVME_CTRL_ADMIN_Q_STOPPED, &ctrl->flags))
        return;
    struct IOStdReq *io;
    while ((io = (struct IOStdReq *)GetMsg(ctrl->adminPort)))
        nvme_passthru_process(ctrl, io);
}

/*
 * admin_dispatch - do what one wakeup of AdminWorker found.
 *
 * Each job asked for through nvme_admin_queue(), once however often it was
 * asked: the Host Memory Buffer, which a controller reset asks to have handed
 * back (nvme_reset_finish), first, ahead of the rescan; a
 * namespace scan; the end of a firmware activation; the Ctrl-Amiga-Amiga
 * shutdown, which the unit task asks for once the filesystems' last I/O is
 * done (nvme_reset_warn_tick); the drive's clock, which it asks for once the
 * Amiga clock is set (nvme_timestamp_tick).  Passthrough requests are served
 * on every wakeup, before the shutdown.
 */
static void admin_dispatch(struct NVMeController *ctrl)
{
    /* Not while another reset rebuilds the queues: its nvme_reset_finish
     * asks again. */
    if (test_and_clear_bit(NVME_ADMIN_HOST_MEM, &ctrl->admin_work) &&
        nvme_ctrl_state(ctrl) == NVME_CTRL_LIVE)
        nvme_restore_host_mem(ctrl);

    if (test_and_clear_bit(NVME_ADMIN_SCAN, &ctrl->admin_work))
        nvme_scan_namespaces(ctrl);

    if (test_and_clear_bit(NVME_ADMIN_FW_ACT, &ctrl->admin_work))
        nvme_fw_act_work(ctrl);

    admin_passthru_drain(ctrl);

    if (test_and_clear_bit(NVME_ADMIN_SHUTDOWN, &ctrl->admin_work))
    {
        nvme_ctrl_reset_shutdown(ctrl);
        nvme_device_reset_ctrl_done(ctrl->device);
    }

    /* Not while a reset rebuilds the queues: nvme_reset_finish marks the
     * clock pending again, and the unit task asks once more. */
    if (test_and_clear_bit(NVME_ADMIN_TIMESTAMP, &ctrl->admin_work) &&
        nvme_ctrl_state(ctrl) == NVME_CTRL_LIVE)
        nvme_configure_timestamp(ctrl);
}

/*
 * AdminWorker - body of the per-controller admin task.
 *
 * Creates ctrl->adminPort and the work signal, then waits for either and
 * runs admin_dispatch() on every wakeup. Exits on CTRL_C from drv_task_join,
 * clearing ctrl->admin_task so the joiner can poll.
 *
 * Spawned via drv_task_spawn(SysBase, ctrl, AdminWorker, ...) at probe time.
 */
void AdminWorker(struct NVMeController *ctrl, struct Task *parent)
{
    struct ExecBase *SysBase = ctrl->sysBase;
    KprintfT("[nvme] AdminWorker: ctrl=%lx parent=%lx\n",
             (ULONG)ctrl, (ULONG)parent);

    ctrl->adminPort = CreateMsgPort();
    if (!ctrl->adminPort)
    {
        Kprintf("[nvme] %s: failed to create admin port\n", __func__);
        goto fail;
    }

    ctrl->work_signal = AllocSignal(-1);
    if (ctrl->work_signal == -1)
    {
        Kprintf("[nvme] %s: failed to allocate the work signal\n", __func__);
        goto free_admin_port;
    }

    ctrl->admin_task = FindTask(NULL);
    Signal(parent, SIGBREAKF_CTRL_F);

    KprintfT("[nvme] %s: admin worker running (port=%lx)\n",
            __func__, (ULONG)ctrl->adminPort);

    const ULONG waitMask = (1UL << ctrl->adminPort->mp_SigBit) | (1UL << ctrl->work_signal) |
                           SIGBREAKF_CTRL_C;
    ULONG sigset;

    do
    {
        sigset = Wait(waitMask);
        admin_dispatch(ctrl);
    } while ((sigset & SIGBREAKF_CTRL_C) == 0);

    Kprintf("[nvme] %s: admin worker stopping\n", __func__);

    FreeSignal(ctrl->work_signal);
free_admin_port:
    DeleteMsgPort(ctrl->adminPort);
    ctrl->adminPort = NULL;
fail:
    ctrl->admin_task = NULL;
    Signal(parent, SIGBREAKF_CTRL_C);
    return;
}
