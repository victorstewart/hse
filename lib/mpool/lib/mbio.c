/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2026 The HSE authors
 */

#define MTF_MOCK_IMPL_mpool

#include "build_config.h"

#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include <sys/uio.h>

#ifdef HAVE_IO_URING
#include <liburing.h>
#endif

#include <hse/error/merr.h>
#include <hse/logging/logging.h>
#include <hse/mpool/mpool.h>
#include <hse/util/assert.h>
#include <hse/util/event_counter.h>
#include <hse/util/platform.h>

#include "mblock_file.h"
#include "mblock_fset.h"
#include "mclass.h"
#include "mpool_internal.h"

#ifdef HAVE_IO_URING

#define MBIO_IOV_INLINE 8

/**
 * struct mbio_req - an mblock read or write that is in progress
 *
 * @next:  next free request
 * @tag:   where to account for the completion
 * @io:    target
 * @iov:   the caller's buffers, needed to continue after a short transfer
 * @iovc:  number of buffers
 * @write: write or read
 */
struct mbio_req {
    struct mbio_req *next;
    struct mpool_mbio_tag *tag;
    struct mblock_io io;
    struct iovec *iov;
    int iovc;
    bool write;
    struct iovec iov_inline[MBIO_IOV_INLINE];
};

struct mpool_mbio {
    struct io_uring ring;
    struct mpool *mp;
    struct mbio_req *free;
    uint32_t inflight;
    merr_t err;
    struct mbio_req reqv[];
};

static int
mbio_ring_init(struct io_uring *ring, uint32_t depth)
{
    int rc;

    /* Do not interrupt the submitting thread for each completion.  It collects
     * them when it waits or polls.  Kernels before 5.19 reject the flags.
     */
    rc = io_uring_queue_init(depth, ring, IORING_SETUP_COOP_TASKRUN | IORING_SETUP_TASKRUN_FLAG);
    if (rc == -EINVAL)
        rc = io_uring_queue_init(depth, ring, 0);

    return rc;
}

bool
mbio_supported(void)
{
    struct io_uring ring;
    int rc;

    rc = mbio_ring_init(&ring, 1);
    if (rc < 0) {
        log_warn("io_uring is not available, using synchronous mblock I/O: %s", strerror(-rc));
        return false;
    }

    io_uring_queue_exit(&ring);

    return true;
}

struct mpool_mbio *
mpool_mbio_create(struct mpool *mp, uint32_t depth)
{
    struct mpool_mbio *mbio;

    INVARIANT(mp && depth > 0);

    if (!mpool_mbio_enabled(mp))
        return NULL;

    mbio = calloc(1, sizeof(*mbio) + depth * sizeof(mbio->reqv[0]));
    if (ev(!mbio))
        return NULL;

    if (ev(mbio_ring_init(&mbio->ring, depth) < 0)) {
        free(mbio);
        return NULL;
    }

    mbio->mp = mp;
    for (uint32_t i = 0; i < depth; i++) {
        mbio->reqv[i].next = mbio->free;
        mbio->free = &mbio->reqv[i];
    }

    return mbio;
}

/* Transfer what is left of a request after its first @done bytes. */
static merr_t
mbio_req_continue(struct mbio_req *req, size_t done)
{
    while (done < req->io.len) {
        const off_t off = req->io.off + done;
        size_t skip = done;
        struct iovec iov;
        ssize_t cc;
        int i = 0;

        while (skip >= req->iov[i].iov_len)
            skip -= req->iov[i++].iov_len;

        iov.iov_base = (char *)req->iov[i].iov_base + skip;
        iov.iov_len = req->iov[i].iov_len - skip;

        cc = req->write ? pwritev(req->io.fd, &iov, 1, off) : preadv(req->io.fd, &iov, 1, off);
        if (cc == -1 && errno == EINTR)
            continue;
        if (cc <= 0)
            return merr(cc ? errno : EIO);

        done += cc;
    }

    return 0;
}

static void
mbio_req_complete(struct mpool_mbio *mbio, struct mbio_req *req, int res)
{
    merr_t err = 0;

    /* A request is canceled if the thread that submitted it exits. */
    if (HSE_UNLIKELY(res < 0 && res != -EAGAIN && res != -EINTR && res != -ECANCELED))
        err = merr(-res);
    else if (HSE_UNLIKELY(res < 0 || res < req->io.len))
        err = mbio_req_continue(req, ev(res < 0) ? 0 : res);

    if (err) {
        if (req->write)
            mbio->err = mbio->err ?: err;
        req->tag->err = req->tag->err ?: err;
    } else if (req->io.mbfp && req->write) {
        mblock_file_written(req->io.mbfp);
    }

    assert(req->tag->pending > 0);
    req->tag->pending--;

    if (req->iov != req->iov_inline)
        free(req->iov);

    req->next = mbio->free;
    mbio->free = req;
    mbio->inflight--;
}

