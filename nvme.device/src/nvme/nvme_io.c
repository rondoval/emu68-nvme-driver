// SPDX-License-Identifier: GPL-2.0-only
/*
 * nvme_io.c — I/O dispatch primitives.
 *
 * SQE construction (read/write/flush/DSM), PRP-list building,
 * bounce-buffer staging, the SQ-tail doorbell write (nvme_submit_io),
 * per-request alloc / destroy / DMA cleanup, the NVME_IO_ASYNC
 * convention used at the submit boundary, the readiness gate
 * (__nvme_check_ready, nvme_fail_nonready_command), the
 * nvme_io_submit_* public dispatch helpers, and the chunked-I/O
 * scheduler (nvme_io_context_pump / _finish for BeginIOs that exceed
 * the controller MDTS).
 *
 * The per-request state machine and completion delivery live in
 * nvme_completion.c; tag allocation and the inflight-table primitives
 * live in nvme_queue.{c,h}.
 */
#ifdef __INTELLISENSE__
#include <clib/exec_protos.h>
#else
#define __NOLIBBASE__
#define EXEC_BASE_NAME SysBase /* a local in every function, from its context's sysBase */
#include <proto/exec.h>
#endif

#include <exec/errors.h>
#include <devices/trackdisk.h> /* TDERR_WriteProt */
#include <devices/scsidisk.h> /* HD_SCSICMD */
#include <timing.h>

#include <device.h>
#include <nvme/nvme_ctrl.h> /* struct NVMeController, nvme_ctrl_state, nvme_state_terminal */
#include <nvme/nvme_completion.h>
#include <nvme/nvme_io.h>
#include <nvme/nvme_queue.h> /* nvme_inflight_claim, nvme_inflight_release */
#include <vdrive/vdrive.h>

#define NVME_PRP_ENTRIES_PER_PAGE (NVME_CTRL_PAGE_SIZE / sizeof(u64)) /* 512 */

/* PRP list entries a request's NVME_PRP_LIST_PAGES list pages hold: every page
 * but the last gives its last entry to the pointer to the next page. */
#define NVME_PRP_LIST_CAPACITY ((NVME_PRP_LIST_PAGES - 1u) * (NVME_PRP_ENTRIES_PER_PAGE - 1u) + \
                                NVME_PRP_ENTRIES_PER_PAGE)

/* A transfer of n bytes touches at most ceil(n / page) + 1 pages (one more when it
 * does not start on a page boundary); PRP1 takes the first, the list the rest. */
_Static_assert((NVME_MAX_TRANSFER_BYTES + NVME_CTRL_PAGE_SIZE - 1u) / NVME_CTRL_PAGE_SIZE <=
                   NVME_PRP_LIST_CAPACITY,
               "NVME_MAX_TRANSFER_BYTES needs more PRP list pages than a request holds");

/* ---------------------------------------------------------------- *
 *  Section 1: PRP & SQE helpers                                    *
 * ---------------------------------------------------------------- */

/**
 * build_prps() - Describe a contiguous buffer in PRP1, PRP2 and PRP list pages.
 * @req: request whose SQE gets the data pointer; list pages go on req->prp_pages[]
 * @buffer: first byte of the data, dword aligned, as the 68k's pointer
 * @bytes: transfer length, at most NVME_MAX_TRANSFER_BYTES
 *
 * NVMe Base 2.1 §4.1.1 and §4.3.1: PRP1 points at the first byte, at any dword
 * offset in its page.  A transfer that ends in that page leaves PRP2 at 0, one
 * that needs one more page puts that page in PRP2, and a longer one points PRP2
 * at a PRP list of page addresses packed from entry 0.  The controller counts the
 * entries from the command's length: the last entry of a list page points at the
 * next list page only while two or more entries are left, so with exactly one
 * left that entry holds data.  All of them are the drive's addresses
 * (nvme_bus_addr()).
 *
 * Lists of up to NVME_SMALL_POOL_ENTRIES entries come from prp_small_slab, longer
 * ones from prp_large_slab; nvme_cleanup_cmd() frees them.
 *
 * Return: 0, or -1 when a list page cannot be allocated or more than
 * NVME_PRP_LIST_PAGES are needed.
 */
static int build_prps(struct nvme_request *req, void *buffer, u32 bytes)
{
    struct ExecBase *SysBase = req->sysBase;
    const bus_addr_t buf_addr = nvme_bus_addr(req->ac, buffer);
    const u32 first = (u32)(NVME_CTRL_PAGE_SIZE - (buf_addr & (NVME_CTRL_PAGE_SIZE - 1)));

    req->cmd.rw.dptr.prp1 = le64(buf_addr);
    req->prp_page_count = 0;

    if (bytes <= first)
    {
        req->cmd.rw.dptr.prp2 = 0;
        return 0;
    }

    const u32 remain = bytes - first;
    const u32 nr_data_pages = (remain + NVME_CTRL_PAGE_SIZE - 1) / NVME_CTRL_PAGE_SIZE;

    if (nr_data_pages == 1)
    {
        req->cmd.rw.dptr.prp2 = le64(buf_addr + first);
        return 0;
    }

    /* A non-chained list needs nr_data_pages × 8 bytes.  When that fits the
     * 256 B small pool (≤ NVME_SMALL_POOL_ENTRIES = 32 pages, i.e. ≤ ~128 KiB
     * transfer) draw from prp_small_slab instead of burning a full 4 KiB page;
     * larger / chained lists use prp_large_slab.  The choice is uniform for the
     * whole request: ≤32 pages is always a single un-chained page, so the
     * NVME_REQ_PRP_SMALL flag selects the slab for every prp_pages[] entry.
     * The chain logic below keys off NVME_PRP_ENTRIES_PER_PAGE (512) regardless,
     * so a ≤32-entry small list never reaches the chain threshold. */
    const BOOL small = (nr_data_pages <= NVME_SMALL_POOL_ENTRIES);
    struct slab_cache *const prp_slab = small ? &req->ac->prp_small_slab
                                              : &req->ac->prp_large_slab;
    const u32 list_bytes = small ? NVME_SMALL_POOL_SIZE : NVME_CTRL_PAGE_SIZE;

    u64 *list = NULL;
    u32 list_pos = 0;

    /* A chained list page must be page aligned (§4.3.1), and prp_large_slab's
     * are.  A small list is never chained and is aligned to its own size, so its
     * entries never cross into the next page. */
    for (u32 page_idx = 0; page_idx < nr_data_pages; page_idx++)
    {
        const bus_addr_t entry_addr = buf_addr + first + (u64)page_idx * NVME_CTRL_PAGE_SIZE;

        if (list == NULL)
        {
            if (req->prp_page_count >= NVME_PRP_LIST_PAGES)
            {
                Kprintf("[nvme] %s: transfer needs more than %lu PRP list pages\n",
                        __func__, (ULONG)NVME_PRP_LIST_PAGES);
                goto free_lists;
            }
            list = slab_alloc(prp_slab);
            if (!list)
            {
                Kprintf("[nvme] %s: slab_alloc PRP-list failed\n", __func__);
                goto free_lists;
            }
            memset(list, 0, list_bytes);
            req->prp_pages[req->prp_page_count++] = list;
            list_pos = 0;

            if (req->prp_page_count == 1)
            {
                req->cmd.rw.dptr.prp2 = le64(nvme_bus_addr(req->ac, list));
            }
            else
            {
                /* Patch the chain entry of the previous (now full) list
                 * page, then flush it.  Chaining only happens for >512-entry
                 * lists, which are always large (4 KiB) pages. */
                u64 *prev = (u64 *)req->prp_pages[req->prp_page_count - 2];
                prev[NVME_PRP_ENTRIES_PER_PAGE - 1] = le64(nvme_bus_addr(req->ac, list));
                nvme_cache_flush_ns(prev, NVME_CTRL_PAGE_SIZE, TRUE); /* device reads PRP list; SQE flush closes */
            }
        }

        list[list_pos++] = le64(entry_addr);

        /* Chain only while two or more entries are left after this one; a single
         * one goes in the page's last entry itself (§4.3.1). */
        if (list_pos == NVME_PRP_ENTRIES_PER_PAGE - 1 && (page_idx + 2) < nr_data_pages)
            list = NULL;
    }
    /* Final (possibly only) list page: nothing chains off it, so
     * flush here.  Flush exactly list_bytes — a small page is only 256 B. */
    if (list)
        nvme_cache_flush_ns(list, list_bytes, TRUE); /* device reads PRP list; SQE flush closes */

    req->flags |= NVME_REQ_PRP_LIST | NVME_REQ_PRP_SLAB;
    if (small)
        req->flags |= NVME_REQ_PRP_SMALL;
    return 0;

free_lists:
    while (req->prp_page_count > 0)
    {
        req->prp_page_count--;
        slab_free(prp_slab, req->prp_pages[req->prp_page_count]);
        req->prp_pages[req->prp_page_count] = NULL;
    }
    return -1;
}

