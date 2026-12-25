/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2021 Micron Technology, Inc.
 */

#include <hse/logging/logging.h>
#include <hse/mpool/mpool.h>
#include <hse/util/event_counter.h>
#include <hse/util/page.h>
#include <hse/util/platform.h>
#include <hse/util/slab.h>
#include <hse/util/storage.h>
#include <hse/util/vlb.h>

#include "wal.h"
#include "wal_buffer.h"
#include "wal_file.h"
#include "wal_io.h"
#include "wal_omf.h"

/* Large ranges are split into writes of this size, which are done in parallel. */
#define WAL_WRITE_CHUNK (1ul << MB_SHIFT)
#define WAL_MBIO_DEPTH  16

/* Wait this many iterations for a record before going to sleep. */
#define WAL_SPIN_MAX 10000

/* clang-format off */

struct wal_buffer {
    atomic_ulong  wb_offset_head HSE_ACP_ALIGNED;
    atomic_ulong  wb_offset_tail HSE_L1D_ALIGNED;

    atomic_ulong  wb_doff HSE_L1D_ALIGNED;
    atomic_ulong  wb_foff;
    char         *wb_buf;
    atomic_ulong  wb_curgen;
    atomic_int    wb_flushing;
    atomic_int    wb_wrap;
    atomic_ulong  wb_flushb;
    atomic_ulong  wb_flushc;

    struct work_struct  wb_fwork HSE_L1D_ALIGNED;
    struct wal_bufset  *wb_bs;
    struct wal_io      *wb_io;
    uint32_t            wb_index;

    /* TODO: Need to ensure there can never be more c0kvms
     * inflight than we can track...
     */
    atomic_ulong wb_genlenv[32] HSE_L1D_ALIGNED;
    atomic_ulong wb_genoffv[32];
};

struct wal_bufset {
    struct workqueue_struct *wbs_flushwq; /* NULL if wbs_mbio is set */
    struct mpool_mbio       *wbs_mbio;
    struct workqueue_struct *wbs_zerowq;

    uint32_t    wbs_buf_durbytes;

    size_t      wbs_buf_sz;
    size_t      wbs_buf_allocsz;

    atomic_ulong *wbs_ingestgen;
    atomic_long   wbs_err;

    uint32_t          wbs_bufc;
    struct wal_buffer wbs_bufv[];
};

/* clang-format on */

/* A range of a buffer with complete records of a single gen */
struct wal_buffer_range {
    char *buf;
    uint64_t len;
    uint64_t gen;
    struct wal_minmax_info info;
    bool wrap;
};

/*
 * Get the next range to flush, which starts at the flush offset and ends at or
 * before 'coff', and advance the flush offset.
 *
 * Waits for the range to be completely filled by the client threads without any
 * gap or holes.
 */
