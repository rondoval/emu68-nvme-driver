// SPDX-License-Identifier: GPL-2.0-only
#ifdef __INTELLISENSE__
#include <clib/exec_protos.h>
#include <clib/timer_protos.h>
#else
#define __NOLIBBASE__
#define EXEC_BASE_NAME SysBase /* a local in every function, from its context's sysBase */
#include <proto/exec.h>
#include <proto/timer.h>
#endif

#include <dos/dos.h>
#include <exec/errors.h>
#include <exec/io.h>
#include <minlist.h>

#include "device.h"
#include <driver_task.h>  /* drv_task_join (UnitTask/AdminWorker teardown) */
#include <drv_timer.h>
#include "nvme/nvme_ctrl.h"  /* struct NVMeController, nvme_ctrl_state */
#include "nvme/nvme_completion.h" /* struct nvme_io_context (stalled re-pump) */
#include "nvme/nvme_io.h"    /* NVME_IO_ASYNC, nvme_io_context_pump/_finish */
#include "nvme/nvme_probe.h" /* nvme_reset_controller */
#include "nvme/nvme_queue.h" /* nvme_process_completions, nvme_tick_watchdog */

/* Request an asynchronous controller reset from whichever path noticed
 * the fault; the unit task consumes reset_signal in its Wait() loop. */
int nvme_reset_ctrl(struct NVMeController *ctrl)
{
    struct ExecBase *SysBase = ctrl->sysBase;
    struct NVMeController *ac = ctrl ? ctrl : NULL;

    if (!ac || !ac->unit_task)
    {
        Kprintf("[nvme] reset_ctrl: no task to signal\n");
        return -1;
    }

    Signal(ac->unit_task, 1UL << ac->reset_signal);
    return 0;
}

/*
 * nvme_drain_msgport - dispatch queued I/O under I/O-queue back-pressure.
 *
 * The I/O queue holds at most ctrl->io_max_inflight commands (one under
 * NVME_QUIRK_QDEPTH_ONE); beyond that, nvme_alloc_cid would fail and the
 * client would see IOERR_UNITBUSY.  Instead we serialize: I/O-queue commands
 * that don't fit are stashed on ctrl->io_pending (FIFO) and resubmitted as
 * completions free slots.  Called at the end of every unit-task loop pass —
 * after completions are reaped — so a freed slot is immediately refilled.
 *
 * While quiesced/frozen nothing is dispatched; messages and stashed I/O wait
 * in place until nvme_unquiesce_io_queues / nvme_unfreeze re-signal us.
 */
static void nvme_drain_msgport(struct NVMeController *ctrl)
{
    struct ExecBase *SysBase = ctrl->sysBase;
    if (test_bit(NVME_CTRL_STOPPED, &ctrl->flags) ||
        test_bit(NVME_CTRL_FROZEN, &ctrl->flags))
        return;

    struct List *pending = (struct List *)&ctrl->io_pending;

    /* Batch the I/O-queue SQ-tail doorbell: every ProcessCommand below that
     * reaches nvme_submit_io defers its doorbell, and the single _end commits
     * once for the whole drain pass (one doorbell instead of one per command). */
    nvme_sq_batch_begin(&ctrl->io_q);

    /* 0. Re-pump parked chunked contexts first: they were admitted before
     * the queue filled, so they outrank stashed and new I/O.  A context
     * that immediately re-parks itself means slots are still tight. */
    while (ctrl->io_q.inflight_count < ctrl->io_max_inflight)
    {
        struct nvme_io_context *ctx =
            (struct nvme_io_context *)RemHead((struct List *)&ctrl->ctx_stalled);
        if (!ctx)
            break;
        ctx->stalled = FALSE;
        BYTE err = nvme_io_context_pump(ctx);
        if (ctx->stalled)
            break;
        /* A synchronous setup error with nothing in flight has no CQE to
         * finish the request — do it here. */
        if (err != NVME_IO_ASYNC && ctx->inflight == 0)
            nvme_io_context_finish(ctx);
    }

    /* 1. Resubmit stashed I/O first (FIFO) while the queue has room. */
    while (ctrl->io_q.inflight_count < ctrl->io_max_inflight)
    {
        struct IOStdReq *io = (struct IOStdReq *)RemHead(pending);
        if (!io)
            break;
        ProcessCommand(io);
    }

    /* 2. Drain newly arrived messages.  An I/O-queue command is stashed
     * (FIFO) when the queue is full or earlier I/O is still waiting, so
     * ordering is preserved; control commands always pass straight through. */
    struct IOStdReq *io;
    while ((io = (struct IOStdReq *)GetMsg(ctrl->msgPort)))
    {
        ctrl->io_activity++; /* nvme_reset_warn_tick: the filesystems are still flushing */
#ifdef PROFILE
        if (ctrl->reply_stamp != 0)
        {
            PERF_ADD(&ctrl->perf, NP_CLIENT, ctrl->reply_stamp);
            ctrl->reply_stamp = 0;
        }
#endif
        if (io->io_Command != CMD_INTERNAL_ABORT_REQUEST &&
            (ctrl->io_q.inflight_count >= ctrl->io_max_inflight ||
             !IsListEmpty(pending)))
            AddTail(pending, (struct Node *)io);
        else
        {
            PERF_T0(&ctrl->perf, t_dispatch);
            ProcessCommand(io);
            PERF_ADD(&ctrl->perf, NP_DISPATCH, t_dispatch);
        }
    }

    nvme_sq_batch_end(&ctrl->io_q);
}

