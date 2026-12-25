/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2026 The HSE authors
 */

#include <errno.h>
#include <liburing.h>
#include <stdatomic.h>
#include <stdlib.h>

#include <hse/test/support/io_fault.h>

#define IOV_MAX_FAULT 64

static struct io_fault (*_Atomic submit_fn)(uint64_t nr);
static int (*_Atomic sync_fn)(int fd);
static int (*_Atomic write_fn)(const struct iovec *iov, int iovc);
static int (*_Atomic init_fn)(unsigned int flags);
static int (*_Atomic fsync_fn)(int fd);
static atomic_ulong submitc;
static _Thread_local struct io_uring *last_ring;

int
__real_io_uring_submit(struct io_uring *ring);
int
__wrap_io_uring_submit(struct io_uring *ring);
int
__real_fdatasync(int fd);
int
__wrap_fdatasync(int fd);
ssize_t
__real_pwritev64(int fd, const struct iovec *iov, int iovc, off_t off);
ssize_t
__wrap_pwritev64(int fd, const struct iovec *iov, int iovc, off_t off);
int
__real_io_uring_queue_init(unsigned int entries, struct io_uring *ring, unsigned int flags);
int
__wrap_io_uring_queue_init(unsigned int entries, struct io_uring *ring, unsigned int flags);
int
__real_fsync(int fd);
int
__wrap_fsync(int fd);

void io_fault_inject(struct io_fault (*fn)(uint64_t nr))
{
    last_ring = NULL;
    atomic_store(&submitc, 0);
    atomic_store(&submit_fn, fn);
}

uint64_t
io_fault_submissions(void)
{
    return atomic_load(&submitc);
}

unsigned int
io_fault_inflight(void)
{
    if (!last_ring)
        return 0;

    /* requests that the kernel took, less those that it completed */
    return io_uring_smp_load_acquire(last_ring->sq.khead) -
        io_uring_smp_load_acquire(last_ring->cq.ktail);
}

void
io_fault_fdatasync(int (*fn)(int fd))
{
    atomic_store(&sync_fn, fn);
}

void
io_fault_pwritev(int (*fn)(const struct iovec *iov, int iovc))
{
    atomic_store(&write_fn, fn);
}

void
io_fault_queue_init(int (*fn)(unsigned int flags))
{
    atomic_store(&init_fn, fn);
}

int
__wrap_io_uring_queue_init(unsigned int entries, struct io_uring *ring, unsigned int flags)
{
    int (*fn)(unsigned int flags) = atomic_load(&init_fn);
    const int rc = fn ? fn(flags) : 0;

    return rc ? -rc : __real_io_uring_queue_init(entries, ring, flags);
}

void
io_fault_fsync(int (*fn)(int fd))
{
    atomic_store(&fsync_fn, fn);
}

int
__wrap_fsync(int fd)
{
    int (*fn)(int fd) = atomic_load(&fsync_fn);
    const int rc = fn ? fn(fd) : 0;

    if (rc) {
        errno = rc;
        return -1;
    }

    return __real_fsync(fd);
}

ssize_t
__wrap_pwritev64(int fd, const struct iovec *iov, int iovc, off_t off)
{
    int (*fn)(const struct iovec *iov, int iovc) = atomic_load(&write_fn);
    const int rc = fn ? fn(iov, iovc) : 0;

    if (rc) {
        errno = rc;
        return -1;
    }

    return __real_pwritev64(fd, iov, iovc, off);
}

int
__wrap_fdatasync(int fd)
{
    int (*fn)(int fd) = atomic_load(&sync_fn);
    const int rc = fn ? fn(fd) : 0;

    if (rc) {
        errno = rc;
        return -1;
    }

    return __real_fdatasync(fd);
}

/* Make the request end early, which the kernel does for instance at the end of a disk. */
static void
request_shorten(struct io_uring_sqe *sqe, size_t len)
{
    static _Thread_local struct iovec iov[IOV_MAX_FAULT];
    const struct iovec *src = (const struct iovec *)(uintptr_t)sqe->addr;
    unsigned int i;

    for (i = 0; i < sqe->len && i < IOV_MAX_FAULT && len > 0; i++) {
        iov[i] = src[i];
        if (iov[i].iov_len > len)
            iov[i].iov_len = len;
        len -= iov[i].iov_len;
    }

    /* The kernel copies the iovec before the submission returns. */
    sqe->addr = (uintptr_t)iov;
    sqe->len = i;
}

int
__wrap_io_uring_submit(struct io_uring *ring)
{
    struct io_fault (*fn)(uint64_t nr) = atomic_load(&submit_fn);
    const uint64_t nr = atomic_fetch_add(&submitc, 1);
    struct io_fault fault = { 0 };
    struct io_uring_cqe *cqe;
    struct io_uring_sqe *sqe;
    uint64_t user_data;
    unsigned int head;
    int rc;

    last_ring = ring;

    if (fn && io_uring_sq_ready(ring) > 0)
        fault = fn(nr);

    /* The last request is the current one. */
    sqe = &ring->sq.sqes[(ring->sq.sqe_tail - 1) & *ring->sq.kring_mask];

    switch (fault.type) {
    case IO_FAULT_SUBMIT:
        return fault.value;

    case IO_FAULT_SHORT:
        if (sqe->opcode == IORING_OP_WRITEV || sqe->opcode == IORING_OP_READV)
            request_shorten(sqe, fault.value);
        break;

    case IO_FAULT_RESULT:
        user_data = sqe->user_data;
        io_uring_prep_nop(sqe);
        sqe->user_data = user_data;

        rc = __real_io_uring_submit(ring);

        /* A NOP completes at once. */
        io_uring_for_each_cqe(ring, head, cqe)
        {
            if (cqe->user_data == user_data) {
                cqe->res = fault.value;
                return rc;
            }
        }
        abort();

    case IO_FAULT_NONE:
        break;
    }

    return __real_io_uring_submit(ring);
}