/*
 * nvme_setup_dsm - build a Dataset Management (Deallocate) SQE.
 *
 * @ranges is owned by @req from this point: stashed on req->prp_pages[0]
 * under NVME_REQ_PRP_LIST so nvme_cleanup_cmd / nvme_req_destroy free
 * it via dma_free.  The caller must have allocated it as a 4 KiB
 * page-aligned zero-padded DMA-able buffer (see nvme_io_submit_dsm).
 *
 * Spec note: "Some devices do not consider the DSM 'Number of Ranges'
 * field when determining how much data to DMA. Always allocate memory
 * for maximum number of segments to prevent device reading beyond
 * end of buffer."  The full-4-KiB-zero-padded contract above satisfies
 * this quirk.
 */
static int nvme_setup_dsm(struct nvme_request *req, struct nvme_dsm_range *ranges,
                          u16 nr)
{
    struct ExecBase *SysBase = req->sysBase;
    KprintfT("[nvme] setup_dsm: req=%lx nsid=%lu nr=%lu\n",
             (ULONG)req,
             (ULONG)(req->unit ? req->unit->nsid : 0),
             (ULONG)nr);

    if (!ranges || nr == 0 || nr > NVME_DSM_MAX_RANGES)
    {
        Kprintf("[nvme] %s: bad params (nr=%lu)\n", __func__, (ULONG)nr);
        return -1;
    }

    /* Device DMA-reads the range list; flush dirty CPU lines. */
    nvme_cache_flush(ranges, sizeof(*ranges) * NVME_DSM_MAX_RANGES, TRUE);

    memset(&req->cmd, 0, sizeof(req->cmd));
    req->cmd.dsm.opcode = nvme_cmd_dsm;
    req->cmd.dsm.command_id = req->cid;
    req->cmd.dsm.nsid = le32(req->unit ? req->unit->nsid : 0);
    req->cmd.dsm.nr = le32((u32)(nr - 1));
    req->cmd.dsm.attributes = le32(NVME_DSMGMT_AD);
    req->cmd.dsm.dptr.prp1 = le64(nvme_bus_addr(req->ac, ranges));
    req->cmd.dsm.dptr.prp2 = 0;

    /* Stash so cleanup_cmd frees it.  prp_pages[] is named for PRP-list
     * pages but is really "auxiliary pages dma_free'd on completion" —
     * the DSM range list fits that contract. */
    req->prp_pages[0] = ranges;
    req->prp_page_count = 1;
    req->flags |= NVME_REQ_PRP_LIST;

    return 0;
}

/*
 * nvme_setup_flush - build an NVMe Flush SQE for the request's
 * namespace.  No PRPs, no data.  Commits the device's Volatile Write
 * Cache to non-volatile media; without this, writes survive only until
 * the next power loss (which is why HDToolBox's RDB writes didn't stick).
 */
static void nvme_setup_flush(struct nvme_request *req)
{
    KprintfT("[nvme] setup_flush: req=%lx nsid=%lu\n",
             (ULONG)req,
             (ULONG)(req->unit ? req->unit->nsid : 0));

    memset(&req->cmd, 0, sizeof(req->cmd));
    req->cmd.common.opcode = nvme_cmd_flush;
    req->cmd.common.command_id = req->cid;
    req->cmd.common.nsid = le32(req->unit ? req->unit->nsid : 0);
}

/*
 * nvme_setup_write_zeroes - build an NVMe Write Zeroes SQE.  No data transfer
 * (no PRPs): the controller writes zeroes to [@slba, @slba+@blocks).  Sets the
 * DEAC bit when the namespace supports it so the zeroed blocks are also freed.
 * @blocks must be ≤ 65536 (the 16-bit NLB field) — the caller chunks larger
 * ranges.
 */
static void nvme_setup_write_zeroes(struct nvme_request *req, u64 slba, ULONG blocks)
{
    memset(&req->cmd, 0, sizeof(req->cmd));
    req->cmd.write_zeroes.opcode = nvme_cmd_write_zeroes;
    req->cmd.write_zeroes.command_id = req->cid;
    req->cmd.write_zeroes.nsid = le32(req->unit ? req->unit->nsid : 0);
    req->cmd.write_zeroes.slba = le64(slba);
    req->cmd.write_zeroes.length = le16((u16)(blocks - 1));
    if (req->unit && (req->unit->features & NVME_NS_DEAC) != 0)
        req->cmd.write_zeroes.control = le16(NVME_WZ_DEAC);
}