/* nvme_io_idle - nothing in flight, queued, parked or waiting on msgPort. */
static BOOL nvme_io_idle(struct NVMeController *ctrl)
{
    return ctrl->io_q.inflight_count == 0 &&
           _IsMinListEmpty(&ctrl->io_pending) &&
           _IsMinListEmpty(&ctrl->ctx_stalled) &&
           _IsMinListEmpty(&ctrl->retry_list) &&
           IsMsgPortEmpty(ctrl->msgPort);
}

/*
 * nvme_reset_warn_tick - drain one controller after Ctrl-Amiga-Amiga.
 *
 * Called on every unit-task tick.  Once the keyboard reset handler has set
 * base->resetWarned (nvme_device_reset_defer), the filesystems on this
 * controller still flush through it: PFS3, for one, writes its pending
 * data, then CMD_UPDATE and TD_MOTOR, then reports done itself.  This task
 * keeps serving them and asks AdminWorker to shut the controller down once
 * its I/O has been idle for NVME_RESET_IDLE_MS, or NVME_RESET_DEADLINE_MS
 * after the warning at the latest, which leaves the shutdown time inside
 * the keyboard's 10 s.
 */
static void nvme_reset_warn_tick(struct NVMeController *ctrl)
{
    const u16 idle_ticks = NVME_RESET_IDLE_MS / UNIT_TASK_POLL_DELAY_MS;
    const u16 deadline_ticks = NVME_RESET_DEADLINE_MS / UNIT_TASK_POLL_DELAY_MS;

    if (!ctrl->device->resetWarned || ctrl->reset_phase == NVME_RESET_SHUTDOWN)
        return;

    if (ctrl->reset_phase == NVME_RESET_NONE)
    {
        ctrl->reset_phase = NVME_RESET_DRAINING;
        ctrl->reset_ticks = 0;
        ctrl->reset_idle_ticks = 0;
        ctrl->reset_activity = ctrl->io_activity;
        return;
    }

    ctrl->reset_ticks++;
    if (ctrl->io_activity != ctrl->reset_activity || !nvme_io_idle(ctrl))
        ctrl->reset_idle_ticks = 0;
    else
        ctrl->reset_idle_ticks++;
    ctrl->reset_activity = ctrl->io_activity;

    if (ctrl->reset_idle_ticks >= idle_ticks || ctrl->reset_ticks >= deadline_ticks)
    {
        Kprintf("[nvme] %s: %s after %lu ms, shutting down\n", __func__,
                ctrl->reset_idle_ticks >= idle_ticks ? "idle" : "deadline",
                (ULONG)ctrl->reset_ticks * UNIT_TASK_POLL_DELAY_MS);
        ctrl->reset_phase = NVME_RESET_SHUTDOWN;
        nvme_admin_queue(ctrl, NVME_ADMIN_SHUTDOWN);
    }
}