static merr_t
wal_buffer_range_next(struct wal_buffer *wb, uint64_t coff, struct wal_buffer_range *range)
{
    struct wal_rechdr_omf *rhdr;
    struct wal_minmax_info info = {};
    char *buf;
    uint64_t foff, prev_foff, cgen, rgen, start_foff, buflen, flags;
    uint32_t rhlen, dur_bytes;
    size_t bufsz, bufasz;
    uint32_t spins = 0;
    bool wrap;

    rhlen = wal_rechdr_len(WAL_VERSION);
    dur_bytes = wb->wb_bs->wbs_buf_durbytes;
    bufsz = wb->wb_bs->wbs_buf_sz;
    bufasz = wb->wb_bs->wbs_buf_allocsz;

    foff = atomic_read(&wb->wb_foff);
    info.min_seqno = info.min_gen = info.min_txid = UINT64_MAX;
    info.max_seqno = info.max_gen = info.max_txid = 0;
    wrap = false;

    assert(foff < coff);

    cgen = 0;
    prev_foff = foff;
    start_foff = foff;

    while (foff < coff) {
        bool skiprec = false;
        uint64_t recoff;

        buf = wb->wb_buf + (foff % bufsz);
        rhdr = (void *)buf;

        while ((recoff = omf64_to_cpu(atomic_read((atomic_ulong *)&rhdr->rh_off))) != foff) {
            if (recoff >= WAL_ROFF_RECOV_ERR) {
                if (recoff == WAL_ROFF_RECOV_ERR) {
                    skiprec = true;
                } else {
                    return merr(ENODATA);
                }
                break;
            }

            /* The writer may need this very CPU, all the more if this is a thread of the
             * application with a higher priority.
             */
            if (HSE_LIKELY(++spins < WAL_SPIN_MAX))
                cpu_relax();
            else
                usleep(20);
        }

        /* Set the BOR flag in the first record */
        if (prev_foff == foff) {
            flags = omf_rh_flags(rhdr);
            flags |= WAL_FLAGS_BORG;
            omf_set_rh_flags(rhdr, flags);
        }

        rgen = omf_rh_gen(rhdr);
        assert(rgen);
        cgen = cgen ?: rgen;

        /* Mark flush boundary on encountering a gen increase */
        if (rgen > cgen)
            break;

        if ((foff - start_foff) >= dur_bytes)
            break;

        info.min_gen = min_t(uint64_t, info.min_gen, rgen);
        info.max_gen = max_t(uint64_t, info.max_gen, rgen);

        if (!skiprec) {
            uint32_t rtype = omf_rh_type(rhdr);

            /* Determine min/max seqno from non-tx op and tx-commit record */
            wal_update_minmax_seqno(buf, rtype, &info);

            /* Determine min/max txid from tx op and tx-meta record */
            wal_update_minmax_txid(buf, rtype, &info);
        }

        prev_foff = foff;
        foff += (rhlen + omf_rh_len(rhdr));

        if ((foff % bufsz) < (prev_foff % bufsz)) {
            wrap = true;
            break;
        }
    }
    assert(foff <= coff);

    rhdr = (void *)(wb->wb_buf + prev_foff % bufsz);

    /* Set the EOR flag in the last record */
    flags = omf_rh_flags(rhdr);
    flags |= WAL_FLAGS_EORG;
    omf_set_rh_flags(rhdr, flags);

    /* Set flush offset to the next record */
    foff = prev_foff + (rhlen + omf_rh_len(rhdr));
    atomic_set(&wb->wb_foff, foff);
    assert(foff > start_foff);

    buf = wb->wb_buf + (start_foff % bufsz);
    buflen = foff - start_foff; /* foff is exclusive */

    if (buf + buflen - wb->wb_buf > bufasz) {
        assert(buf + buflen - wb->wb_buf <= bufasz);
        return merr(EBUG);
    }

    range->buf = buf;
    range->len = buflen;
    range->gen = cgen;
    range->info = info;
    range->wrap = !!atomic_read(&wb->wb_wrap);

    atomic_set(&wb->wb_wrap, wrap ? 1 : 0);

    return 0;
}

/*
 * Flush worker routine - for a specific buffer
 *
 * Queues an IO work to the log writer thread for each range.
 */
