// SPDX-License-Identifier: GPL-2.0-only
/*
 * nvme_probe.c — controller-level bringup.
 *
 * controller is brought up exactly once at device-init time and stays
 * enabled until expunge.  Namespaces are enumerated via Identify NS
 * List (or sequential fallback) during probe; each found NSID gets a
 * NVMeUnit allocated by the nvme_alloc_nvmeunit callback that
 * core.c::nvme_alloc_ns calls.
 */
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

#include <libraries/pci_constants.h>
#include <libraries/openpci.h>
#include <libraries/pcie.h> /* PRM_DMAOffset, PRM_DMAWindow */
#include <libraries/pcitags.h>
#include <utility/tagitem.h>

#include <minlist.h>
#include <devtree.h> /* struct dt_dma_window */
#include <errors.h> /* ENODEV */
#include <timing.h> /* get_time, delay_us, delay_ms, time_deadline_passed */

#include <nvme/nvme_completion.h>
#include <device.h>          /* NVMeController/NVMeDevice/NVMeUnit, ERR_*, UnitTask, nvme_int_* */
#include <config.h>          /* STACK_SIZE, UNIT_TASK_PRIORITY */
#include <driver_task.h>     /* drv_task_spawn / drv_task_join */
#include <nvme/nvme_admin.h> /* nvme_configure_timestamp, nvme_configure_host_options */
#include <nvme/nvme_aen.h>   /* nvme_enable_aen, nvme_submit_aer */
#include <nvme/nvme_ctrl.h>  /* nvme_admin_ctrl, nvme_change_ctrl_state, nvme_init_identify */
#include <nvme/nvme_hmb.h>
#include <nvme/nvme_probe.h>
#include <nvme/nvme_queue.h>  /* nvme_setup_admin_queue, nvme_setup_io_queue, nvme_unquiesce_io_queues */
#include <nvme/nvme_quirks.h> /* nvme_lookup_quirks */
#include <nvme/nvme_scan.h>   /* nvme_scan_namespaces */

/* [nvme] perf slot names - rodata; order matches enum NVMeProfSlot. */
static const char *const nvme_perf_names[NP_SLOT_COUNT] = {
    "submit", "drain", "wake", "dispatch", "cmd", "client",
};

/* Completions one interrupt drains: 1 = no coalescing at all. */
static const u32 nvme_cqe_per_wake_bounds[NVME_CQE_PER_WAKE_BOUNDS] = {
    0, 1, 2, 4, 8, 16, 32,
};

/* NVMe PCI class code: Mass Storage / NVM Express (base 0x01, sub 0x08, prog-if 0x02) */
#define NVME_PCI_CLASS 0x010802UL

/* ------------------------------------------------------------------ */
/* HW init / shutdown (moved from src/unit.c)                          */
/* ------------------------------------------------------------------ */

static BOOL nvme_pci_is_supported(struct Library *pcielibBase, struct pci_dev *pd)
{
    KprintfT("[nvme] pci_is_supported: pd=%lx vendor=%04lx device=%04lx\n",
             (ULONG)pd, (ULONG)pd->vendor, (ULONG)pd->device);
    if (pd->vendor == 0xFFFFU && pd->device == 0xFFFFU)
    {
        Kprintf("[nvme] %s: device not responding\n", __func__);
        return FALSE;
    }

    (void)pcielibBase;
    return TRUE;
}

/**
 * hw_init() - Claim the PCIe board, map BAR0 and learn which RAM the drive reaches, and where.
 * @ctrl: the controller, its pci_dev set; dma_offset and dma_ctx are filled in
 *
 * Return: ERR_NO_ERROR, or ERR_CONTROLLER_ERROR with the board not claimed.
 */
static s32 hw_init(struct NVMeController *ctrl)
{
    struct Library *pcielibBase = ctrl->device->pcieBase;
    struct pci_dev *pd = ctrl->pci_dev;

    KprintfT("[nvme] hw_init: ctrl=%lx pd=%lx\n", (ULONG)ctrl, (ULONG)pd);

    if (!nvme_pci_is_supported(pcielibBase, pd))
        return ERR_CONTROLLER_ERROR;

    /* The owner is a Node that lives as long as the claim and names the
     * driver: the device base, not the task that happened to open us first */
    if (!SetBoardAttrs(pd, PRM_BoardOwner, (ULONG)&ctrl->device->device.dd_Library.lib_Node, TAG_DONE))
    {
        Kprintf("[nvme] %s: board already owned\n", __func__);
        return ERR_CONTROLLER_ERROR;
    }
    if (!pd->base_address[0])
    {
        Kprintf("[nvme] %s: BAR0 not mapped\n", __func__);
        SetBoardAttrs(pd, PRM_BoardOwner, 0UL, TAG_DONE);
        return ERR_CONTROLLER_ERROR;
    }

    /* A pcie.library that does not know the tags leaves the window as it is: all RAM, at its 68k addresses */
    struct dt_dma_window window = DT_DMA_WINDOW_ALL;
    GetBoardAttrs(pd, PRM_DMAOffset, (ULONG)&window.offset, PRM_DMAWindow, (ULONG)&window.start, TAG_DONE);
    ctrl->dma_offset = window.offset;

    /* dmaPool and nvme_needs_bounce() go by dma_ctx, so after this neither knows RAM the drive does not reach.
     * With no device tree dma_mem_init() finds none. */
    dma_mem_init(&ctrl->dma_ctx, ctrl->sysBase);
    if (!dma_mem_limit(&ctrl->dma_ctx, &window, DMA_BUS_64BIT))
    {
        Kprintf("[nvme] %s: the drive reaches no RAM\n", __func__);
        SetBoardAttrs(pd, PRM_BoardOwner, 0UL, TAG_DONE);
        return ERR_CONTROLLER_ERROR;
    }

    pci_set_master(pd);
    ctrl->bar0 = (volatile void *)(ULONG)pd->base_address[0];
    KprintfT("[nvme] %s: BAR0=%lx dma_offset=0x%lx%08lx\n", __func__, (ULONG)ctrl->bar0,
             u64_hi32(ctrl->dma_offset), u64_lo32(ctrl->dma_offset));
    return ERR_NO_ERROR;
}