/*
 * nvme_timestamp_tick - have the drive's clock set once the Amiga's is.
 *
 * Called on every unit-task tick.  nvme_configure_timestamp() leaves the
 * drive's clock pending while the Amiga clock still counts from 1978, and
 * a controller reset zeroes it (nvme_reset_finish).  Every
 * NVME_TIMESTAMP_CHECK_MS this looks at the system time; once it is set,
 * AdminWorker sets the drive's clock: the Set Features is one this task
 * must not wait for.  A clock that is never set costs one look every
 * NVME_TIMESTAMP_CHECK_MS.
 *
 * @ctrl:      the controller
 * @TimerBase: the unit task's open timer.device
 */
static void nvme_timestamp_tick(struct NVMeController *ctrl, struct Device *TimerBase)
{
    const u16 check_ticks = NVME_TIMESTAMP_CHECK_MS / UNIT_TASK_POLL_DELAY_MS;

    if (!ctrl->timestamp_pending || ++ctrl->timestamp_ticks < check_ticks)
        return;

    ctrl->timestamp_ticks = 0;
    if (nvme_clock_is_set(TimerBase))
        nvme_admin_queue(ctrl, NVME_ADMIN_TIMESTAMP);
}

/*
 * Polled mode's look for completions (unit task only).  Without an interrupt
 * the unit task checks the completion queues on this timer while work is in
 * flight, separately from its housekeeping tick, which keeps its period.
 */
struct nvme_poll
{
    struct drv_timer timer; /* opened by the first look polled mode needs */
    ULONG interval_us;      /* delay of the next look */
    UWORD empty_looks;      /* looks in a row that found nothing, counted up to
                             * NVME_POLL_MIN_LOOKS */
    BOOL armed;             /* a look is pending on the timer */
    BOOL open_tried;        /* nvme_poll_schedule tried to open the timer */
};

/*
 * nvme_poll_needed - is there work polled mode must look for?
 *
 * Anything in flight on the I/O queue, or on the admin queue beyond its Async
 * Event Requests.  An AER waits for an event and may never complete: polling
 * for it would keep the timer running for good.  Its events are still found,
 * by the look on every unit-task tick.
 *
 * @ctrl: the controller
 *
 * Return: TRUE while the poll timer should run.
 */
static BOOL nvme_poll_needed(const struct NVMeController *ctrl)
{
    return ctrl->io_q.inflight_count > 0 ||
           ctrl->admin_q.inflight_count > ctrl->aer_inflight;
}

/*
 * nvme_poll_fired - the poll timer expired: look for completions.
 *
 * A look that finds completions keeps the shortest interval for the next.
 * After NVME_POLL_MIN_LOOKS looks in a row that find none, each further one
 * doubles it, up to NVME_POLL_MAX_US, so a long transfer is not looked at
 * every NVME_POLL_MIN_US.
 *
 * @ctrl: the controller
 * @poll: the unit task's poll state
 */
static void nvme_poll_fired(struct NVMeController *ctrl, struct nvme_poll *poll)
{
    drv_timer_consume(&poll->timer);
    poll->armed = FALSE;

    if (!ctrl->polled_mode)
        return;

    if (nvme_process_completions(ctrl) > 0)
    {
        poll->interval_us = NVME_POLL_MIN_US;
        poll->empty_looks = 0;
        return;
    }

    if (poll->empty_looks < NVME_POLL_MIN_LOOKS)
        poll->empty_looks++;
    if (poll->empty_looks < NVME_POLL_MIN_LOOKS)
        return;

    if (poll->interval_us < NVME_POLL_MAX_US / 2)
        poll->interval_us *= 2;
    else
        poll->interval_us = NVME_POLL_MAX_US;
}

/*
 * nvme_poll_schedule - arm the next look, at the end of a unit-task pass.
 *
 * Called after the pass has reaped and dispatched, so what it submitted is
 * counted.  With nothing to look for, the interval goes back to the minimum:
 * the next burst starts with a quick look.
 *
 * @ctrl: the controller
 * @poll: the unit task's poll state
 */