/*
 * nvme_rw_chunk_cap - max bytes for one read/write command starting at @lba.
 *
 * Normally the MDTS ceiling (max_transfer_bytes; 0 = unlimited).  For
 * controllers with NVME_QUIRK_STRIPE_SIZE the command must additionally not
 * cross a stripe boundary (stripe = max_hw_sectors, when a power of two), so the
 * cap shrinks to the distance from @lba to the next stripe boundary — the
 * scheduler then aligns subsequent chunks to the stripe.
 */
static inline u32 nvme_rw_chunk_cap(struct NVMeController *ctrl, u8 shift, u64 lba)
{
    u32 cap = ctrl->max_transfer_bytes;

    if ((unlikely(ctrl->quirks & NVME_QUIRK_STRIPE_SIZE)) &&
        ctrl->max_hw_sectors &&
        (ctrl->max_hw_sectors & (ctrl->max_hw_sectors - 1)) == 0u && /* power of two */
        shift >= SECTOR_SHIFT)
    {
        u32 stripe_blocks = ctrl->max_hw_sectors >> (shift - SECTOR_SHIFT);
        if (stripe_blocks)
        {
            u32 to_boundary = stripe_blocks - (u32)(lba & (stripe_blocks - 1u));
            u32 to_bytes = to_boundary << shift;
            if (cap == 0u || to_bytes < cap)
                cap = to_bytes;
        }
    }
    return cap;
}

/*
 * nvme_setup_rw - fill req->cmd for a read or write command, allocating
 * a bounce buffer when the user pointer isn't directly DMA-able, and
 * building PRP1/2 (plus a chained PRP list if needed) into req->cmd.
 *
 *
 * Returns 0 on success, IOERR_SELFTEST if a bounce-buffer or PRP-list
 * allocation failed.  On non-zero return the caller still owns @req
 * and must call nvme_req_destroy to release the tag and any partial
 * DMA state.
 */
static BYTE nvme_setup_rw(struct nvme_request *req, u64 lba, ULONG count,
                          u8 opcode, void *buffer)
{
    struct ExecBase *SysBase = req->sysBase;
    const u32 bytes = count << (req->unit ? req->unit->blockShift : 9);

    KprintfT("[nvme] setup_rw: opcode=0x%02lx (%s) nsid=%lu lba=0x%08lx%08lx count=%lu bytes=%lu buf=%lx\n",
             (ULONG)opcode, nvme_get_opcode_str(opcode),
             (ULONG)(req->unit ? req->unit->nsid : 0),
             (ULONG)(lba >> 32), (ULONG)lba, count, bytes, (ULONG)buffer);

    /* Remember the caller-supplied buffer + length so cleanup_cmd
     * can copy the bounce back (for reads) and apply the post-DMA
     * cache invalidate to whichever buffer the DMA actually used. */
    req->user_buf = buffer;
    req->user_len = bytes;
    req->bounce_buf = NULL;

    void *dma_buf = buffer;

    if (buffer && bytes &&
        nvme_needs_bounce(&req->ac->dma_ctx, buffer, bytes, opcode == nvme_cmd_write))
    {
        /* Allocate a Fast-RAM bounce.  Write commands need user data
         * copied in before submit; read commands fill the bounce and
         * cleanup_cmd copies it back. */
        APTR b = dma_alloc(req->ac->dmaPool, DMA_ALIGN_MIN, bytes);
        if (!b)
        {
            Kprintf("[nvme] %s: bounce alloc (%lu bytes) failed\n",
                    __func__, (ULONG)bytes);
            return IOERR_SELFTEST;
        }
        req->bounce_buf = b;
        if (opcode == nvme_cmd_write)
            memcpy(b, buffer, bytes);
        dma_buf = b;
    }

    memset(&req->cmd, 0, sizeof(req->cmd));
    req->cmd.rw.opcode = opcode;
    req->cmd.rw.command_id = req->cid;
    req->cmd.rw.nsid = le32(req->unit ? req->unit->nsid : 0);
    req->cmd.rw.slba = le64(lba);
    req->cmd.rw.length = le16((u16)(count - 1));

    if (build_prps(req, dma_buf, bytes) != 0)
    {
        Kprintf("[nvme] %s: PRP setup failed\n", __func__);
        return IOERR_SELFTEST;
    }

    /* Make the DMA buffer coherent with the device (CachePreDMA cleans dirty
     * lines so writes reach RAM and invalidates so reads aren't shadowed; the
     * matching post-DMA invalidate for reads runs from nvme_cleanup_cmd).
     *
     * Skip when the parent context already cache-prepared the whole user
     * buffer once — see nvme_io_submit_rw. */
    if (dma_buf && bytes &&
        !(req->ctx && req->ctx->data_precached && req->bounce_buf == NULL))
        nvme_cache_flush_ns(dma_buf, bytes, opcode == nvme_cmd_write); /* write: device reads data; SQE flush closes */

    return 0;
}

/* ---------------------------------------------------------------- *
 *  Section 2: per-request lifecycle (alloc / init / destroy /      *
 *             cleanup)                                             *
 * ---------------------------------------------------------------- */

/*
 * nvme_req_free_dma_buffers - free the per-command DMA resources
 * owned by @req: any chained PRP-list pages (or DSM range buffer)
 * stashed in prp_pages[], and the Fast-RAM bounce buffer.  No cache
 * work — callers that need an invalidate or bounce->user copy-back do
 * it before invoking this helper.
 *
 * Shared between nvme_cleanup_cmd (completion path) and
 * nvme_req_destroy (submit-failed path); the two only differ in the
 * cache work and the inflight-release / pool_free of the request
 * struct around this body.
 */
static void nvme_req_free_dma_buffers(struct nvme_request *req)
{
    struct dma_pool *pool = req->ac ? req->ac->dmaPool : NULL;

    if (req->flags & NVME_REQ_PRP_LIST)
    {
        /* Slab-backed PRP-list pages (build_prps) vs caller-provided
         * dma_zalloc buffer (nvme_setup_dsm) — flag bit disambiguates.
         * NVME_REQ_PRP_SMALL further selects the 256 B vs 4 KiB slab; a
         * request's list is uniformly one or the other (see build_prps). */
        BOOL use_slab = (req->flags & NVME_REQ_PRP_SLAB) != 0;
        struct slab_cache *slab = (req->flags & NVME_REQ_PRP_SMALL)
                                      ? &req->ac->prp_small_slab
                                      : &req->ac->prp_large_slab;
        while (req->prp_page_count > 0)
        {
            req->prp_page_count--;
            APTR p = req->prp_pages[req->prp_page_count];
            if (p)
            {
                if (use_slab)
                    slab_free(slab, p);
                else if (pool)
                    dma_free(pool, p);
            }
            req->prp_pages[req->prp_page_count] = NULL;
        }
        req->flags &= (enum nvme_req_flags) ~(NVME_REQ_PRP_LIST | NVME_REQ_PRP_SLAB |
                                              NVME_REQ_PRP_SMALL);
    }

    if (req->bounce_buf)
    {
        if (pool)
            dma_free(pool, req->bounce_buf);
        req->bounce_buf = NULL;
    }
}