/*
 * hw_release - undo hw_init(): give up ownership of the PCIe board and
 * forget BAR0.  The controller itself is left as it is.
 *
 * @ctrl: the controller
 */
static void hw_release(struct NVMeController *ctrl)
{
    struct Library *pcielibBase = ctrl->device->pcieBase;
    KprintfT("[nvme] hw_release: ctrl=%lx pd=%lx\n",
             (ULONG)ctrl, (ULONG)ctrl->pci_dev);
    if (pcielibBase && ctrl->pci_dev)
        SetBoardAttrs(ctrl->pci_dev, PRM_BoardOwner, 0UL, TAG_DONE);
    ctrl->bar0 = NULL;
}

/* ------------------------------------------------------------------ */
/* Controller lifecycle primitives (moved from core.c)                 */
/* ------------------------------------------------------------------ */

/*
 * nvme_wait_ready - poll CSTS until a masked field reaches an expected value
 *
 * Spins reading NVME_REG_CSTS at 1 ms intervals until (csts & mask) == val,
 * the @timeout expires, or the register reads all-Fs (device removed).
 * Used by nvme_enable_ctrl() and nvme_disable_ctrl() to wait for CSTS.RDY,
 * and by nvme_shutdown_ctrl() to wait for shutdown completion.
 *
 * @ctrl:    controller to poll
 * @mask:    bit mask to apply to CSTS before comparison
 * @val:     expected value after masking
 * @timeout: timeout in seconds (matches NVMe CAP.TO encoding)
 * @op:      human-readable operation name for the error message
 * Returns: 0 on success, -ENODEV on timeout / device removal
 */
static int nvme_wait_ready(struct NVMeController *ctrl, u32 mask, u32 val,
                           u32 timeout, const char *op)
{
#ifndef DEBUG
    (void)op; /* only referenced by debug logging */
#endif
    u32 start_us = get_time(&ctrl->clock);
    u32 deadline_us = start_us + timeout * 1000000U;
    int polls = 0;
#ifndef TRACE
    (void)polls; /* only referenced by trace-tier logging below */
#endif

    KprintfT("[nvme] wait_ready(%s): mask=%08lx val=%08lx timeout=%lu s\n",
             op, (ULONG)mask, (ULONG)val, (ULONG)timeout);

    for (;;)
    {
        u32 csts = nvme_reg_read32(ctrl, NVME_REG_CSTS);
        polls++;
        if (csts == ~0U)
        {
            Kprintf("[nvme] wait_ready(%s): CSTS=~0 — device gone\n", op);
            return -ENODEV;
        }
        if ((csts & mask) == val)
        {
            KprintfT("[nvme] wait_ready(%s): OK CSTS=%08lx after %ld polls / %lu ms\n",
                     op, (ULONG)csts, (LONG)polls,
                     (ULONG)((get_time(&ctrl->clock) - start_us) / 1000U));
            return 0;
        }

        delay_ms(&ctrl->clock, 1);
        if (time_deadline_passed(get_time(&ctrl->clock), deadline_us))
        {
            Kprintf("[nvme] %s: Device not ready; aborting %s, CSTS=%08lx after %lu ms\n",
                    __func__, op, (ULONG)csts,
                    (ULONG)((get_time(&ctrl->clock) - start_us) / 1000U));
            return -ENODEV;
        }
    }
}

static int nvme_init_ctrl(struct NVMeController *ctrl, unsigned long quirks)
{
    struct ExecBase *SysBase = ctrl->sysBase;
    ctrl->state = NVME_CTRL_NEW;
    _NewMinList(&ctrl->namespaces);
    InitSemaphore(&ctrl->scan_lock);
    ctrl->quirks = quirks;
    nvme_scsi_identity_update(ctrl); /* the placeholders, until Identify Controller */
    return 0;
}

/*
 * Initialize the cached copies of the Identify data and various controller
 * register in our nvme_ctrl structure.  This should be called as soon as
 * the admin queue is fully up and running.
 */
static int nvme_init_ctrl_finish(struct NVMeController *ctrl, BOOL was_suspended)
{
    int ret;
    (void)was_suspended;

    ctrl->vs = nvme_reg_read32(ctrl, NVME_REG_VS);

    ctrl->sqsize = (u16)((NVME_CAP_MQES(ctrl->cap) < (u32)ctrl->sqsize) ? NVME_CAP_MQES(ctrl->cap) : (u32)ctrl->sqsize);

    ret = nvme_init_identify(ctrl);
    if (ret)
        return ret;

    if (nvme_admin_ctrl(ctrl))
    {
        /*
         * An admin controller has one admin queue, but no I/O queues.
         * Override queue_count so it only creates an admin queue.
         */
        Kprintf("[nvme] %s: Subsystem is an administrative controller\n",
                __func__);
        ctrl->queue_count = 1;
    }

    ret = nvme_configure_timestamp(ctrl);
    if (ret < 0)
        return ret;

    ret = nvme_configure_host_options(ctrl);
    if (ret < 0)
        return ret;

    /* Optional interrupt coalescing — no-op unless DEVICE_IRQ_COALESCE_*
     * are set non-zero.  Best-effort: a controller that rejects it must
     * not fail probe. */
    nvme_configure_irq_coalesce(ctrl);

    clear_bit(NVME_CTRL_DIRTY_CAPABILITY, &ctrl->flags);
    ctrl->identified = TRUE;

    return 0;
}

