/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2026 The HSE authors
 */

#include <errno.h>
#include <limits.h>
#include <stdatomic.h>

#include <sys/uio.h>

#include <hse/test/support/syscall_fault.h>

static syscall_fault_fn *_Atomic preadv_fn;
static syscall_fault_fn *_Atomic pwritev_fn;
static syscall_fault_fn *_Atomic copy_fn;
static syscall_fault_fn *_Atomic fallocate_fn;

typedef ssize_t
rw_fn(int fd, const struct iovec *iov, int iovc, off_t off);

ssize_t
__real_preadv64(int fd, const struct iovec *iov, int iovc, off_t off);
ssize_t
__wrap_preadv64(int fd, const struct iovec *iov, int iovc, off_t off);
ssize_t
__real_pwritev64(int fd, const struct iovec *iov, int iovc, off_t off);
ssize_t
__wrap_pwritev64(int fd, const struct iovec *iov, int iovc, off_t off);
ssize_t
__real_copy_file_range(
    int src_fd,
    off_t *src_off,
    int tgt_fd,
    off_t *tgt_off,
    size_t len,
    unsigned int flags);
ssize_t
__wrap_copy_file_range(
    int src_fd,
    off_t *src_off,
    int tgt_fd,
    off_t *tgt_off,
    size_t len,
    unsigned int flags);
int
__real_posix_fallocate64(int fd, off_t off, off_t len);
int
__wrap_posix_fallocate64(int fd, off_t off, off_t len);

void
syscall_fault_preadv(syscall_fault_fn *fn)
{
    atomic_store(&preadv_fn, fn);
}

void
syscall_fault_pwritev(syscall_fault_fn *fn)
{
    atomic_store(&pwritev_fn, fn);
}

void
syscall_fault_copy(syscall_fault_fn *fn)
{
    atomic_store(&copy_fn, fn);
}

void
syscall_fault_fallocate(syscall_fault_fn *fn)
{
    atomic_store(&fallocate_fn, fn);
}

static ssize_t
rw(syscall_fault_fn *fn, rw_fn *real, int fd, const struct iovec *iov, int iovc, off_t off)
{
    struct iovec part[IOV_MAX];
    size_t len = 0;
    ssize_t rc;
    int i;

    if (!fn || iovc > IOV_MAX)
        return real(fd, iov, iovc, off);

    for (i = 0; i < iovc; i++)
        len += iov[i].iov_len;

    rc = fn(fd, len, off);
    if (rc < 0) {
        errno = -rc;
        return -1;
    }

    for (i = 0; i < iovc && rc > 0; i++) {
        part[i] = iov[i];
        if (part[i].iov_len > rc)
            part[i].iov_len = rc;
        rc -= part[i].iov_len;
    }

    return i > 0 ? real(fd, part, i, off) : 0;
}

ssize_t
__wrap_preadv64(int fd, const struct iovec *iov, int iovc, off_t off)
{
    return rw(atomic_load(&preadv_fn), __real_preadv64, fd, iov, iovc, off);
}

ssize_t
__wrap_pwritev64(int fd, const struct iovec *iov, int iovc, off_t off)
{
    return rw(atomic_load(&pwritev_fn), __real_pwritev64, fd, iov, iovc, off);
}

ssize_t
__wrap_copy_file_range(
    int src_fd,
    off_t *src_off,
    int tgt_fd,
    off_t *tgt_off,
    size_t len,
    unsigned int flags)
{
    syscall_fault_fn *fn = atomic_load(&copy_fn);

    if (fn) {
        const ssize_t rc = fn(tgt_fd, len, *tgt_off);

        if (rc < 0) {
            errno = -rc;
            return -1;
        }

        if (rc < len)
            len = rc;
    }

    return len > 0 ? __real_copy_file_range(src_fd, src_off, tgt_fd, tgt_off, len, flags) : 0;
}

int
__wrap_posix_fallocate64(int fd, off_t off, off_t len)
{
    syscall_fault_fn *fn = atomic_load(&fallocate_fn);
    const ssize_t rc = fn ? fn(fd, len, off) : 0;

    return rc < 0 ? -rc : __real_posix_fallocate64(fd, off, len);
}