static void
wal_buffer_flush_worker(struct work_struct *work)
{
    struct wal_buffer *wb;
    uint64_t coff, foff, flushb = 0;
    merr_t err = 0;

    wb = container_of(work, struct wal_buffer, wb_fwork);

    coff = atomic_read(&wb->wb_offset_head);

    if (coff == atomic_read(&wb->wb_foff)) {
        atomic_set(&wb->wb_flushing, 0);
        return;
    }

    while ((foff = atomic_read(&wb->wb_foff)) < coff) {
        struct wal_buffer_range range;

        err = wal_buffer_range_next(wb, coff, &range);
        if (err)
            goto exit;

        err = wal_io_enqueue(wb->wb_io, range.buf, range.len, range.gen, &range.info, range.wrap);
        if (err)
            goto exit;

        flushb += range.len;
    }

    assert(foff == coff);

#ifndef NDEBUG
    if (atomic_inc_return(&wb->wb_flushc) % 1536 == 0)
        log_debug(
            "Flush stats: coff %lu,%lu foff %lu doff %lu igen %lu",
            atomic_read(&wb->wb_offset_head), atomic_read(&wb->wb_offset_tail), foff,
            atomic_read(&wb->wb_doff), atomic_read(wb->wb_bs->wbs_ingestgen));
#endif

exit:
    if (err)
        atomic_set(&wb->wb_bs->wbs_err, err);
    atomic_set(&wb->wb_flushb, flushb);
    atomic_set(&wb->wb_flushing, 0);
}

/* Start to write all but the last chunk, and return the last one in 'fio'. */
static merr_t
wal_bufset_write_start(struct mpool_mbio *mbio, struct wal_file_io *fio, struct mpool_mbio_tag *tag)
{
    while (fio->len > WAL_WRITE_CHUNK) {
        merr_t err;

        err = mpool_mbio_file_write(mbio, fio->mpf, fio->off, fio->buf, WAL_WRITE_CHUNK, tag);
        if (err)
            return err;

        fio->buf += WAL_WRITE_CHUNK;
        fio->off += WAL_WRITE_CHUNK;
        fio->len -= WAL_WRITE_CHUNK;
    }

    return 0;
}

merr_t
wal_bufset_flush_sync(struct wal_bufset *wbs)
{
    struct mpool_mbio *mbio = wbs->wbs_mbio;
    uint64_t coffv[WAL_BUF_MAX];
    merr_t err;
    bool done;

    INVARIANT(mbio);

    /* No I/O may be in progress on return, see wal_file_zero_ahead(). */

    if ((err = atomic_read(&wbs->wbs_err)))
        return err;

    wal_bufset_curoff(wbs, NELEM(coffv), coffv);

    /* A round writes one range of each buffer.  The next range of a buffer must wait,
     * because it can share a page with the previous one, or need a new file.
     */
    do {
        struct mpool_mbio_tag tagv[WAL_BUF_MAX] = { 0 };
        bool startedv[WAL_BUF_MAX] = { 0 };
        struct wal_file_io last = { 0 };
        int lastx = -1;

        done = true;

        for (int i = 0; i < wbs->wbs_bufc && !err; ++i) {
            struct wal_buffer *wb = wbs->wbs_bufv + i;
            struct wal_buffer_range range;
            struct wal_file_io fio;

            if (atomic_read(&wb->wb_foff) >= coffv[i])
                continue;

            err = wal_buffer_range_next(wb, coffv[i], &range);
            if (err)
                break;

            err = wal_io_start(
                wb->wb_io, range.buf, range.len, range.gen, &range.info, range.wrap, &fio);
            if (err)
                break;

            startedv[i] = true;

            if (atomic_read(&wb->wb_foff) < coffv[i])
                done = false;

            /* This thread has to wait anyway, so it does the last write of the round
             * itself.  In particular, a sync of a single dirty buffer costs just that.
             */
            if (last.len > 0) {
                err = mpool_mbio_file_write(
                    mbio, last.mpf, last.off, last.buf, last.len, &tagv[lastx]);
                if (err)
                    break;
            }

            last = fio;
            lastx = i;

            err = wal_bufset_write_start(mbio, &last, &tagv[i]);
        }

        while (!err && last.len > 0) {
            size_t cc;

            err = mpool_file_write(last.mpf, last.off, last.buf, last.len, &cc);
            if (!err) {
                assert(PAGE_ALIGNED(cc));
                last.buf += cc;
                last.off += cc;
                last.len -= cc;
            }
        }

        /* An error affects all buffers, because the waiters depend on all of them.  The
         * first one to be accounted for is the one that is certainly complete.
         */
        for (int i = wbs->wbs_bufc - 1; i >= 0; --i) {
            merr_t err2;

            if (!startedv[i])
                continue;

            err2 = mpool_mbio_wait(mbio, &tagv[i]);
            err = err ?: err2;
            wal_io_end(wbs->wbs_bufv[i].wb_io, err);
        }

        for (int i = 0; i < wbs->wbs_bufc && !err; ++i) {
            if (startedv[i])
                wal_io_zero_ahead(wbs->wbs_bufv[i].wb_io);
        }
    } while (!err && !done);

    if (err)
        atomic_set(&wbs->wbs_err, err);

    return err;
}