/*
 * nvme_set_io_queue_depth - size the I/O queue from CAP.MQES
 *
 * The queue holds NVME_IO_QUEUE_SIZE entries unless the controller allows
 * fewer: CAP.MQES is the largest queue it accepts, 0's based (NVMe Base 2.1
 * §3.1.4.1), and a larger Create I/O CQ or SQ fails with Invalid Queue Size.
 * The 0's based depth goes to ctrl->sqsize, which both queue setup paths read.
 * The floor is the spec's minimum, for a controller that reports MQES 0.
 *
 * @ctrl: controller whose CAP has just been read
 */
static void nvme_set_io_queue_depth(struct NVMeController *ctrl)
{
    u32 depth = NVME_CAP_MQES(ctrl->cap) + 1U;

    if (depth > NVME_IO_QUEUE_SIZE)
        depth = NVME_IO_QUEUE_SIZE;
    if (depth < NVME_MIN_IO_QUEUE_SIZE)
        depth = NVME_MIN_IO_QUEUE_SIZE;
    ctrl->sqsize = (u16)(depth - 1U);

    if (depth < NVME_IO_QUEUE_SIZE)
        Kprintf("[nvme] %s: CAP.MQES=%lu, I/O queue depth limited to %lu\n",
                __func__, (ULONG)NVME_CAP_MQES(ctrl->cap), (ULONG)depth);
}

/*
 * nvme_enable_ctrl - configure and enable an NVMe controller
 *
 * Reads CAP, validates the host page size is within the device's supported
 * range, selects the command set (CSI or NVM-only), sets CC fields (page
 * size, arbitration, entry sizes), writes CC.EN=1, then waits for CSTS.RDY.
 * Reads CRTO if the controller supports it to use the correct ready timeout.
 * Called at the start of each controller initialization or reset recovery.
 *
 * @ctrl: controller to enable
 * Returns: 0 on success, -ENODEV if page size incompatible or timeout,
 *          negative errno on register read/write failure
 */
static int nvme_enable_ctrl(struct NVMeController *ctrl)
{
    ctrl->cap = nvme_reg_read64(ctrl, NVME_REG_CAP);
    KprintfT("[nvme] enable_ctrl: CAP=%08lx%08lx\n", (u32)(ctrl->cap >> 32), (u32)ctrl->cap);
    unsigned dev_page_min = NVME_CAP_MPSMIN(ctrl->cap) + 12;

    if (NVME_CTRL_PAGE_SHIFT < dev_page_min)
    {
        Kprintf("[nvme] %s: Minimum device page size %lu too large for host (%lu)\n",
                __func__, 1 << dev_page_min, 1 << NVME_CTRL_PAGE_SHIFT);
        return -ENODEV;
    }

    if (NVME_CAP_CSS(ctrl->cap) & NVME_CAP_CSS_CSI)
        ctrl->ctrl_config = NVME_CC_CSS_CSI;
    else
        ctrl->ctrl_config = NVME_CC_CSS_NVM;

    /*
     * Setting CRIME results in CSTS.RDY before the media is ready. This
     * makes it possible for media related commands to return the error
     * NVME_SC_ADMIN_COMMAND_MEDIA_NOT_READY. Until the driver is
     * restructured to handle retries, disable CC.CRIME.
     */
    ctrl->ctrl_config &= ~(u32)NVME_CC_CRIME;

    ctrl->ctrl_config |= (NVME_CTRL_PAGE_SHIFT - 12) << NVME_CC_MPS_SHIFT;
    ctrl->ctrl_config |= NVME_CC_AMS_RR | NVME_CC_SHN_NONE;
    ctrl->ctrl_config |= NVME_CC_IOSQES | NVME_CC_IOCQES;
    nvme_reg_write32(ctrl, NVME_REG_CC, ctrl->ctrl_config);

    /* CAP value may change after initial CC write */
    ctrl->cap = nvme_reg_read64(ctrl, NVME_REG_CAP);
    nvme_set_io_queue_depth(ctrl);

    u32 timeout = NVME_CAP_TIMEOUT(ctrl->cap);
    if (ctrl->cap & NVME_CAP_CRMS_CRWMS)
    {
        u32 crto = nvme_reg_read32(ctrl, NVME_REG_CRTO);

        /*
         * CRTO should always be greater or equal to CAP.TO, but some
         * devices are known to get this wrong. Use the larger of the
         * two values.
         */
        u32 ready_timeout = NVME_CRTO_CRWMT(crto);

        if (ready_timeout < timeout)
            Kprintf("[nvme] %s: bad crto:%lx cap:%lx\n",
                    __func__, crto, ctrl->cap);
        else
            timeout = ready_timeout;
    }

    ctrl->ctrl_config |= NVME_CC_ENABLE;
    KprintfT("[nvme] enable_ctrl: writing final CC=%08lx (with CC.EN)\n", ctrl->ctrl_config);
    nvme_reg_write32(ctrl, NVME_REG_CC, ctrl->ctrl_config);
    KprintfT("[nvme] enable_ctrl: now waiting for CSTS.RDY=1, timeout=%lu s\n", (ULONG)((timeout + 1) / 2));
    return nvme_wait_ready(ctrl, NVME_CSTS_RDY, NVME_CSTS_RDY,
                           (timeout + 1) / 2, "initialisation");
}

/*
 * nvme_shutdown_ctrl - CC.SHN = normal, then wait for CSTS.SHST complete.
 *
 * @ctrl:      controller to shut down
 * @timeout_s: how long to wait: the drive's own budget (ctrl->shutdown_timeout,
 *             from RTD3E) on removal; a reset path's budget before a reset
 *             that happens regardless
 * Returns: 0 on success, -ENODEV if the controller does not finish in time
 */
static int nvme_shutdown_ctrl(struct NVMeController *ctrl, u32 timeout_s)
{
    ctrl->ctrl_config &= ~(u32)NVME_CC_SHN_MASK;
    ctrl->ctrl_config |= NVME_CC_SHN_NORMAL;

    KprintfT("[nvme] shutdown_ctrl: writing CC=%08lx, waiting up to %lu s\n",
             ctrl->ctrl_config, (ULONG)timeout_s);
    nvme_reg_write32(ctrl, NVME_REG_CC, ctrl->ctrl_config);
    return nvme_wait_ready(ctrl, NVME_CSTS_SHST_MASK, NVME_CSTS_SHST_CMPLT,
                           timeout_s, "shutdown");
}