/*
 * nvme_cleanup_cmd - release per-command DMA resources after completion.
 *
 * Frees any chained PRP-list pages allocated by build_prps(), and the
 * Fast-RAM bounce buffer (with the bounce->user copy-back for reads).
 * For non-bounced reads, invalidates the user buffer's cache lines.
 *
 * Contract: run exactly once, on the final completion of a given DMA
 * setup — i.e. inside nvme_complete_rq's COMPLETE branch.  Must NOT
 * run on the retry path: nvme_retry_req re-rings the doorbell with
 * the same SQE, so PRPs and any bounce buffer have to survive.
 */
void nvme_cleanup_cmd(struct nvme_request *req)
{
    struct ExecBase *SysBase = req->sysBase;
    /* Read path post-DMA cache work, before the bounce is freed.
     * The device wrote into whichever buffer DMA actually used
     * (the bounce if there is one, else user_buf directly). */
    if (req->cmd.rw.opcode == nvme_cmd_read &&
        req->user_buf && req->user_len)
    {
        if (req->bounce_buf)
        {
            nvme_cache_inval(req->bounce_buf, req->user_len);
            memcpy(req->user_buf, req->bounce_buf, req->user_len);
        }
        else if (!(req->ctx && req->ctx->data_precached))
        {
            /* Non-bounced, non-precached chunk: invalidate this slice now.
             * Precached chunks are invalidated once over the whole buffer in
             * nvme_io_context_finish. */
            nvme_cache_inval(req->user_buf, req->user_len);
        }
    }

    nvme_req_free_dma_buffers(req);
}

/*
 * nvme_req_destroy - undo a request that was allocated but never reached
 * a successful nvme_submit_io.  Releases the queue inflight slot, any
 * DSM/PRP scratch pages held in prp_pages[], the bounce buffer, then
 * frees the request itself.
 *
 * Successful submissions go through nvme_cleanup_cmd on the completion
 * path instead — they own these resources for the duration of the I/O.
 */
void nvme_req_destroy(struct nvme_request *req)
{
    nvme_inflight_release(req->q, req->cid);
    nvme_req_free_dma_buffers(req);
    slab_free(&req->ac->req_slab, req);
}

/*
 * nvme_req_alloc_io - allocate a zero-initialised request and claim an
 * I/O-queue CID for it.
 *
 * Single entry point for the I/O submission helpers: handles pool
 * exhaustion (returns IOERR_SELFTEST) and full inflight table (returns
 * IOERR_UNITBUSY) via @err_out, so callers don't repeat the two-step
 * mapping.  On success the caller fills in command-specific state with
 * the setup helpers and hands off to nvme_submit_io().
 */
static struct nvme_request *nvme_req_alloc_io(struct NVMeUnit *unit,
                                              struct IOStdReq *io,
                                              BYTE *err_out)
{
    struct NVMeController *ctrl = unit->ctrl;
    struct nvme_queue *q = &ctrl->io_q;

    struct nvme_request *req = slab_zalloc(&ctrl->req_slab);
    if (!req)
    {
        *err_out = IOERR_SELFTEST;
        return NULL;
    }

    u16 cid = nvme_alloc_cid(q);
    if (cid == 0xFFFF)
    {
        slab_free(&ctrl->req_slab, req);
        *err_out = IOERR_UNITBUSY;
        return NULL;
    }

    req->io = io;
    req->unit = unit;
    req->ac = ctrl;
    req->sysBase = ctrl->sysBase;
    req->q = q;
    req->cid = cid;
    nvme_inflight_claim(q, cid, req);
    return req;
}

/* ---------------------------------------------------------------- *
 *  Section 3: submit primitives (SQ-tail doorbell + retry)         *
 * ---------------------------------------------------------------- */

/*
 * nvme_poll_kick - start polling for a command another task just submitted.
 *
 * In polled mode (ctrl->polled_mode) no interrupt reports the completion; the
 * unit task arms its poll timer at the end of each pass of its loop while
 * work is in flight.  What the unit task submits itself is covered by that.
 * A command from another task (AdminWorker, a synchronous admin caller)
 * raises irq_signal, so the unit task runs a pass and starts polling for it.
 * Without polling this is one flag test.
 *
 * @ctrl: the controller the command went to
 */
static inline void nvme_poll_kick(struct NVMeController *ctrl)
{
    struct ExecBase *SysBase = ctrl->sysBase;

    if (ctrl->polled_mode && ctrl->unit_task && FindTask(NULL) != ctrl->unit_task)
        Signal(ctrl->unit_task, 1UL << ctrl->irq_signal);
}

/*
 * nvme_sq_commit - ring the SQ-tail doorbell iff the tail advanced since
 * the last write.  The device only ever needs the newest tail, so a run of
 * SQEs written since the previous commit costs a single doorbell (mirrors
 * Linux nvme_write_sq_db).
 *
 * The barrier closes the DMAF_NoSync batch: every SQE, PRP list and data
 * cache op since the last commit rode NoSync (cache_ops.h pattern 2), so one
 * dsb here makes all of them complete before the device can fetch.  Nothing
 * after the doorbell depends on its completion, so the store itself is
 * relaxed (iomem.h).
 */
static inline void nvme_sq_commit(struct nvme_queue *q)
{
    if (q->sq_tail != q->last_sq_tail)
    {
        emu68_barrier();
        mmio_write32_relaxed((u32)q->sq_tail, (volatile UBYTE *)q->ctrl->bar0 + q->sq_db_off);
        q->last_sq_tail = q->sq_tail;
        nvme_poll_kick(q->ctrl);
    }
}

/*
 * nvme_sq_batch_begin / _end - bracket a run of nvme_submit_io calls so the
 * SQ-tail doorbell is rung once for the whole run instead of once per command
 * (see nvme_drain_msgport and nvme_process_completions' I/O-CQ drain).
 *
 * Nestable: the initial chunk pump runs inside nvme_drain_msgport's batch, so
 * only the outermost _end commits.  The depth guard on _end keeps an
 * unbalanced call from underflowing the counter.
 */
void nvme_sq_batch_begin(struct nvme_queue *q)
{
    q->sq_batch_depth++;
}

void nvme_sq_batch_end(struct nvme_queue *q)
{
    if (q->sq_batch_depth && --q->sq_batch_depth == 0)
        nvme_sq_commit(q);
}