static void nvme_poll_schedule(struct NVMeController *ctrl, struct nvme_poll *poll)
{
    if (!ctrl->polled_mode || !nvme_poll_needed(ctrl))
    {
        poll->interval_us = NVME_POLL_MIN_US;
        poll->empty_looks = 0;
        return;
    }

    if (poll->armed)
        return;

    /* Opened on first use, as a controller with an interrupt never needs it.
     * Without it the tick still looks, every UNIT_TASK_POLL_DELAY_MS. */
    if (!poll->open_tried)
    {
        poll->open_tried = TRUE;
        if (!drv_timer_open(&poll->timer, ctrl->sysBase))
            Kprintf("[nvme] %s: failed to open timer.device; looking on the tick only\n",
                    __func__);
    }
    if (!poll->timer.req)
        return;

    drv_timer_arm_us(&poll->timer, poll->interval_us);
    poll->armed = TRUE;
}

/*
 * UnitTask - per-controller task body.
 *
 * Initialises ctrl->msgPort (the shared I/O port for all namespaces on
 * this controller) and ctrl->irq_signal, then enters the main wait loop.
 *
 * Signals parent with SIGBREAKF_CTRL_F on successful startup or
 * SIGBREAKF_CTRL_C on failure so drv_task_spawn() can detect both cases.
 */