static void
mbio_reap(struct mpool_mbio *mbio, bool wait)
{
    struct io_uring_cqe *cqe;

    assert(!wait || mbio->inflight > 0);

    if (wait) {
        int rc;

        hse_wmesg_tls = "mbiowait";
        do {
            rc = io_uring_wait_cqe(&mbio->ring, &cqe);
        } while (rc == -EINTR || rc == -EAGAIN);
        hse_wmesg_tls = "-";

        /* The kernel still owns the buffers, and there is no way to tell for how
         * long.  Returning would let the caller reuse them.
         */
        if (rc < 0) {
            log_err("cannot wait for mblock I/O: %s", strerror(-rc));
            abort();
        }
    }

    while (io_uring_peek_cqe(&mbio->ring, &cqe) == 0) {
        struct mbio_req *req = io_uring_cqe_get_data(cqe);
        const int res = cqe->res;

        io_uring_cqe_seen(&mbio->ring, cqe);
        if (HSE_LIKELY(req))
            mbio_req_complete(mbio, req, res);
    }
}

void
mpool_mbio_destroy(struct mpool_mbio *mbio)
{
    if (!mbio)
        return;

    while (mbio->inflight > 0)
        mbio_reap(mbio, true);

    io_uring_queue_exit(&mbio->ring);
    free(mbio);
}

/* Get an unused request with a copy of the iovec, and wait for one if necessary.
 * Nothing needs to be undone other than mbio_req_drop() until mbio_req_submit().
 */
static merr_t
mbio_req_get(
    struct mpool_mbio *mbio,
    const struct iovec *iov,
    int iovc,
    bool write,
    struct mpool_mbio_tag *tag,
    struct mbio_req **req_out)
{
    struct mbio_req *req;

    if (mbio->err)
        return mbio->err;

    if (iovc < 1 || iovc > IOV_MAX)
        return merr(EINVAL);

    while (!mbio->free)
        mbio_reap(mbio, true);

    req = mbio->free;

    req->iov = req->iov_inline;
    if (iovc > MBIO_IOV_INLINE) {
        req->iov = malloc(iovc * sizeof(*iov));
        if (ev(!req->iov))
            return merr(ENOMEM);
    }
    memcpy(req->iov, iov, iovc * sizeof(*iov));
    req->iovc = iovc;
    req->tag = tag;
    req->write = write;

    *req_out = req;

    return 0;
}

static void
mbio_req_drop(struct mbio_req *req)
{
    if (req->iov != req->iov_inline)
        free(req->iov);
}

/* Returns the error of the context rather than that of the request, because the latter
 * is reported by mpool_mbio_wait().
 */
static merr_t
mbio_req_submit(struct mpool_mbio *mbio, struct mbio_req *req)
{
    struct io_uring_sqe *sqe;
    int rc;

    mbio->free = req->next;
    mbio->inflight++;
    req->tag->pending++;

    /* There is an entry for each request, unless entries are left from failures below. */
    sqe = io_uring_get_sqe(&mbio->ring);
    if (ev(!sqe)) {
        io_uring_submit(&mbio->ring);
        sqe = io_uring_get_sqe(&mbio->ring);
    }
    if (ev(!sqe)) {
        mbio_req_complete(mbio, req, -EAGAIN);
        return mbio->err;
    }

    if (req->write)
        io_uring_prep_writev(sqe, req->io.fd, req->iov, req->iovc, req->io.off);
    else
        io_uring_prep_readv(sqe, req->io.fd, req->iov, req->iovc, req->io.off);
    io_uring_sqe_set_data(sqe, req);

    do {
        rc = io_uring_submit(&mbio->ring);
    } while (rc == -EINTR || (rc > 0 && io_uring_sq_ready(&mbio->ring) > 0));

    if (ev(io_uring_sq_ready(&mbio->ring) > 0)) {
        /* The kernel did not take the request, for instance because it is short of
         * memory.  That is no reason to fail, so do it synchronously.  The entry cannot
         * be withdrawn, but it is not read before the next submission.
         */
        io_uring_prep_nop(sqe);
        io_uring_sqe_set_data(sqe, NULL);
        mbio_req_complete(mbio, req, -EAGAIN);
    }

    return mbio->err;
}