/*
 * nvme_submit_io - write req->cmd into req->q's SQ and ring the SQ-tail
 * doorbell.
 *
 * Single path for admin and I/O — req->q (set by nvme_req_alloc_admin /
 * nvme_req_alloc_io) carries the SQ pointer, depth, tail, CQ head (for
 * the SQ-full check), doorbell offset, and inflight table.
 *
 * Returns NVME_IO_ASYNC on success — the IRQ handler picks up the CQE
 * and nvme_end_req() Signal()s the waiter or ReplyMsg()s the IOStdReq.
 * On submission failure returns an IOERR_* code and has already called
 * nvme_req_destroy(@req) — caller must not touch @req afterwards.
 */
BYTE nvme_submit_io(struct nvme_request *req)
{
    struct ExecBase *SysBase = req->sysBase;
    struct nvme_queue *q = req->q;
    PERF_T0(&q->ctrl->perf, t_submit);

    if (!q->sq)
    {
        Kprintf("[nvme] submit_io: SQ not initialised (qid=%lu)\n", (ULONG)q->qid);
        nvme_req_destroy(req);
        return IOERR_BADADDRESS;
    }

    u16 tail = q->sq_tail;
    u16 next = (u16)((tail + 1) % q->depth);
    if (next == q->cq_head)
    {
        Kprintf("[nvme] submit_io: SQ full (qid=%lu head=%lu tail=%lu)\n",
                (ULONG)q->qid, (ULONG)q->cq_head, (ULONG)tail);
        nvme_req_destroy(req);
        return IOERR_UNITBUSY;
    }

    /* Locate the SQ slot by byte stride: 64 B normally, 128 B on an I/O queue
     * under NVME_QUIRK_128_BYTES_SQES.  The command itself is always 64 B; any
     * trailing slot bytes were zeroed at ring alloc and are never touched. */
    struct nvme_command *slot;
    if (q->sqe_128b)
        slot = (struct nvme_command *)((UBYTE *)q->sq + ((ULONG)tail << 7));
    else
        slot = (struct nvme_command *)((UBYTE *)q->sq + ((ULONG)tail << 6));

    /* Copy the command into the SQE.  NVMe commands are little-endian
     * on the wire; the fields we wrote into req->cmd are already in
     * little-endian via cpu_to_leXX, so plain memcpy is correct. */
    memcpy(slot, &req->cmd, sizeof(req->cmd));

    /* Cache clean: the device DMA-reads this SQE from DRAM.  NoSync like the
     * command's data and PRP ops: nvme_sq_commit's barrier closes the whole
     * batch before the doorbell. */
    nvme_cache_flush_ns(slot, sizeof(struct nvme_command), TRUE);

    q->sq_tail = next;

    req->submit_us = get_time(&q->ctrl->clock);

    KprintfT("[nvme] submit_io: qid=%lu cid=0x%lx opcode=0x%02lx (%s) slot=%lu next=%lu db_off=0x%lx\n",
             (ULONG)q->qid,
             (ULONG)req->cid,
             (ULONG)req->cmd.common.opcode,
             nvme_opcode_str(q->qid, req->cmd.common.opcode),
             (ULONG)tail,
             (ULONG)next,
             (ULONG)q->sq_db_off);

    /* Ring the SQ-tail doorbell now, unless we're inside a submit batch
     * (nvme_drain_msgport / the I/O-CQ drain) — then nvme_sq_batch_end commits
     * the doorbell once for the whole batch.  The SQE is already in the ring
     * and cache-flushed, so deferring only postpones the notify, never the
     * data. */
    if (q->sq_batch_depth == 0)
        nvme_sq_commit(q);

    PERF_ADD(&q->ctrl->perf, NP_SUBMIT, t_submit);
    return NVME_IO_ASYNC;
}

/*
 * nvme_resubmit_io - allocate a fresh tag for @req and resubmit.
 *
 * Used by the retry paths (nvme_retry_req's immediate-resubmit branch
 * and the watchdog's CRDT-retry-list deadline branch) after drain_cq
 * already released the original CID back to the per-queue free pool.
 *
 * On tag-pool exhaustion fails @req via nvme_complete_rq with
 * NVME_SC_HOST_PATH_ERROR and returns NVME_IO_ASYNC so the caller
 * doesn't try to touch @req again.
 */
BYTE nvme_resubmit_io(struct nvme_request *req)
{
    u16 cid = nvme_alloc_cid(req->q);
    if (unlikely(cid == 0xFFFF))
    {
        Kprintf("[nvme] resubmit: tag-pool exhausted on qid=%lu\n",
                (ULONG)req->q->qid);
        req->status = NVME_SC_HOST_PATH_ERROR;
        nvme_complete_rq(req);
        return NVME_IO_ASYNC;
    }
    req->cid = cid;
    nvme_inflight_claim(req->q, cid, req);
    req->cmd.common.command_id = req->cid;
    return nvme_submit_io(req);
}

/* ---------------------------------------------------------------- *
 *  Section 4: readiness gate (slow path + non-ready rejection)     *
 * ---------------------------------------------------------------- */

/*
 * nvme_check_ready - I/O-submit readiness gate.
 *
 * The I/O queue can only carry traffic when the controller is LIVE.
 * The admin queue is gated separately (passthru has its own LIVE check
 * in nvme_passthru_process; internal admin must work pre-LIVE to bring
 * the controller up at all).
 */
static inline BOOL nvme_check_ready(struct NVMeController *ctrl)
{
    return likely(nvme_ctrl_state(ctrl) == NVME_CTRL_LIVE) ? TRUE : FALSE;
}

/*
 * nvme_fail_nonready_command - reject a submission while the ctrl is not LIVE.
 *
 * For transient states (CONNECTING / RESETTING / NEW) destroys the freshly
 * allocated request and returns IOERR_UNITBUSY so the caller passes that
 * back to the originating IOStdReq (AmigaOS-side may retry).
 *
 * For terminal states (DELETING / DELETING_NOIO / DEAD) — and for any
 * request flagged noretry — marks the request with NVME_SC_HOST_PATH_ERROR
 * and routes it through nvme_complete_rq, which replies the io and
 * pool_frees the request via the normal completion path; returns
 * NVME_IO_ASYNC so the caller does not touch io again.
 */
static BYTE nvme_fail_nonready_command(struct nvme_request *req)
{
    BOOL terminal = nvme_state_terminal(req->ac);
    BOOL noretry = nvme_req_noretry(req);

    /* Scrub the per-request bookkeeping; both branches assume a clean
     * slate.  Inspect noretry first because it lives in flags. */
    req->status = 0;
    req->retries = 0;
    req->flags = 0;

    if (!terminal && !noretry)
    {
        nvme_req_destroy(req);
        return IOERR_UNITBUSY;
    }

    req->status = NVME_SC_HOST_PATH_ERROR;
    nvme_complete_rq(req);
    return NVME_IO_ASYNC;
}

/* ---------------------------------------------------------------- *
 *  Section 5: chunked-I/O scheduler (parent context + sibling      *
 *             dispatch/refill)                                     *
 * ---------------------------------------------------------------- */