/*
 * nvme_disable_ctrl - reset a controller: CC.EN = 0, then wait for CSTS.RDY = 0
 *
 * Applies the DELAY_BEFORE_CHK_RDY quirk if needed.  Called at bring-up,
 * on a failed enable and by a controller reset; a clean shutdown is
 * nvme_shutdown_ctrl().
 *
 * @ctrl: controller to disable
 * Returns: 0 on success, -ENODEV if the controller does not respond
 */
static int nvme_disable_ctrl(struct NVMeController *ctrl)
{
#ifdef TRACE
    u32 csts_before = nvme_reg_read32(ctrl, NVME_REG_CSTS);

    KprintfT("[nvme] disable_ctrl: CSTS_before=%08lx CC_before=%08lx\n",
             csts_before, ctrl->ctrl_config);
#endif

    ctrl->ctrl_config &= ~(u32)NVME_CC_SHN_MASK;
    ctrl->ctrl_config &= ~(u32)NVME_CC_ENABLE;

    KprintfT("[nvme] disable_ctrl: writing CC=%08lx\n", ctrl->ctrl_config);
    nvme_reg_write32(ctrl, NVME_REG_CC, ctrl->ctrl_config);

    if (ctrl->quirks & NVME_QUIRK_DELAY_BEFORE_CHK_RDY)
        delay_ms(&ctrl->clock, NVME_QUIRK_DELAY_AMOUNT);
    return nvme_wait_ready(ctrl, NVME_CSTS_RDY, 0,
                           (u32)((NVME_CAP_TIMEOUT(ctrl->cap) + 1U) / 2U), "reset");
}

/*
 * nvme_start_ctrl - arm the controller for serving I/O after the LIVE
 * transition.  Configures + posts the first AER and unquiesces the
 * I/O dispatch path.
 *
 * Called from nvme_probe_controller (initial bringup) and
 * nvme_reset_controller (reset recovery) — both immediately after
 * nvme_change_ctrl_state(NVME_CTRL_LIVE).  Each caller follows with
 * the namespace scan flavor appropriate to its task context:
 *   - probe runs on a foreign task → nvme_scan_namespaces (sync, units
 *     visible before probe returns so openLib can find them).
 *   - reset runs on the unit task  → NVME_ADMIN_SCAN (async, on
 *     AdminWorker; sync admin from the unit task deadlocks).
 *
 * NVME_CTRL_STARTED_ONCE is intentionally not set — nothing in the
 * compiled Amiga sources reads it.
 */
static void nvme_start_ctrl(struct NVMeController *ctrl)
{
    nvme_enable_aen(ctrl);
    nvme_submit_aer(ctrl);
    nvme_unquiesce_io_queues(ctrl);
}

/* ------------------------------------------------------------------ */
/* Per-controller bringup                                              */
/* ------------------------------------------------------------------ */

/*
 * nvme_probe_controller - bring a single NVMe PCIe controller fully
 * online and enumerate its namespaces.
 *
 * On any failure between the steps, the partial state is unwound and
 * a negative-ish error returned.  The controller stays brought-up on
 * success until nvme_unprobe_all() at device expunge.
 */
