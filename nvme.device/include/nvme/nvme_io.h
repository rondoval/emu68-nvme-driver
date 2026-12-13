// SPDX-License-Identifier: GPL-2.0-only
#ifndef NVME_IO_H
#define NVME_IO_H

#include <nvme/nvme_core.h>     /* BOOL, u64, ULONG, u8 */
#include <dma_mem.h>            /* struct dma_mem_ctx, dma_addr_reachable */

struct nvme_dsm_range;
struct nvme_io_context;
struct nvme_request;
struct NVMeUnit;
struct IOStdReq;

/*
 * NVME_IO_ASYNC - submit returned successfully; the IOStdReq is now
 * owned by the completion path (reply_io will reply it).  Any other
 * BYTE return from a submit helper is an IOERR_* and the caller still
 * owns the IOStdReq.
 */
#define NVME_IO_ASYNC  ((BYTE)1)

/*
 * nvme_io_submit_rw / _flush / _dsm - public I/O submission helpers.
 *
 * Each handles request allocation, tag allocation, SQE setup, inflight
 * registration, submit, and synchronous-failure cleanup.  Returns
 * NVME_IO_ASYNC on success or an IOERR_* code (the request has been
 * freed; caller maps to reply_io / scsi_make_sense).
 *
 * nvme_io_submit_rw transparently splits transfers larger than MDTS
 * into sibling commands ridden by a parent nvme_io_context; up to
 * NVME_MAX_INFLIGHT_PER_IO siblings are kept in flight.
 *
 * nvme_io_submit_rw and nvme_io_submit_write_zeroes validate length and
 * namespace bounds themselves: a zero-length transfer returns
 * IOERR_BADLENGTH and an LBA range past the namespace returns
 * IOERR_BADADDRESS.  nvme_io_submit_rw additionally rejects a NULL
 * @buffer (a caller error, not a zero-fill request) with IOERR_BADADDRESS.
 * For nvme_io_submit_dsm the caller validates each range while building
 * the list.
 *
 * nvme_io_submit_dsm: @ranges must be a dma_zalloc'd page-aligned
 * buffer of size sizeof(*ranges) * NVME_DSM_MAX_RANGES (4 KiB) with
 * the first @nr slots filled by the caller; slots past @nr must
 * remain zero (the dma_zalloc guarantee — the device may DMA the
 * whole 4 KiB regardless of @nr).  The function takes ownership of
 * @ranges unconditionally: on NVME_IO_ASYNC the completion path
 * frees it; on any error return the function frees it before
 * returning.  Caller must not touch @ranges after the call.
 */
BYTE nvme_io_submit_rw(struct NVMeUnit *unit, struct IOStdReq *io,
                       u64 lba, ULONG blocks, u8 opcode, void *buffer);
BYTE nvme_io_submit_flush(struct NVMeUnit *unit, struct IOStdReq *io);

/*
 * nvme_io_finish - set a finished client request's outcome, before its reply.
 * An HD_SCSICMD completes through its SCSI target (nvme_scsi_finish()); any
 * other request gets io_Error @error and io_Actual @actual, 0 on a failure.
 * Every path that completes a client I/O request calls it.
 */
void nvme_io_finish(struct IOStdReq *io, BYTE error, ULONG actual);
BYTE nvme_io_submit_dsm(struct NVMeUnit *unit, struct IOStdReq *io,
                        struct nvme_dsm_range *ranges, u16 nr);
BYTE nvme_io_submit_write_zeroes(struct NVMeUnit *unit, struct IOStdReq *io,
                                 u64 lba, ULONG blocks);

/*
 * nvme_io_context_pump - dispatch as many chunk siblings as the
 * NVME_MAX_INFLIGHT_PER_IO cap allows.  Called from nvme_io_submit_rw
 * (initial) and nvme_complete_rq (refill on each sibling CQE).
 * NVME_IO_ASYNC if at least one sibling is now in flight; IOERR_* if
 * dispatch failed with no sibling inflight (caller frees @ctx).
 */
BYTE nvme_io_context_pump(struct nvme_io_context *ctx);

/*
 * nvme_io_context_finish - last sibling has completed: stamp
 * io_Error / io_Actual from ctx->first_error / ctx->total_bytes,
 * ReplyMsg the originating IOStdReq, and pool_free @ctx.
 */
void nvme_io_context_finish(struct nvme_io_context *ctx);

/*
 * nvme_resubmit_io - retry-path entry point.  Allocates a fresh tag
 * for @req (drain_cq already returned the previous one), patches
 * req->cmd.common.command_id, and submits.  On tag-pool exhaustion
 * routes @req through nvme_complete_rq with NVME_SC_HOST_PATH_ERROR
 * and returns NVME_IO_ASYNC.
 */
BYTE nvme_resubmit_io(struct nvme_request *req);

/*
 * Per-request lifecycle helpers shared with the admin path in
 * nvme_admin.c.  Tag allocation lives in nvme_queue.h.
 *
 * nvme_submit_io: write req->cmd into the SQ and ring the doorbell.
 * Returns NVME_IO_ASYNC on success (completion path owns @req); on
 * failure returns IOERR_* and has already nvme_req_destroy'd @req
 * (caller must not touch it).
 */
void nvme_req_destroy(struct nvme_request *req);
BYTE nvme_submit_io(struct nvme_request *req);

/*
 * nvme_cleanup_cmd - release per-command DMA resources after completion:
 * chained PRP-list pages, the Fast-RAM bounce buffer (with bounce->user
 * copy-back for reads), and post-DMA cache invalidate for non-bounced
 * reads.  Run exactly once on the final completion of a given DMA setup
 * (NOT on the retry path — nvme_retry_req re-rings the same SQE).
 */
void nvme_cleanup_cmd(struct nvme_request *req);

/*
 * nvme_needs_bounce - true if [@buffer, @buffer+@len) can't be DMA'd directly.
 *
 * Bounces buffers PCIe cannot reach (Amiga Chip RAM and any Zorro/accelerator
 * Fast RAM — only Emu68 Pi-DRAM is reachable; see dma_addr_reachable()).
 *
 * A read (device writes RAM) also needs a cache-line aligned start, stricter
 * than the PRP1 dword rule (NVMe Base 2.1 §4.3.1) on purpose: a buffer whose
 * start isn't 64-byte aligned shares its first/last cache line with neighbouring
 * data, and the invalidates around the DMA would drop a concurrent write to
 * that neighbour.  Block lengths are always a sector multiple (≥512 ⇒
 * 64-multiple), so a 64-aligned start makes the maintained range whole cache
 * lines.  A write (device reads RAM) is only cleaned before the DMA and never
 * invalidated, which is safe on a shared line, so it needs just the Dword
 * start PRP1 requires.  See the 68040.library CachePreDMA/PostDMA contract.
 *
 * @to_device: TRUE for a write, FALSE for a read or an unknown direction.
 */
static inline BOOL nvme_needs_bounce(struct dma_mem_ctx *ctx, const void *buffer, ULONG len,
                                     BOOL to_device)
{
    if (!dma_addr_reachable(ctx, (APTR)buffer, len))
        return TRUE;          /* unreachable by PCIe DMA (Chip / Zorro / accel RAM) */
    if (to_device)
        return ((ULONG)buffer & 3) != 0;              /* PRP1 must be Dword aligned */
    return ((ULONG)buffer & DMA_ALIGN_MIN_MASK) != 0; /* would share boundary lines */
}

#endif /* NVME_IO_H */