/*
 * WAL bufset routines
 */

struct wal_bufset *
wal_bufset_open(
    struct wal_fileset *wfset,
    size_t bufsz,
    uint32_t dur_bytes,
    atomic_ulong *ingestgen,
    struct wal_iocb *iocb,
    struct mpool *mp)
{
    struct wal_bufset *wbs;
    uint32_t i, j, k;
    size_t sz;
    uint32_t threads;
    merr_t err;

    sz = sizeof(*wbs) + sizeof(*wbs->wbs_bufv) * WAL_NODE_MAX * WAL_BPN_MAX;

    wbs = aligned_alloc(__alignof__(*wbs), roundup(sz, __alignof__(*wbs)));
    if (!wbs)
        return NULL;

    memset(wbs, 0, sz);
    atomic_set(&wbs->wbs_err, 0);
    wbs->wbs_ingestgen = ingestgen;

    wbs->wbs_buf_sz = bufsz;
    wbs->wbs_buf_allocsz = ALIGN(
        bufsz + wal_reclen(WAL_VERSION) + HSE_KVS_KEY_LEN_MAX + HSE_KVS_VALUE_LEN_MAX,
        2ul << MB_SHIFT);

    for (i = 0; i < WAL_NODE_MAX; ++i) {
        struct wal_buffer *wb;
        uint32_t index = i * WAL_BPN_MAX;

        wb = wbs->wbs_bufv + index;
        if (wb->wb_buf)
            continue;

        for (j = 0; j < WAL_BPN_MAX; ++j, ++wb) {
            atomic_set(&wb->wb_offset_head, PAGE_SIZE);
            atomic_set(&wb->wb_offset_tail, PAGE_SIZE);
            atomic_set(&wb->wb_doff, PAGE_SIZE);
            atomic_set(&wb->wb_foff, PAGE_SIZE);
            atomic_set(&wb->wb_curgen, 0);
            atomic_set(&wb->wb_flushb, 0);
            atomic_set(&wb->wb_flushc, 0);
            atomic_set(&wb->wb_flushing, 0);
            atomic_set(&wb->wb_wrap, 0);

            for (k = 0; k < NELEM(wb->wb_genlenv); ++k) {
                atomic_set(&wb->wb_genlenv[k], 0);
                atomic_set(&wb->wb_genoffv[k], 0);
            }

            wb->wb_index = index + j;
            wb->wb_bs = wbs;
            INIT_WORK(&wb->wb_fwork, wal_buffer_flush_worker);

            wb->wb_buf = vlb_alloc(wbs->wbs_buf_allocsz);
            if (!wb->wb_buf)
                goto errout;

            wbs->wbs_bufc++;
        }
    }

    assert(wbs->wbs_bufc > 0);
    if (wbs->wbs_bufc == 0)
        goto errout;

    wbs->wbs_buf_durbytes = dur_bytes / wbs->wbs_bufc;

    threads = wbs->wbs_bufc;

    /* With asynchronous I/O, the thread that calls wal_bufset_flush_sync() does all
     * the work.
     */
    wbs->wbs_mbio = mpool_mbio_create(mp, WAL_MBIO_DEPTH);
    if (wbs->wbs_mbio) {
        wbs->wbs_zerowq = alloc_workqueue("hse_wal_zero", 0, 1, 1);
        if (!wbs->wbs_zerowq)
            goto errout;

        wal_fileset_zerowq_set(wfset, wbs->wbs_zerowq);
        goto create_io;
    }