static s32 nvme_probe_controller(struct NVMeController *ctrl)
{
    struct ExecBase *SysBase = ctrl->sysBase;
    s32 ret;

    KprintfT("[nvme] probe_controller: ctrl=%lx pci_dev=%lx\n", (ULONG)ctrl, (ULONG)ctrl->pci_dev);

    ret = hw_init(ctrl);
    if (ret != ERR_NO_ERROR)
        return ret;

    /* DMA buffers come from the RAM hw_init() found the drive to reach; CPU-only
     * metadata uses a separate ordinary Exec pool. */
    ctrl->dmaPool = dma_pool_create(&ctrl->dma_ctx);
    ctrl->metaPool = CreatePool(MEMF_FAST | MEMF_PUBLIC, 256 * 1024, 8192);
    if (!ctrl->dmaPool || !ctrl->metaPool)
    {
        Kprintf("[nvme] %s: pool alloc failed (dma=%lx meta=%lx)\n", __func__,
                (ULONG)ctrl->dmaPool, (ULONG)ctrl->metaPool);
        dma_pool_delete(ctrl->dmaPool);
        ctrl->dmaPool = NULL;
        if (ctrl->metaPool)
        {
            DeletePool(ctrl->metaPool);
            ctrl->metaPool = NULL;
        }
        ret = ERR_ALLOC_ERROR;
        goto fail_hw;
    }

    /* Initialise the state machine (NEW), namespaces MinList, scan_lock, and seed
     * ctrl->quirks from the PCI ID table — BEFORE the slab caches (so
     * NVME_QUIRK_DMAPOOL_ALIGN_512 can steer the small-pool alignment), the task
     * spawns, and nvme_int_enable (so NVME_QUIRK_BROKEN_MSI can steer interrupt
     * setup). */
    nvme_init_ctrl(ctrl, nvme_lookup_quirks(ctrl->pci_dev));

    /* Hot-path slab caches.  Capacities sized to amortise per-grow
     * dma_alloc cost against worst-case in-flight working set:
     *   req_slab       — 64 per grow (peak ≈ IOQD 256 + admin 16).
     *   ctx_slab       — 16 per grow (chunked-I/O parent contexts).
     *   prp_large_slab — 16 per grow (4 KiB; chained / >32-entry lists, rare).
     *   prp_small_slab — 64 per grow (256 B; the common ≤128 KiB transfer).
     * The small pool is 256 B / 32 entries (Linux's prp_small_pool); its
     * alignment is bumped to 512 B under NVME_QUIRK_DMAPOOL_ALIGN_512. */
    slab_cache_init(&ctrl->req_slab, SysBase, ctrl->metaPool, NULL,
                    sizeof(struct nvme_request), 0, 64);
    slab_cache_init(&ctrl->ctx_slab, SysBase, ctrl->metaPool, NULL,
                    sizeof(struct nvme_io_context), 0, 16);
    slab_cache_init(&ctrl->prp_large_slab, SysBase, ctrl->metaPool, ctrl->dmaPool,
                    NVME_CTRL_PAGE_SIZE, NVME_CTRL_PAGE_SIZE, 16);
    slab_cache_init(&ctrl->prp_small_slab, SysBase, ctrl->metaPool, ctrl->dmaPool,
                    NVME_SMALL_POOL_SIZE,
                    (ctrl->quirks & NVME_QUIRK_DMAPOOL_ALIGN_512) ? 512u
                                                                  : NVME_SMALL_POOL_SIZE,
                    64);

    ret = drv_task_spawn(SysBase, ctrl, UnitTask, "NVMe storage driver",
                         STACK_SIZE, UNIT_TASK_PRIORITY);
    if (ret != 0)
    {
        Kprintf("[nvme] %s: UnitTask spawn failed: %ld\n", __func__, ret);
        goto fail_pool;
    }

    ret = drv_task_spawn(SysBase, ctrl, AdminWorker, "NVMe admin worker",
                         STACK_SIZE, UNIT_TASK_PRIORITY);
    if (ret != 0)
    {
        Kprintf("[nvme] %s: AdminWorker spawn failed: %ld\n", __func__, ret);
        goto fail_unit_task;
    }

    ret = nvme_int_enable(ctrl);
    if (ret != ERR_NO_ERROR)
    {
        Kprintf("[nvme] %s: nvme_int_enable failed: %ld\n", __func__, ret);
        goto fail_admin_task;
    }

    KprintfT("[nvme] %s: calling nvme_disable_ctrl (CC.EN=0, wait RDY=0)\n", __func__);
    if (nvme_disable_ctrl(ctrl) != 0)
    {
        Kprintf("[nvme] %s: nvme_disable_ctrl failed\n", __func__);
        ret = ERR_CONTROLLER_ERROR;
        goto fail_int;
    }
    KprintfT("[nvme] %s: nvme_disable_ctrl OK\n", __func__);

    if (nvme_setup_admin_queue(ctrl) != 0)
    {
        Kprintf("[nvme] %s: setup_admin_queue failed\n", __func__);
        ret = ERR_CONTROLLER_ERROR;
        goto fail_int;
    }
    KprintfT("[nvme] %s: nvme_setup_admin_queue OK\n", __func__);

    KprintfT("[nvme] %s: calling nvme_enable_ctrl (CC.EN=1, wait RDY=1)\n", __func__);
    if (nvme_enable_ctrl(ctrl) != 0)
    {
        Kprintf("[nvme] %s: nvme_enable_ctrl failed\n", __func__);
        ret = ERR_CONTROLLER_ERROR;
        goto fail_admin;
    }
    KprintfT("[nvme] %s: nvme_enable_ctrl OK, controller LIVE-ready\n", __func__);

    if (nvme_setup_io_queue(ctrl) != 0)
    {
        Kprintf("[nvme] %s: setup_io_queue failed\n", __func__);
        ret = ERR_CONTROLLER_ERROR;
        goto fail_enable;
    }
    KprintfT("[nvme] %s: nvme_setup_io_queue OK\n", __func__);

    nvme_change_ctrl_state(ctrl, NVME_CTRL_CONNECTING);

    /* Identify Controller + per-controller setup (MDTS, timestamp,
     * host options).  Sets ctrl->max_hw_sectors so the Amiga side's
     * max_transfer_bytes is populated before any data I/O arrives —
     * without this, ProcessCommand can't size-split large requests
     * and the controller returns "Invalid Field" (status 0x02) for
     * anything beyond MDTS. */
    if (nvme_init_ctrl_finish(ctrl, FALSE) != 0)
    {
        Kprintf("[nvme] %s: nvme_init_ctrl_finish failed\n", __func__);
        ret = ERR_CONTROLLER_ERROR;
        goto fail_enable;
    }
    KprintfT("[nvme] %s: nvme_init_ctrl_finish OK\n", __func__);

    /* If the controller advertises HMB (DRAM-less or otherwise wants
     * host RAM for FTL caching), allocate and enable it now — before
     * we expose namespaces and start serving I/O.  Non-fatal on
     * failure: the controller still works without HMB, just slower. */
    nvme_setup_host_mem(ctrl);

    nvme_change_ctrl_state(ctrl, NVME_CTRL_LIVE);

    /* Arm AEN and unquiesce I/O dispatch before the scan so we won't
     * miss namespace-change events the scan might trigger. */
    nvme_start_ctrl(ctrl);

    KprintfT("[nvme] %s: starting namespace scan\n", __func__);
    /* Identify Controller + per-NSID Identify; each found NSID calls
     * nvme_alloc_nvmeunit which adds a NVMeUnit to base->units.
     * Sync call: probe runs on a foreign task, and units must be
     * visible in base->units before nvme_probe_all returns so
     * subsequent openLib calls can find them. */
    nvme_scan_namespaces(ctrl);
    KprintfT("[nvme] %s: namespace scan complete\n", __func__);

    Kprintf("[nvme] %s: controller %lx fully brought up\n",
            __func__, (ULONG)ctrl->pci_dev);
    return ERR_NO_ERROR;

fail_enable:
    nvme_disable_ctrl(ctrl);
fail_admin:
    nvme_teardown_queue(&ctrl->admin_q);
fail_int:
    nvme_int_shutdown(ctrl);
fail_admin_task:
    drv_task_join(SysBase, &ctrl->admin_task);
fail_unit_task:
    drv_task_join(SysBase, &ctrl->unit_task);
fail_pool:
    slab_cache_destroy(&ctrl->prp_small_slab);
    slab_cache_destroy(&ctrl->prp_large_slab);
    slab_cache_destroy(&ctrl->ctx_slab);
    slab_cache_destroy(&ctrl->req_slab);
    dma_pool_delete(ctrl->dmaPool);
    ctrl->dmaPool = NULL;
    DeletePool(ctrl->metaPool);
    ctrl->metaPool = NULL;
fail_hw:
    hw_release(ctrl);
    return ret;
}

