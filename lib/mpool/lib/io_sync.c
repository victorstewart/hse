/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2021 Micron Technology, Inc.
 */

#ifndef IOV_MAX
#include <sys/uio.h>

#ifdef __IOV_MAX
#define IOV_MAX __IOV_MAX
#endif
#endif

#ifndef IOV_MAX
/* This is for IOV_MAX */
#define __need_IOV_MAX /* This way stdio_lim.h defines IOV_MAX */
#include <bits/stdio_lim.h>
#endif

#ifndef IOV_MAX
#error "Neither __IOV_MAX nor IOV_MAX is defined"
#endif

#include <sys/mman.h>

#include <hse/util/assert.h>
#include <hse/util/event_counter.h>
#include <hse/util/minmax.h>
#include <hse/util/page.h>

#include "io.h"

static size_t
iolen(const struct iovec *iov, int cnt)
{
    size_t len = 0;

    while (cnt-- > 0)
        len += iov[cnt].iov_len;

    return len;
}

/* Transfer all of @iov.  The kernel is free to transfer less than it was asked for, for instance
 * because of a signal, therefore go on until everything is done.  Only the end of the file
 * ends a read early, and the caller learns about it from @donelen.
 */
static merr_t
io_sync_rw(
    const bool write,
    const int fd,
    const off_t start,
    const struct iovec *iov,
    int iovcnt,
    size_t *donelen)
{
    const size_t total = iolen(iov, iovcnt);
    size_t done = 0, skip = 0;

    while (done < total) {
        struct iovec part;
        ssize_t cc;

        while (skip >= iov->iov_len) {
            skip -= iov->iov_len;
            iov++;
            iovcnt--;
        }

        if (skip > 0) {
            /* Finish the partially transferred buffer first. */
            part.iov_base = (char *)iov->iov_base + skip;
            part.iov_len = iov->iov_len - skip;
        }

        {
            const struct iovec *curiov = skip > 0 ? &part : iov;
            const int cnt = skip > 0 ? 1 : min_t(int, iovcnt, IOV_MAX);

            /* Pass flags to preadv2() and pwritev2(). Not available on fc25. */
            cc = write ? pwritev(fd, curiov, cnt, start + done)
                       : preadv(fd, curiov, cnt, start + done);
        }

        if (cc == -1) {
            if (errno == EINTR)
                continue;
            return merr(errno);
        }

        if (cc == 0) {
            if (write)
                return merr(EIO);
            break;
        }

        done += cc;
        skip += cc;
    }

    if (donelen)
        *donelen = done;

    return 0;
}

merr_t
io_sync_read(int src_fd, off_t off, const struct iovec *iov, int iovcnt, int flags, size_t *rdlen)
{
    return io_sync_rw(false, src_fd, off, iov, iovcnt, rdlen);
}

merr_t
io_sync_write(int dst_fd, off_t off, const struct iovec *iov, int iovcnt, int flags, size_t *wrlen)
{
    return io_sync_rw(true, dst_fd, off, iov, iovcnt, wrlen);
}

merr_t
io_sync_mmap(void **addr, size_t len, int prot, int flags, int fd, off_t offset)
{
    void *addrout;

    INVARIANT(addr);

    addrout = mmap(*addr, len, prot, flags, fd, offset);
    if (addrout == MAP_FAILED)
        return merr(errno);

    *addr = addrout;

    return 0;
}

merr_t
io_sync_munmap(void *addr, size_t len)
{
    int rc;

    INVARIANT(addr);

    rc = munmap(addr, len);

    return (rc == -1) ? merr(errno) : 0;
}

merr_t
io_sync_msync(void *addr, size_t len, int flags)
{
    int rc;

    INVARIANT(addr);

    addr = (void *)((uintptr_t)addr & PAGE_MASK);
    len = PAGE_ALIGN(len);

    rc = msync(addr, len, flags);

    return (rc == -1) ? merr(errno) : 0;
}

merr_t
io_sync_clone(int src_fd, off_t src_off, int tgt_fd, off_t tgt_off, size_t len, int flags)
{
    size_t left = len;
    off_t cur_soff = src_off, cur_toff = tgt_off;
    ssize_t cc;

    do {
        /* Never ask for more than what is left, otherwise the copy goes on past the end of
         * the range after a short one, and overwrites what comes next in the target.
         */
        cc = copy_file_range(src_fd, &cur_soff, tgt_fd, &cur_toff, left, 0);
        if (cc == -1) {
            if (errno == EINTR)
                continue;
            return merr(errno);
        }

        left -= cc;

        /* copy_file_range() automatically adjusts `cur_soff' and `cur_toff' with the
         * number of bytes copied. Below check verifies that this is infact the case.
         */
        if ((left + (cur_soff - src_off) != len) || (left + (cur_toff - tgt_off) != len))
            return merr(EBUG);

    } while (left > 0 && cc != 0);

    return left > 0 ? merr(EIO) : 0;
}

const struct io_ops io_sync_ops = {
    .read = io_sync_read,
    .write = io_sync_write,
    .mmap = io_sync_mmap,
    .munmap = io_sync_munmap,
    .msync = io_sync_msync,
    .clone = io_sync_clone,
};