/*
 * NVME_MAX_INFLIGHT_PER_IO - cap on sibling chunk-commands kept in
 * flight for a single Amiga BeginIO that exceeds the controller MDTS.
 *
 * 16 chosen as the sweet spot: the device gets enough pipelining to
 * hide PCIe round-trip latency, while bounce-buffer memory pressure
 * stays bounded (16 × MDTS = ~2 MB at the common 128 KB MDTS) and the
 * 256-slot I/O queue still has 240 tags free for concurrent BeginIOs
 * and admin traffic.
 */
#define NVME_MAX_INFLIGHT_PER_IO 16u

/*
 * nvme_io_context_pump - dispatch up to NVME_MAX_INFLIGHT_PER_IO sibling
 * commands for a chunked BeginIO.  Called once from nvme_io_submit_rw
 * to start the I/O, and again from nvme_complete_rq on each sibling's
 * CQE to refill the slot just freed.
 *
 * On synchronous failure with no sibling inflight, latches ctx->first_error
 * and returns an IOERR_* so submit_rw can free @ctx and the caller can
 * reply_io with the error.  Otherwise returns NVME_IO_ASYNC and the
 * completion path takes ownership.
 */
BYTE nvme_io_context_pump(struct nvme_io_context *ctx)
{
    struct NVMeUnit *unit = ctx->unit;
    struct NVMeController *ctrl = unit->ctrl;
    struct ExecBase *SysBase = ctx->sysBase;
    const u8 shift = (u8)unit->blockShift;
    const BOOL is_wz = (ctx->opcode == nvme_cmd_write_zeroes);
    /* Cap siblings per request at the queue's in-flight limit (1 under
     * NVME_QUIRK_QDEPTH_ONE) as well as the chunk-pipeline depth. */
    const u16 io_max = ctrl->io_max_inflight;
    const u16 sib_cap = io_max < NVME_MAX_INFLIGHT_PER_IO ? io_max
                                                          : NVME_MAX_INFLIGHT_PER_IO;

    while (ctx->dispatched < ctx->total_bytes && ctx->inflight < sib_cap)
    {
        const u32 remaining = ctx->total_bytes - ctx->dispatched;
        const u64 next_lba = ctx->start_lba + (u64)(ctx->dispatched >> shift);
        /* Per-chunk byte cap: Write Zeroes is bounded by max_zeroes_sectors/NLB
         * and carries no data; read/write is bounded by MDTS and, under
         * NVME_QUIRK_STRIPE_SIZE, the next stripe boundary from next_lba. */
        const u32 chunk_cap = is_wz ? unit->wz_max_bytes
                                    : nvme_rw_chunk_cap(ctrl, shift, next_lba);
        u32 next_bytes = remaining;
        if (chunk_cap && next_bytes > chunk_cap)
            next_bytes = chunk_cap;
        const u32 next_blocks = next_bytes >> shift;
        APTR next_buf = (APTR)((ULONG)ctx->user_data + ctx->dispatched);

        BYTE err;
        struct nvme_request *req = nvme_req_alloc_io(unit, NULL, &err);
        if (!req)
        {
            /* tag / pool pressure: if we already have siblings in
             * flight, let them drain and re-pump from CQE.  With
             * nothing in flight no CQE will re-pump us — park the
             * context on ctrl->ctx_stalled; the unit task re-pumps
             * it as completions free slots. */
            if (ctx->inflight == 0)
            {
                ctx->stalled = TRUE;
                AddTail((struct List *)&ctrl->ctx_stalled, (struct Node *)ctx);
                return NVME_IO_ASYNC;
            }
            break;
        }
        req->ctx = ctx;

        BYTE serr = 0;
        if (unlikely(is_wz))
            nvme_setup_write_zeroes(req, next_lba, next_blocks);
        else
            serr = nvme_setup_rw(req, next_lba, next_blocks, ctx->opcode, next_buf);
        if (serr)
        {
            nvme_req_destroy(req);
            ctx->first_error = serr;
            if (ctx->inflight == 0)
                return serr;
            /* Some siblings still flying; latch so refill stops and
             * let them drain. */
            break;
        }

        ctx->dispatched += next_bytes;
        ctx->inflight++;

        KprintfT("[nvme] ctx_pump: dispatched chunk ctx=%lx cid=0x%lx offset=%lu bytes=%lu inflight=%lu\n",
                 (ULONG)ctx, (ULONG)req->cid,
                 (ULONG)(ctx->dispatched - next_bytes),
                 (ULONG)next_bytes, (ULONG)ctx->inflight);

        BYTE suberr = nvme_submit_io(req);
        if (suberr != NVME_IO_ASYNC)
        {
            /* Rollback accounting; the request has not entered the SQ.
             * nvme_submit_io already destroyed @req. */
            ctx->dispatched -= next_bytes;
            ctx->inflight--;

            if (suberr == IOERR_UNITBUSY)
            {
                /* SQ full: pressure, not an error.  Flying siblings
                 * re-pump from their CQEs; with nothing in flight,
                 * park for the unit task instead. */
                if (ctx->inflight == 0)
                {
                    ctx->stalled = TRUE;
                    AddTail((struct List *)&ctrl->ctx_stalled, (struct Node *)ctx);
                    return NVME_IO_ASYNC;
                }
                break;
            }

            ctx->first_error = suberr;
            if (ctx->inflight == 0)
                return suberr;
            /* In-flight siblings will fire CQEs and re-pump us.
             * Latched so they don't try to dispatch more either. */
            break;
        }
    }
    return NVME_IO_ASYNC;
}

/*
 * nvme_io_finish - set a finished client request's outcome, before its reply.
 *
 * @io:     the client's request
 * @error:  the operation's io_Error, 0 on success
 * @actual: the bytes moved on success
 *
 * An HD_SCSICMD completes through its SCSI target (nvme_scsi_finish()): its
 * scsi_Actual, status and sense data, and io_Error; any other request gets
 * io_Error @error and io_Actual @actual, 0 on a failure.
 */
void nvme_io_finish(struct IOStdReq *io, BYTE error, ULONG actual)
{
    if (io->io_Command == HD_SCSICMD)
    {
        nvme_scsi_finish(io, error);
        return;
    }
    io->io_Error = error;
    io->io_Actual = error ? 0 : actual;
}

/*
 * nvme_io_context_finish - last sibling completed: stamp io_Error and
 * io_Actual, ReplyMsg the originating IOStdReq, and slab_free @ctx.
 */