/*
 * nvme_alloc_nvmeunit - callback fired by core.c::nvme_alloc_ns for
 * each newly-discovered NSID during scan.
 *
 * Allocates a fresh NVMeUnit from the controller's metaPool, fills
 * in geometry, and AddTails to base->units with the next free unit
 * number.  The Amiga unit number is monotonically increasing across
 * all controllers.
 */
struct NVMeUnit *nvme_alloc_nvmeunit(struct NVMeController *ctrl,
                                     u32 nsid,
                                     ULONG blockSize, u8 blockShift,
                                     u64 logicalSectors,
                                     ULONG features)
{
    struct ExecBase *SysBase = ctrl->sysBase;
    struct NVMeDevice *base = ctrl->device;

    struct NVMeUnit *unit = pool_zalloc(ctrl->metaPool, sizeof(*unit));
    if (!unit)
    {
        Kprintf("[nvme] %s: NVMeUnit alloc failed (nsid=%lu)\n", __func__, (ULONG)nsid);
        return NULL;
    }

    unit->ctrl = ctrl;
    unit->sysBase = ctrl->sysBase;
    unit->device = base;
    unit->nsid = nsid;
    unit->blockSize = blockSize;
    unit->blockShift = blockShift;
    unit->logicalSectors = logicalSectors;
    unit->features = features;

    /* Cache the per-unit Write Zeroes byte cap (read on the write-zeroes
     * dispatch paths): min(controller max_zeroes_sectors, the command's
     * 16-bit NLB = 64K logical blocks), block-aligned.  Pure function of
     * max_zeroes_sectors (set at identify, before scan) and blockShift, so
     * it shares blockShift's validity lifetime. */
    u64 by_dev = (u64)ctrl->max_zeroes_sectors << SECTOR_SHIFT;
    u64 by_nlb = (u64)0x10000u << blockShift;
    u64 lim = (by_dev < by_nlb) ? by_dev : by_nlb;
    if (lim > 0xFFFFFFFFu)
        lim = 0xFFFFFFFFu;
    unit->wz_max_bytes = (u32)lim & ~((1u << blockShift) - 1u);

    unit->changeCount = 1; /* present media; iotd_Count of 0 is "stale" */

    /* base->units is walked lockless by openLib (device.c) and now mutated
     * from the rescan path too — Forbid around the unit-number assignment
     * and link so a concurrent walker never observes a half-linked node. */
    Forbid();
    unit->unitNumber = (LONG)(base->nextUnitNumber++);
    AddTailMinList(&base->units, (struct MinNode *)unit);
    Permit();

    Kprintf("[nvme] %s: unit %ld NSID %lu blockSize=%lu blocks=%lu\n", __func__,
            unit->unitNumber, (ULONG)nsid, blockSize, (ULONG)logicalSectors);
    return unit;
}

/* ------------------------------------------------------------------ */
/* Device-wide probe / unprobe                                         */
/* ------------------------------------------------------------------ */

/*
 * nvme_probe_all - enumerate PCIe bus, bring up every NVMe controller.
 *
 * Caller (device.c::initDevice) runs us once at device-base init.  We
 * find every NVMe-class PCIe device, allocate a NVMeController, and
 * call nvme_probe_controller to bring it fully online (admin queue,
 * I/O queue, namespace scan).  Failed controllers are freed and
 * skipped; successful ones link into base->controllers and stay alive
 * until nvme_unprobe_all() at expunge.
 */
s32 nvme_probe_all(struct NVMeDevice *base)
{
    struct ExecBase *SysBase = base->sysBase;
    struct Library *pcielibBase = base->pcieBase;
    struct pci_dev *pd = NULL;
    int nctrls = 0;

    KprintfT("[nvme] probe_all: base=%lx\n", (ULONG)base);

    base->nextUnitNumber = 0;

    while ((pd = pci_find_class(NVME_PCI_CLASS, pd)) != NULL)
    {
        struct NVMeController *ctrl = AllocMem(sizeof(*ctrl), MEMF_PUBLIC | MEMF_CLEAR);
        if (!ctrl)
        {
            Kprintf("[nvme] %s: NVMeController alloc failed\n", __func__);
            return nctrls > 0 ? 0 : -1;
        }
        ctrl->pci_dev = pd;
        ctrl->bar0 = NULL;
        ctrl->device = base;
        ctrl->sysBase = base->sysBase;
        ctrl->utilityBase = base->utilityBase;
        ctrl->clock = base->clock;
        ctrl->perf = (struct perf){
            &ctrl->clock, "nvme", nvme_perf_names, ctrl->perf_slots, NP_SLOT_COUNT};
        ctrl->cqe_per_wake = (struct perf_hist){
            "nvme", "cqe_per_wake", nvme_cqe_per_wake_bounds,
            ctrl->cqe_per_wake_buckets, NVME_CQE_PER_WAKE_BOUNDS};

        if (nvme_probe_controller(ctrl) != ERR_NO_ERROR)
        {
            Kprintf("[nvme] %s: probe failed, skipping ctrl %lx\n",
                    __func__, (ULONG)pd);
            FreeMem(ctrl, sizeof(*ctrl));
            continue;
        }

        AddTailMinList(&base->controllers, &ctrl->node);
        nctrls++;
    }

    Kprintf("[nvme] %s: %ld controller(s), %lu unit(s)\n", __func__,
            (LONG)nctrls, base->nextUnitNumber);

    return base->nextUnitNumber > 0 ? 0 : -1;
}