static merr_t
mbio_submit(
    struct mpool_mbio *mbio,
    uint64_t mbid,
    const struct iovec *iov,
    int iovc,
    bool write,
    off_t off,
    struct mpool_mbio_tag *tag)
{
    struct media_class *mc;
    struct mbio_req *req = NULL;
    merr_t err;

    INVARIANT(mbio && iov && tag);

    mc = mpool_mclass_handle(mbio->mp, mcid_to_mclass(mclassid(mbid)));
    if (!mc)
        return merr(ENOENT);

    err = mbio_req_get(mbio, iov, iovc, write, tag, &req);
    if (err)
        return err;

    err = write ? mblock_fset_write_prep(mclass_fset(mc), mbid, iov, iovc, &req->io)
                : mblock_fset_read_prep(mclass_fset(mc), mbid, iov, iovc, off, &req->io);
    if (err) {
        mbio_req_drop(req);
        return err;
    }

    return mbio_req_submit(mbio, req);
}

merr_t
mpool_mbio_file_write(
    struct mpool_mbio *mbio,
    struct mpool_file *file,
    off_t off,
    const char *buf,
    size_t len,
    struct mpool_mbio_tag *tag)
{
    const struct iovec iov = { .iov_base = (char *)buf, .iov_len = len };
    const int fd = mpool_file_async_fd(file);
    struct mbio_req *req = NULL;
    merr_t err;

    INVARIANT(mbio && buf && tag);

    if (fd == -1)
        return mpool_file_write(file, off, buf, len, NULL);

    err = mbio_req_get(mbio, &iov, 1, true, tag, &req);
    if (err)
        return err;

    req->io.mbfp = NULL;
    req->io.fd = fd;
    req->io.off = off;
    req->io.len = len;

    return mbio_req_submit(mbio, req);
}

merr_t
mpool_mbio_write(
    struct mpool_mbio *mbio,
    uint64_t mbid,
    const struct iovec *iov,
    int iovc,
    struct mpool_mbio_tag *tag)
{
    return mbio_submit(mbio, mbid, iov, iovc, true, 0, tag);
}

merr_t
mpool_mbio_read(
    struct mpool_mbio *mbio,
    uint64_t mbid,
    const struct iovec *iov,
    int iovc,
    off_t off,
    struct mpool_mbio_tag *tag)
{
    return mbio_submit(mbio, mbid, iov, iovc, false, off, tag);
}

merr_t
mpool_mbio_wait(struct mpool_mbio *mbio, struct mpool_mbio_tag *tag)
{
    merr_t err;

    INVARIANT(mbio && tag);

    while (tag->pending > 0)
        mbio_reap(mbio, true);

    err = tag->err;
    tag->err = 0;

    return err;
}

void
mpool_mbio_poll(struct mpool_mbio *mbio)
{
    INVARIANT(mbio);

    if (mbio->inflight > 0)
        mbio_reap(mbio, false);
}

#else

bool
mbio_supported(void)
{
    log_warn("this build has no support for io_uring, using synchronous mblock I/O");

    return false;
}

struct mpool_mbio *
mpool_mbio_create(struct mpool *mp, uint32_t depth)
{
    return NULL;
}

void
mpool_mbio_destroy(struct mpool_mbio *mbio)
{
}

merr_t
mpool_mbio_write(
    struct mpool_mbio *mbio,
    uint64_t mbid,
    const struct iovec *iov,
    int iovc,
    struct mpool_mbio_tag *tag)
{
    return merr(ENOTSUP);
}

merr_t
mpool_mbio_read(
    struct mpool_mbio *mbio,
    uint64_t mbid,
    const struct iovec *iov,
    int iovc,
    off_t off,
    struct mpool_mbio_tag *tag)
{
    return merr(ENOTSUP);
}

merr_t
mpool_mbio_file_write(
    struct mpool_mbio *mbio,
    struct mpool_file *file,
    off_t off,
    const char *buf,
    size_t len,
    struct mpool_mbio_tag *tag)
{
    return merr(ENOTSUP);
}

merr_t
mpool_mbio_wait(struct mpool_mbio *mbio, struct mpool_mbio_tag *tag)
{
    return merr(ENOTSUP);
}

void
mpool_mbio_poll(struct mpool_mbio *mbio)
{
}

#endif /* HAVE_IO_URING */