void nvme_io_context_finish(struct nvme_io_context *ctx)
{
    struct NVMeController *ctrl = ctx->unit->ctrl;
    struct ExecBase *SysBase = ctx->sysBase;
    struct IOStdReq *io = ctx->io;
    BYTE err = ctx->first_error;

    /* Whole-buffer post-DMA invalidate for a precached read — the per-chunk
     * cleanup skipped it (nvme_cleanup_cmd).  All siblings have completed
     * (inflight == 0), so the device is done writing the buffer. */
    if (ctx->data_precached && ctx->opcode == nvme_cmd_read)
        nvme_cache_inval(ctx->user_data, ctx->total_bytes);

    nvme_io_finish(io, err, ctx->total_bytes);

    KprintfT("[nvme] ctx_finish: io=%lx err=%ld actual=%lu (ctx=%lx)\n",
             (ULONG)io, (LONG)err, (ULONG)io->io_Actual, (ULONG)ctx);

    nvme_reply(ctx->unit->device, io);
#ifdef PROFILE
    ctrl->reply_stamp = get_time(&ctrl->clock) | 1;
#endif
    slab_free(&ctrl->ctx_slab, ctx);
}

/* ---------------------------------------------------------------- *
 *  Section 6: public I/O dispatchers                               *
 * ---------------------------------------------------------------- */

/*
 * nvme_io_submit_rw - read/write submission with transparent MDTS split.
 *
 * Small I/Os (size <= MDTS) take the single-shot fast path: one
 * nvme_request, no parent context, freed by the completion path.
 *
 * Larger I/Os allocate a parent nvme_io_context and hand off to
 * nvme_io_context_pump, which keeps up to NVME_MAX_INFLIGHT_PER_IO
 * sibling chunks in flight; each sibling carries its own tag, PRPs,
 * and bounce buffer.  On every sibling CQE, nvme_complete_rq
 * decrements ctx->inflight, refills the slot via _pump, and replies
 * the originating IOStdReq via _finish once the last sibling lands.
 *
 * Validates its arguments before allocating any request: a zero-length
 * transfer returns IOERR_BADLENGTH; a NULL @buffer (a caller error, not a
 * zero-fill request) or an LBA range past the namespace returns
 * IOERR_BADADDRESS, and a write into a virtual drive TDERR_WriteProt.
 *
 * Returns NVME_IO_ASYNC on success or IOERR_* on synchronous failure.
 */
/*
 * nvme_write_allowed - the write fence
 *
 * A virtual drive's blocks belong to nvmevd.device: on the namespace itself they
 * are read-only to every client but that device (mounter/vdrive/vdrive.h).
 */
static BOOL nvme_write_allowed(struct NVMeUnit *unit, struct IOStdReq *io, u64 lba, u64 blocks)
{
    return VDriveWriteAllowed(unit->vdParent, (struct IORequest *)io, lba << unit->blockShift,
                              blocks << unit->blockShift);
}

BYTE nvme_io_submit_rw(struct NVMeUnit *unit, struct IOStdReq *io,
                       u64 lba, ULONG blocks, u8 opcode, void *buffer)
{
    struct NVMeController *ctrl = unit->ctrl;
    struct ExecBase *SysBase = unit->sysBase;
    const ULONG bytes = blocks << unit->blockShift;
    /* MDTS ceiling, further reduced to the next stripe boundary under
     * NVME_QUIRK_STRIPE_SIZE.  A transfer that fits within one cap from its
     * start LBA is a single command; otherwise it is chunked (boundary-aligned). */
    const u32 cap = nvme_rw_chunk_cap(ctrl, (u8)unit->blockShift, lba);

    if (unlikely(bytes == 0))
    {
        KprintfT("[nvme] %s: zero-length transfer (blocks=%lu blockShift=%lu)\n",
                 __func__, blocks, (ULONG)unit->blockShift);
        return IOERR_BADLENGTH;
    }

    if (unlikely(buffer == NULL))
    {
        KprintfT("[nvme] %s: NULL buffer for opcode 0x%02lx (unit %ld)\n",
                 __func__, (ULONG)opcode, unit->unitNumber);
        return IOERR_BADADDRESS;
    }

    if (unlikely(unit->logicalSectors > 0 && lba + blocks > unit->logicalSectors))
    {
        KprintfT("[nvme] %s: LBA out of range (lba=0x%08lx%08lx blocks=%lu logicalSectors=%lu)\n",
                 __func__, (ULONG)(lba >> 32), (ULONG)lba, blocks,
                 (ULONG)unit->logicalSectors);
        return IOERR_BADADDRESS;
    }

    if (opcode == nvme_cmd_write && !nvme_write_allowed(unit, io, lba, blocks))
        return TDERR_WriteProt;

    /* Single-shot fast path. */
    if (cap == 0 || bytes <= cap)
    {
        BYTE err;
        struct nvme_request *req = nvme_req_alloc_io(unit, io, &err);
        if (!req)
            return err;

        if (unlikely(!nvme_check_ready(ctrl)))
            return nvme_fail_nonready_command(req);

        KprintfT("[nvme] io_submit_rw: single-shot io_Length=%lu lba=0x%08lx%08lx\n",
                 bytes, (ULONG)(lba >> 32), (ULONG)lba);

        BYTE serr = nvme_setup_rw(req, lba, blocks, opcode, buffer);
        if (serr)
        {
            nvme_req_destroy(req);
            return serr;
        }
        return nvme_submit_io(req);
    }

    /* Multi-chunk path.  Readiness check up front — the pump itself
     * has no nvme_request yet to route through nvme_fail_nonready_command. */
    if (unlikely(!nvme_check_ready(ctrl)))
        return nvme_state_terminal(ctrl) ? IOERR_BADADDRESS : IOERR_UNITBUSY;

    struct nvme_io_context *ctx = slab_zalloc(&ctrl->ctx_slab);
    if (!ctx)
        return IOERR_SELFTEST;

    ctx->io = io;
    ctx->unit = unit;
    ctx->sysBase = ctrl->sysBase;
    ctx->start_lba = lba;
    ctx->total_bytes = (u32)bytes;
    ctx->opcode = opcode;
    ctx->user_data = buffer;

    /* When the whole transfer is directly DMA-able, cache-prepare the entire
     * contiguous user buffer in ONE call here instead of once per 128 KB chunk.
     * Siblings then skip their per-chunk data flush, and the post-DMA invalidate
     * is done once in nvme_io_context_finish. */
    if (!nvme_needs_bounce(&ctrl->dma_ctx, buffer, (ULONG)bytes, opcode == nvme_cmd_write))
    {
        /* NoSync: the first chunk's SQE flush closes the barrier before any
         * doorbell; if the pump never submits, nothing was armed */
        nvme_cache_flush_ns(buffer, (ULONG)bytes, opcode == nvme_cmd_write);
        ctx->data_precached = 1;
    }

    KprintfT("[nvme] io_submit_rw: ctx=%lx io_Length=%lu chunk_cap=%lu precached=%lu — multi-chunk\n",
             (ULONG)ctx, bytes, (ULONG)cap, (ULONG)ctx->data_precached);

    BYTE err = nvme_io_context_pump(ctx);
    if (err != NVME_IO_ASYNC)
    {
        slab_free(&ctrl->ctx_slab, ctx);
        return err;
    }
    return NVME_IO_ASYNC;
}