/*
 * nvme_ctrl_reset_shutdown - the deferred Ctrl-Amiga-Amiga shutdown.
 *
 * Runs on AdminWorker once the unit task has seen the filesystems' last
 * I/O (nvme_reset_warn_tick).  The Host Memory Buffer goes first: a
 * controller still holding one can take seconds over CC.SHN (1.46 s on a
 * Realtek RTS5765, 26 ms once released).  The controller then leaves LIVE,
 * so I/O that still arrives fails at once instead of waiting on a drive
 * that no longer answers, and the watchdog flushes rather than resets.
 */
void nvme_ctrl_reset_shutdown(struct NVMeController *ctrl)
{
    if (!ctrl->bar0)
        return;

    nvme_disable_host_mem(ctrl);
    nvme_change_ctrl_state(ctrl, NVME_CTRL_DELETING);
    if (nvme_shutdown_ctrl(ctrl, NVME_RESET_SHUTDOWN_S) == 0)
        Kprintf("[nvme] %s: controller shut down for the reset\n", __func__);
}

/*
 * nvme_reset_prepare_all - shut every probed controller down before a
 * machine reset (the reset_guard ColdReboot path).
 *
 * @base:     the device
 * @may_wait: the caller is a task that may wait (reset_guard_can_wait())
 *
 * A controller gets nvme_ctrl_reset_shutdown() when the caller may wait
 * and is not that controller's unit task, whose sync admin command would
 * wait on a completion only the unit task delivers.  Otherwise it gets the
 * interrupt-safe CC.SHN handshake alone (MMIO + busy-poll): shutdown
 * processing still makes the controller cease all host-memory access, HMB
 * included, but a controller holding one may take seconds over it.  The
 * wait is reset_guard's per-driver budget, not the drive's RTD3E: the
 * reset comes regardless.
 */
void nvme_reset_prepare_all(struct NVMeDevice *base, BOOL may_wait)
{
    struct ExecBase *SysBase = base->sysBase;
    struct Task *self = may_wait ? FindTask(NULL) : NULL;

    for (struct MinNode *node = base->controllers.mlh_Head; node->mln_Succ != NULL; node = node->mln_Succ)
    {
        struct NVMeController *ctrl = (struct NVMeController *)node;

        if (self != NULL && self != ctrl->unit_task)
            nvme_ctrl_reset_shutdown(ctrl);
        else if (ctrl->bar0)
            nvme_shutdown_ctrl(ctrl, NVME_INLINE_SHUTDOWN_S);
    }
}

/*
 * nvme_ctrl_stop - quiesce a controller for removal and run the NVMe
 * shutdown handshake with the drive's own budget (RTD3E).
 */
static void nvme_ctrl_stop(struct NVMeController *ctrl)
{
    /* Stop draining both ports before tearing the device down, then
     * force-complete every still-inflight request on both queues
     * so blocked waiters / IOStdReqs unblock before we free rings. */
    nvme_quiesce_io_queues(ctrl);
    nvme_quiesce_admin_queue(ctrl);
    nvme_flush_queue_inflight(&ctrl->io_q);
    nvme_flush_queue_inflight(&ctrl->admin_q);

    if (ctrl->bar0)
    {
        /* Release Host Memory Buffer first.  This issues Set
         * Features with NVME_HOST_MEM_ENABLE=0 so the controller
         * stops DMA-ing into the buffer before we free its
         * pages.  Must happen while the admin queue is still
         * functional, i.e. before the shutdown. */
        nvme_free_host_mem(ctrl);

        nvme_shutdown_ctrl(ctrl, ctrl->shutdown_timeout);
    }
}

/*
 * nvme_unprobe_all - tear down every probed NVMe controller.
 *
 * Called from device expunge.  For each controller: clean-shutdown
 * the device (CC.SHN=normal), tear down queues, stop the task,
 * release PCIe ownership, delete the memory pools.  Every NVMeUnit
 * allocated by nvme_alloc_nvmeunit lives in ctrl->metaPool and
 * is freed implicitly when DeletePool runs — so we don't touch
 * base->units explicitly.
 */
void nvme_unprobe_all(struct NVMeDevice *base)
{
    struct ExecBase *SysBase = base->sysBase;
    KprintfT("[nvme] unprobe_all: base=%lx\n", (ULONG)base);

    struct MinNode *node, *next;
    node = base->controllers.mlh_Head;
    while ((next = node->mln_Succ) != NULL)
    {
        struct NVMeController *ctrl = (struct NVMeController *)node;
        node = next;

        KprintfT("[nvme] %s: tearing down ctrl %lx\n", __func__,
                 (ULONG)ctrl->pci_dev);

        nvme_ctrl_stop(ctrl);

        if (ctrl->bar0)
        {
            nvme_teardown_queue(&ctrl->io_q);
            nvme_teardown_queue(&ctrl->admin_q);
        }
        nvme_int_shutdown(ctrl);
        /* Stop AdminWorker BEFORE the unit task: AdminWorker may be
         * parked in nvme_submit_sync_cmd waiting on a CQE that only
         * the unit task delivers. */
        drv_task_join(SysBase, &ctrl->admin_task);
        drv_task_join(SysBase, &ctrl->unit_task);
        hw_release(ctrl);

        if (ctrl->effects)
        {
            dma_free(ctrl->dmaPool, ctrl->effects);
            ctrl->effects = NULL;
        }
        slab_cache_destroy(&ctrl->prp_small_slab);
        slab_cache_destroy(&ctrl->prp_large_slab);
        slab_cache_destroy(&ctrl->ctx_slab);
        slab_cache_destroy(&ctrl->req_slab);
        if (ctrl->dmaPool)
        {
            dma_pool_delete(ctrl->dmaPool);
            ctrl->dmaPool = NULL;
        }
        if (ctrl->metaPool)
        {
            DeletePool(ctrl->metaPool);
            ctrl->metaPool = NULL;
        }
    }

    /* Free NVMeController structs themselves.  Walk forward; each
     * Remove() invalidates node->mln_Succ before we read it, so
     * snapshot first. */
    while ((node = base->controllers.mlh_Head) && node->mln_Succ)
    {
        struct NVMeController *ctrl = (struct NVMeController *)node;
        Remove((struct Node *)node);
        FreeMem(ctrl, sizeof(*ctrl));
    }

    /* base->units entries were pool_zalloc'd from each ctrl's pool,
     * which is now deleted.  Just clear the list head. */
    _NewMinList(&base->units);
}