void UnitTask(struct NVMeController *ctrl, struct Task *parent)
{
    struct ExecBase *SysBase = ctrl->sysBase;
    /* Retry queue used by nvme_retry_req for CRDT-deferred resubmits */
    _NewMinList(&ctrl->retry_list);
    /* Back-pressure FIFO for I/O the full I/O queue can't accept yet */
    _NewMinList(&ctrl->io_pending);
    /* Chunked contexts parked under tag/SQ pressure (see nvme_drain_msgport) */
    _NewMinList(&ctrl->ctx_stalled);
    ctrl->msgPort = CreateMsgPort();
    if (!ctrl->msgPort)
    {
        Kprintf("[nvme] %s: failed to create message port\n", __func__);
        goto fail;
    }

    ctrl->irq_signal = AllocSignal(-1);
    if (ctrl->irq_signal == -1)
    {
        Kprintf("[nvme] %s: failed to allocate IRQ signal\n", __func__);
        goto free_msg_port;
    }

    ctrl->reset_signal = AllocSignal(-1);
    if (ctrl->reset_signal == -1)
    {
        Kprintf("[nvme] %s: failed to allocate reset signal\n", __func__);
        goto free_irq_signal;
    }

    // Create a watchdog timer to check for command timeouts
    struct drv_timer tick;
    if (!drv_timer_open(&tick, SysBase))
    {
        Kprintf("[nvme] %s: failed to open timer.device\n", __func__);
        goto free_reset_signal;
    }
    drv_timer_arm_ms(&tick, UNIT_TASK_POLL_DELAY_MS);

    /* Polled mode's timer: opened and armed by nvme_poll_schedule while work
     * is in flight, never with an interrupt. */
    struct nvme_poll poll = {.interval_us = NVME_POLL_MIN_US};

    ctrl->unit_task = FindTask(NULL);
    Signal(parent, SIGBREAKF_CTRL_F); /* signal success */

    KprintfT("[nvme] %s: controller task running (bar0=%lx)\n", __func__, (ULONG)ctrl->bar0);

    ULONG waitMask = (1UL << ctrl->msgPort->mp_SigBit) |
                     drv_timer_sigmask(&tick) |
                     (1UL << ctrl->irq_signal) |
                     (1UL << ctrl->reset_signal) |
                     SIGBREAKF_CTRL_C;
    ULONG sigset;

    do
    {
        /* The poll timer's signal joins once it is open (0 until then) */
        sigset = Wait(waitMask | drv_timer_sigmask(&poll.timer));

        /* From the ISR, or in polled mode another task's submission
         * (nvme_poll_kick): look now, and the pass schedules the polling. */
        if (sigset & (1UL << ctrl->irq_signal))
        {
#ifdef PROFILE
            if (ctrl->irq_stamp != 0)
            {
                PERF_ADD(&ctrl->perf, NP_WAKE, ctrl->irq_stamp);
                ctrl->irq_stamp = 0;
            }
#endif
            PERF_T0(&ctrl->perf, t_drain);
            u32 cqes = nvme_process_completions(ctrl);
            PERF_ADD(&ctrl->perf, NP_DRAIN, t_drain);
            PERF_HIST_ADD(&ctrl->cqe_per_wake, cqes);
            (void)cqes; /* only the histogram reads it */
            nvme_int_rearm(ctrl);
        }

        if (sigset & drv_timer_sigmask(&poll.timer))
            nvme_poll_fired(ctrl, &poll);

        if (sigset & (1UL << ctrl->reset_signal))
        {
            /* Coalesce any further reset requests that arrived while
             * we were processing other signals: clear the bit so a
             * single reset cycle handles the burst. */
            SetSignal(0, 1UL << ctrl->reset_signal);
            nvme_reset_controller(ctrl);
        }

        if (sigset & drv_timer_sigmask(&tick))
        {
            drv_timer_consume(&tick);

            /* Polled: look on every tick too.  That finds AER events, which
             * nvme_poll_needed leaves out, and comes before the watchdog, so
             * a command that has finished never counts as timed out. */
            if (ctrl->polled_mode)
                (void)nvme_process_completions(ctrl);

            nvme_tick_watchdog(ctrl);
            nvme_reset_warn_tick(ctrl);
            nvme_timestamp_tick(ctrl, tick.req->tr_node.io_Device);
#ifdef PROFILE
            if (++ctrl->perf_ticks >= 2000 / UNIT_TASK_POLL_DELAY_MS)
            {
                ctrl->perf_ticks = 0;
                perf_report(&ctrl->perf);
                perf_hist_report(&ctrl->cqe_per_wake);
            }
#endif

            drv_timer_arm_ms(&tick, UNIT_TASK_POLL_DELAY_MS);
        }

        /* Dispatch queued I/O last — after completions are reaped — so a
         * just-freed I/O-queue slot is refilled the same pass.  Handles
         * new msgPort traffic and resubmits stashed (back-pressured) I/O.
         * Skipped on the stopping pass: we're about to tear down. */
        if (!(sigset & SIGBREAKF_CTRL_C))
        {
            nvme_drain_msgport(ctrl);
            nvme_poll_schedule(ctrl, &poll);
        }

        if (sigset & SIGBREAKF_CTRL_C)
        {
            Kprintf("[nvme] %s: controller task stopping\n", __func__);
            drv_timer_cancel(&tick);
            if (poll.armed)
                drv_timer_cancel(&poll.timer);
        }

    } while ((sigset & SIGBREAKF_CTRL_C) == 0);

    /* Fail any I/O still held for back-pressure: the task is exiting and the
     * controller is being torn down, so reply rather than leak the requests.
     * (Control commands never enter io_pending, so every node here is a
     * client IOStdReq safe to ReplyMsg.) */
    {
        struct IOStdReq *pio;
        while ((pio = (struct IOStdReq *)RemHead((struct List *)&ctrl->io_pending)))
        {
            nvme_io_finish(pio, IOERR_ABORTED, 0);
            nvme_reply(ctrl->device, pio);
        }

        /* Likewise for parked chunked contexts: nothing is in flight for
         * them, so _finish replies the originating IOStdReq and frees. */
        struct nvme_io_context *sctx;
        while ((sctx = (struct nvme_io_context *)RemHead((struct List *)&ctrl->ctx_stalled)))
        {
            sctx->stalled = FALSE;
            sctx->first_error = IOERR_ABORTED;
            nvme_io_context_finish(sctx);
        }
    }

    drv_timer_close(&poll.timer);
    drv_timer_close(&tick);
free_reset_signal:
    FreeSignal(ctrl->reset_signal);
free_irq_signal:
    FreeSignal(ctrl->irq_signal);
free_msg_port:
    DeleteMsgPort(ctrl->msgPort);
    ctrl->msgPort = NULL;
    /* drv_task_exit clears the liveness slot first (drv_task_join polls it),
     * then reports CTRL_F for a task that ran / CTRL_C for one that never got
     * to its loop. */
    drv_task_exit(SysBase, &ctrl->unit_task, parent, ctrl->unit_task != NULL);
    return;

fail:
    drv_task_exit(SysBase, &ctrl->unit_task, parent, FALSE);
}