    /*
     * Setting both the "min" and "max" in flushwq to 'threads' enables WAL to recover from
     * crashes that happen in a few seconds after startup, i.e., if the crash happens before
     * the workqueue logic can grow the number of flushwq threads to "max", then there could
     * be pending requests in the flushwq yet to be processed and persisted into WAL.
     *
     * Note that setting `min' to 1 interferes with recovery only when such a short-lived
     * application expects WAL to recover all its data before the last timer sync, i.e.,
     * the app. doesn't issue periodic kvdb syncs using hse_kvdb_sync().
     */
    wbs->wbs_flushwq = alloc_workqueue("hse_wal_flush", 0, threads, threads);
    if (!wbs->wbs_flushwq)
        goto errout;

    err = wal_io_init(threads);
    if (err)
        goto errout;

create_io:
    for (i = 0; i < threads; i++) {
        struct wal_buffer *wb = wbs->wbs_bufv + i;

        wb->wb_io = wal_io_create(wfset, i, &wb->wb_doff, iocb, !wbs->wbs_mbio);
        if (!wb->wb_io)
            goto errout;
    }

    return wbs;

errout:
    wal_bufset_close(wbs);

    return NULL;
}

#ifndef NDEBUG
void
wal_bufset_stats_dump(struct wal_bufset *wbs)
{
    for (int i = 0; i < wbs->wbs_bufc; ++i) {
        struct wal_buffer *wb = wbs->wbs_bufv + i;

        log_debug(
            "WAL closing - Offsets (%d - %lu, %lu : %lu : %lu)", i,
            atomic_read(&wb->wb_offset_head), atomic_read(&wb->wb_offset_tail),
            atomic_read(&wb->wb_foff), atomic_read(&wb->wb_doff));
    }
}
#endif

void
wal_bufset_close(struct wal_bufset *wbs)
{
    if (!wbs)
        return;

    destroy_workqueue(wbs->wbs_mbio ? wbs->wbs_zerowq : wbs->wbs_flushwq);

    for (int i = 0; i < wbs->wbs_bufc; ++i) {
        struct wal_buffer *wb = wbs->wbs_bufv + i;

        wal_io_destroy(wb->wb_io);

        vlb_free(wb->wb_buf, wbs->wbs_buf_allocsz);
    }

    if (wbs->wbs_mbio)
        mpool_mbio_destroy(wbs->wbs_mbio);
    else
        wal_io_fini();
#ifndef NDEBUG
    wal_bufset_stats_dump(wbs);
#endif
    free(wbs);
}

/* A buffer counts as full 8M before its end, which leaves room for the largest record. */
static HSE_ALWAYS_INLINE size_t
wal_bufset_hwm(const struct wal_bufset *wbs)
{
    return wbs->wbs_buf_sz - (8u << MB_SHIFT);
}

/* Leave space for the next gen while this one is ingested. */
static HSE_ALWAYS_INLINE size_t
wal_bufset_genmax(const struct wal_bufset *wbs)
{
    return wal_bufset_hwm(wbs) / 2;
}