/*
 * nvme_reset_controller - synchronous controller reset (runs on the
 * controller task).
 *
 * Equivalent of Linux's `nvme_reset_work` + `nvme_dev_disable`,
 * tailored to the Amiga lifecycle: there's only one ctrl task and one
 * I/O queue pair, so no per-CPU teardown is needed.
 *
 * Sequence:
 *   1. State NEW/LIVE → RESETTING.
 *   2. Cancel every inflight request (signal their waiters with
 *      NVME_SC_HOST_ABORTED_CMD) so blocked admin callers unblock.
 *   3. CC.EN=0, wait CSTS.RDY=0.
 *   4. Free the I/O + admin rings.
 *   5. Re-allocate admin ring, re-program AQA/ASQ/ACQ, CC.EN=1.
 *   6. Re-create the I/O queue pair via admin commands.
 *   7. State CONNECTING → LIVE; re-run namespace scan.
 *
 * On hard failure (re-enable doesn't bring CSTS.RDY up) we transition
 * to DEAD and leave the controller in that state — the next IO
 * request will fail.  An expunge cycle is required to recover.
 */
void nvme_reset_controller(struct NVMeController *ctrl)
{
    KprintfT("[nvme] reset_controller: ctrl=%lx\n", (ULONG)ctrl);

    if (!ctrl || !ctrl->bar0)
        return;

    KprintfT("[nvme] reset: starting\n");

    if (!nvme_change_ctrl_state(ctrl, NVME_CTRL_RESETTING))
    {
        Kprintf("[nvme] reset: state transition refused (state=%ld)\n",
                (long)nvme_ctrl_state(ctrl));
        return;
    }

    /* Hold off new dispatch from msgPort and adminPort while we tear the
     * device down.  Inflight requests on both queues are about to be
     * cancelled; the unquiesce happens after the rings are rebuilt. */
    nvme_quiesce_io_queues(ctrl);
    nvme_quiesce_admin_queue(ctrl);

    nvme_flush_queue_inflight(&ctrl->io_q);
    nvme_flush_queue_inflight(&ctrl->admin_q);

    if (nvme_disable_ctrl(ctrl) != 0)
        Kprintf("[nvme] reset: disable_ctrl reports error (ignoring)\n");

    nvme_teardown_queue(&ctrl->io_q);
    nvme_teardown_queue(&ctrl->admin_q);

    if (nvme_setup_admin_queue(ctrl) != 0)
    {
        Kprintf("[nvme] reset: setup_admin_queue failed\n");
        goto dead;
    }
    if (nvme_enable_ctrl(ctrl) != 0)
    {
        Kprintf("[nvme] reset: enable_ctrl failed\n");
        goto dead;
    }
    /* Admin queue is back up; AdminWorker can dispatch again before we
     * use the admin path for Create I/O CQ/SQ. */
    nvme_unquiesce_admin_queue(ctrl);

    /* Rebuild the I/O queue pair ASYNCHRONOUSLY.  Reset runs on the unit
     * task — the same task that drains the CQ — so the sync
     * nvme_setup_io_queue would deadlock (Wait()ing on a completion only
     * this task can deliver).  Kick the async chain and return to the
     * drain loop; its terminal step calls nvme_reset_finish() to drive
     * the LIVE transition + rescan (or DEAD on failure).  The controller
     * stays in RESETTING until then. */
    nvme_reset_rebuild_io_async(ctrl);
    return;

dead:
    nvme_reset_finish(ctrl, FALSE);
}

/*
 * nvme_reset_finish - terminal step of the async reset bring-up; see the
 * header doc.  Mirrors the LIVE-go sequence from nvme_probe_controller.
 */
void nvme_reset_finish(struct NVMeController *ctrl, BOOL ok)
{
    if (!ok)
    {
        nvme_change_ctrl_state(ctrl, NVME_CTRL_DELETING);
        nvme_change_ctrl_state(ctrl, NVME_CTRL_DEAD);
        Kprintf("[nvme] reset: controller transitioned to DEAD\n");
        return;
    }

    nvme_change_ctrl_state(ctrl, NVME_CTRL_CONNECTING);
    nvme_change_ctrl_state(ctrl, NVME_CTRL_LIVE);

    /* Re-arm AEN and release the I/O msgPort.  Reset runs on the unit
     * task, so we MUST leave the rescan to AdminWorker (NVME_ADMIN_SCAN);
     * a sync nvme_scan_namespaces here would deadlock on its own admin
     * completions. */
    nvme_start_ctrl(ctrl);

    /* The reset also ended the drive's use of its Host Memory Buffer
     * (NVMe Base 2.1 §8.2.3).  Handing it back is a Set Features, which
     * this task must not wait for either. */
    if (ctrl->hmb_descs)
        nvme_admin_queue(ctrl, NVME_ADMIN_HOST_MEM);
    nvme_admin_queue(ctrl, NVME_ADMIN_SCAN);

    /* The reset zeroed the drive's clock.  Setting it waits for the Set
     * Features, which this task must not do: nvme_timestamp_tick has
     * AdminWorker set it. */
    ctrl->timestamp_pending = (ctrl->oncs & NVME_CTRL_ONCS_TIMESTAMP) != 0;

    KprintfT("[nvme] reset: complete, controller LIVE\n");
}