/*
 * nvme_io_submit_flush - one-call NVMe Flush submission.
 */
BYTE nvme_io_submit_flush(struct NVMeUnit *unit, struct IOStdReq *io)
{
    BYTE err;
    struct nvme_request *req = nvme_req_alloc_io(unit, io, &err);
    if (!req)
        return err;

    if (unlikely(!nvme_check_ready(unit->ctrl)))
        return nvme_fail_nonready_command(req);

    nvme_setup_flush(req);
    return nvme_submit_io(req);
}

/*
 * nvme_io_submit_write_zeroes - zero [lba, lba+blocks) with no data transfer.
 *
 * Honors two quirks:
 *  - NVME_QUIRK_DEALLOCATE_ZEROES: the controller guarantees deallocated blocks
 *    read back as zeroes, so a single DSM-Deallocate zeroes the range (faster).
 *  - NVME_QUIRK_DISABLE_WRITE_ZEROES (and devices lacking Write Zeroes): seen as
 *    ctrl->max_zeroes_sectors == 0 → reported unsupported (IOERR_NOCMD).
 * Otherwise issues Write Zeroes, splitting ranges larger than one command's
 * cap through the shared chunk scheduler.
 *
 * Like nvme_io_submit_rw, validates length and namespace bounds itself:
 * zero blocks → IOERR_BADLENGTH, an LBA range past the namespace →
 * IOERR_BADADDRESS, a range in a virtual drive → TDERR_WriteProt.
 */
BYTE nvme_io_submit_write_zeroes(struct NVMeUnit *unit, struct IOStdReq *io,
                                 u64 lba, ULONG blocks)
{
    struct NVMeController *ctrl = unit->ctrl;

    if (unlikely(blocks == 0))
    {
        KprintfT("[nvme] %s: zero-length write-zeroes\n", __func__);
        return IOERR_BADLENGTH;
    }

    if (unlikely(unit->logicalSectors > 0 && lba + blocks > unit->logicalSectors))
    {
        KprintfT("[nvme] %s: write-zeroes LBA out of range (lba=0x%08lx%08lx blocks=%lu logicalSectors=%lu)\n",
                 __func__, (ULONG)(lba >> 32), (ULONG)lba, blocks,
                 (ULONG)unit->logicalSectors);
        return IOERR_BADADDRESS;
    }

    if (!nvme_write_allowed(unit, io, lba, blocks))
        return TDERR_WriteProt;

    if (ctrl->quirks & NVME_QUIRK_DEALLOCATE_ZEROES)
    {
        struct nvme_dsm_range *ranges =
            dma_zalloc(ctrl->dmaPool, NVME_CTRL_PAGE_SIZE,
                       sizeof(*ranges) * NVME_DSM_MAX_RANGES);
        if (!ranges)
            return IOERR_SELFTEST;
        ranges[0].cattr = le32(0);
        ranges[0].nlb = le32(blocks);
        ranges[0].slba = le64(lba);
        return nvme_io_submit_dsm(unit, io, ranges, 1);
    }

    if (ctrl->max_zeroes_sectors == 0)
    {
        KprintfT("[nvme] %s: write-zeroes unsupported (max_zeroes_sectors=0)\n", __func__);
        return IOERR_NOCMD;
    }

    const ULONG bytes = blocks << unit->blockShift;
    /* Single-shot fast path. */
    if (bytes <= unit->wz_max_bytes)
    {
        BYTE err;
        struct nvme_request *req = nvme_req_alloc_io(unit, io, &err);
        if (!req)
            return err;
        if (unlikely(!nvme_check_ready(ctrl)))
            return nvme_fail_nonready_command(req);
        nvme_setup_write_zeroes(req, lba, blocks);
        return nvme_submit_io(req);
    }

    /* Multi-chunk via the shared scheduler (ctx->opcode steers the pump). */
    if (unlikely(!nvme_check_ready(ctrl)))
        return nvme_state_terminal(ctrl) ? IOERR_BADADDRESS : IOERR_UNITBUSY;

    struct nvme_io_context *ctx = slab_zalloc(&ctrl->ctx_slab);
    if (!ctx)
        return IOERR_SELFTEST;
    ctx->io = io;
    ctx->unit = unit;
    ctx->sysBase = ctrl->sysBase;
    ctx->start_lba = lba;
    ctx->total_bytes = (u32)bytes;
    ctx->opcode = nvme_cmd_write_zeroes;
    ctx->user_data = NULL;

    BYTE err = nvme_io_context_pump(ctx);
    if (err != NVME_IO_ASYNC)
    {
        slab_free(&ctrl->ctx_slab, ctx);
        return err;
    }
    return NVME_IO_ASYNC;
}

/*
 * nvme_io_submit_dsm - one-call DSM (Deallocate / discard) submission.
 *
 * @ranges must be a dma_zalloc'd page-aligned buffer of size
 * sizeof(*ranges) * NVME_DSM_MAX_RANGES (4 KiB) with the first @nr
 * slots filled by the caller and slots [nr..MAX-1] left zero (the
 * dma_zalloc guarantee).
 *
 * A range in a virtual drive refuses the whole request with TDERR_WriteProt.
 *
 * Takes ownership of @ranges unconditionally: on NVME_IO_ASYNC the
 * completion path frees it; on any error return the function frees
 * it before returning.  Caller must not touch @ranges after this call.
 */
BYTE nvme_io_submit_dsm(struct NVMeUnit *unit, struct IOStdReq *io,
                        struct nvme_dsm_range *ranges, u16 nr)
{
    for (u16 i = 0; i < nr; i++)
    {
        if (!nvme_write_allowed(unit, io, le64(ranges[i].slba), le32(ranges[i].nlb)))
        {
            dma_free(unit->ctrl->dmaPool, ranges);
            return TDERR_WriteProt;
        }
    }

    BYTE err;
    struct nvme_request *req = nvme_req_alloc_io(unit, io, &err);
    if (!req)
    {
        dma_free(unit->ctrl->dmaPool, ranges);
        return err;
    }

    if (unlikely(!nvme_check_ready(unit->ctrl)))
    {
        dma_free(unit->ctrl->dmaPool, ranges);
        return nvme_fail_nonready_command(req);
    }

    if (nvme_setup_dsm(req, ranges, nr) != 0)
    {
        dma_free(unit->ctrl->dmaPool, ranges);
        nvme_req_destroy(req);
        return IOERR_SELFTEST;
    }

    /* nvme_setup_dsm attached @ranges to req->prp_pages[0]; from here
     * the request owns it and nvme_req_destroy / nvme_cleanup_cmd free
     * it via nvme_req_free_dma_buffers. */
    return nvme_submit_io(req);
}