void *
wal_bufset_alloc(
    struct wal_bufset *wbs,
    size_t len,
    uint64_t *offout,
    uint32_t *wbidx,
    int64_t *cookie)
{
    const size_t hwm = wal_bufset_hwm(wbs);
    struct wal_buffer *wb;
    uint64_t offset;
    int slot;

    slot = *cookie;
    if (HSE_LIKELY(slot == -1)) {
        uint cpu, node;

        cpu = hse_getcpu(&node);

        slot = (node % WAL_NODE_MAX) * WAL_BPN_MAX + (cpu % WAL_BPN_MAX);
        *cookie = slot;
    }

    wb = wbs->wbs_bufv + slot;

    /* Do not claim space that cannot be used at once.  The writer would have to wait with a gap
     * in the buffer, which stops the flush.  Then the ingest, which frees the space, waits for
     * the flush forever.
     */
    do {
        const uint64_t tail = atomic_read_acq(&wb->wb_offset_tail);
        const uint64_t doff = atomic_read_acq(&wb->wb_doff);

        /* The others are never ahead of the head, provided that it is read last. */
        offset = atomic_read(&wb->wb_offset_head);
        if (offset - tail >= hwm || offset - doff >= hwm)
            return NULL;
    } while (!atomic_cas(&wb->wb_offset_head, offset, offset + len));

    *offout = offset;
    *wbidx = slot;

    return wb->wb_buf + (offset % wbs->wbs_buf_sz);
}

bool
wal_bufset_finish(struct wal_bufset *wbs, uint32_t wbidx, size_t len, uint64_t gen, uint64_t endoff)
{
    struct wal_buffer *wb = wbs->wbs_bufv + wbidx;
    const size_t genmax = wal_bufset_genmax(wbs);
    uint64_t genlen;
    uint32_t slot;

    slot = gen % NELEM(wb->wb_genoffv);

    /*
     * Record the maximum buffer offset for each gen in wb_genoffv[].
     * The ingest thread calls wal_cond_sync() on the ingesting gen (before starting ingest)
     * and waits for the offset recorded in wb_genoffv to become durable.
     */
    if (gen > atomic_read(&wb->wb_curgen) || (gen + 1 == atomic_read(&wb->wb_curgen))) {
        uint64_t off = atomic_read(&wb->wb_genoffv[slot]);

        while (endoff > off && !atomic_cas(&wb->wb_genoffv[slot], off, endoff))
            off = atomic_read(&wb->wb_genoffv[slot]);
    }

    while (gen > atomic_read(&wb->wb_curgen) &&
           !atomic_cas(&wb->wb_curgen, atomic_read(&wb->wb_curgen), gen))
        ; /* do nothing */

    assert(sizeof(wb->wb_genlenv) == sizeof(wb->wb_genoffv));
    genlen = atomic_fetch_add(&wb->wb_genlenv[slot], len);

    return genlen <= genmax && genlen + len > genmax;
}

bool
wal_bufset_gen_isfull(struct wal_bufset *wbs, uint32_t wbidx, uint64_t gen)
{
    struct wal_buffer *wb = wbs->wbs_bufv + wbidx;

    return atomic_read(&wb->wb_genlenv[gen % NELEM(wb->wb_genlenv)]) > wal_bufset_genmax(wbs);
}

void
wal_bufset_reclaim(struct wal_bufset *wbs, uint64_t gen)
{
    struct wal_buffer *wb;
    uint64_t n;
    int i;

    gen %= NELEM(wb->wb_genlenv);

    for (i = 0; i < wbs->wbs_bufc; ++i) {
        wb = wbs->wbs_bufv + i;
        if (!wb)
            continue;

        n = atomic_read(&wb->wb_genlenv[gen]);
        atomic_sub(&wb->wb_genlenv[gen], n);
        atomic_add(&wb->wb_offset_tail, n);
    }
}

bool
wal_bufset_is_sync(const struct wal_bufset *wbs)
{
    return wbs->wbs_mbio;
}

merr_t
wal_bufset_flush(struct wal_bufset *wbs, struct wal_flush_stats *wbfsp)
{
    struct workqueue_struct *wq;
    merr_t err;
    uint32_t i;

    if (!wbs)
        return merr(EINVAL);

    assert(!wbs->wbs_mbio);

    wq = wbs->wbs_flushwq;

    memset(wbfsp, 0, sizeof(*wbfsp));

    for (i = 0; i < wbs->wbs_bufc; ++i) {
        struct wal_buffer *wb = wbs->wbs_bufv + i;

        wbfsp->flush_soff[i] = atomic_read(&wb->wb_foff);

        if (wb->wb_buf && atomic_read(&wb->wb_offset_head) > PAGE_SIZE &&
            atomic_cas(&wb->wb_flushing, 0, 1))
        {
            atomic_set(&wb->wb_flushb, 0);
            queue_work(wq, &wb->wb_fwork);
        }
    }
    flush_workqueue(wq);

    if ((err = atomic_read(&wbs->wbs_err)))
        return err;

    wbfsp->bufsz = wbs->wbs_buf_sz;
    wbfsp->bufcnt = wbs->wbs_bufc;
    wbfsp->max_buflen = 0;
    wbfsp->flush_tlen = 0;

    for (i = 0; i < wbs->wbs_bufc; ++i) {
        struct wal_buffer *wb = wbs->wbs_bufv + i;
        uint64_t head, tail, flen;

        flen = atomic_read(&wb->wb_flushb);
        wbfsp->flush_tlen += flen;
        wbfsp->flush_len[i] = flen;

        tail = atomic_read_acq(&wb->wb_offset_tail);
        head = atomic_read(&wb->wb_offset_head);
        if (head - tail > wbfsp->max_buflen)
            wbfsp->max_buflen = head - tail;
    }

    return 0;
}

uint64_t
wal_bufset_maxlen(struct wal_bufset *wbs, uint64_t *bufsz)
{
    uint64_t maxlen = 0;

    for (int i = 0; i < wbs->wbs_bufc; ++i) {
        struct wal_buffer *wb = wbs->wbs_bufv + i;
        const uint64_t tail = atomic_read_acq(&wb->wb_offset_tail);
        const uint64_t head = atomic_read(&wb->wb_offset_head);

        maxlen = max_t(uint64_t, maxlen, head - tail);
    }

    *bufsz = wbs->wbs_buf_sz;

    return maxlen;
}

uint32_t
wal_bufset_curoff(struct wal_bufset *wbs, uint32_t offc, uint64_t *offv)
{
    INVARIANT(offc >= wbs->wbs_bufc);

    for (int i = 0; i < wbs->wbs_bufc; ++i) {
        struct wal_buffer *wb = wbs->wbs_bufv + i;

        offv[i] = atomic_read(&wb->wb_offset_head);
    }

    return wbs->wbs_bufc;
}

uint32_t
wal_bufset_flushoff(struct wal_bufset *wbs, uint32_t offc, uint64_t *offv)
{
    INVARIANT(offc >= wbs->wbs_bufc);

    for (int i = 0; i < wbs->wbs_bufc; ++i) {
        struct wal_buffer *wb = wbs->wbs_bufv + i;

        offv[i] = atomic_read(&wb->wb_foff);
    }

    return wbs->wbs_bufc;
}

uint32_t
wal_bufset_genoff(struct wal_bufset *wbs, uint64_t gen, uint32_t offc, uint64_t *offv)
{
    INVARIANT(offc >= wbs->wbs_bufc);

    for (int i = 0; i < wbs->wbs_bufc; ++i) {
        struct wal_buffer *wb = wbs->wbs_bufv + i;

        gen %= NELEM(wb->wb_genlenv);

        offv[i] = atomic_read(&wb->wb_genoffv[gen]);
    }

    return wbs->wbs_bufc;
}

uint32_t
wal_bufset_durcnt(struct wal_bufset *wbs, uint32_t offc, uint64_t *offv)
{
    int reached = 0;

    INVARIANT(offc >= wbs->wbs_bufc);

    for (int i = 0; i < wbs->wbs_bufc; ++i) {
        struct wal_buffer *wb = wbs->wbs_bufv + i;

        if (atomic_read(&wb->wb_doff) >= offv[i])
            reached++;
    }

    return reached;
}
