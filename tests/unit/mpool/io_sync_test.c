/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2026 The HSE authors
 */

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/resource.h>
#include <sys/stat.h>

#include <hse/error/merr.h>
#include <hse/mpool/mpool.h>
#include <hse/util/page.h>

#include <hse/test/mtf/framework.h>
#include <hse/test/support/syscall_fault.h>

#include "common.h"
#include "io.h"
#include "mpool_internal.h"

#define FILESZ (1 << 20)

static uint8_t *data, *image, *buf;
static unsigned int seed;
static int fd;

static int calls;
static size_t limit;
static int fail_call, fail_rc;

/* Transfer random parts, sometimes with an interruption before. */
static ssize_t
fault_random(int fd, size_t len, off_t off)
{
    calls++;

    switch (rand_r(&seed) % 4) {
    case 0:
        return -EINTR;
    case 1:
        return 1 + rand_r(&seed) % 7;
    case 2:
        return 1 + rand_r(&seed) % len;
    default:
        return len;
    }
}

/* Transfer no more than @limit bytes per call, and fail the call @fail_call */
static ssize_t
fault_limit(int fd, size_t len, off_t off)
{
    if (++calls == fail_call)
        return fail_rc;

    return limit;
}

static void
fault_reset(void)
{
    syscall_fault_preadv(NULL);
    syscall_fault_pwritev(NULL);
    syscall_fault_copy(NULL);
    syscall_fault_fallocate(NULL);

    calls = fail_call = fail_rc = 0;
    limit = 0;
}

static int
collection_pre(struct mtf_test_info *info)
{
    data = malloc(FILESZ);
    image = malloc(FILESZ);
    buf = malloc(FILESZ);
    if (!data || !image || !buf)
        return ENOMEM;

    for (int i = 0; i < FILESZ; i++)
        data[i] = rand_r(&seed);

    return mpool_collection_pre(info);
}

static int
collection_post(struct mtf_test_info *info)
{
    free(data);
    free(image);
    free(buf);

    return 0;
}

static int
file_pre(struct mtf_test_info *info)
{
    char path[PATH_MAX + 32];

    fault_reset();

    snprintf(path, sizeof(path), "%s/io_sync.XXXXXX", mtf_kvdb_home);
    fd = mkstemp(path);
    if (fd < 0)
        return errno;
    unlink(path);

    memcpy(image, data, FILESZ);

    return pwrite(fd, data, FILESZ, 0) == FILESZ ? 0 : EIO;
}

static int
file_post(struct mtf_test_info *info)
{
    fault_reset();

    return close(fd);
}

static int
mpool_pre(struct mtf_test_info *info)
{
    fault_reset();

    return mpool_test_pre(info);
}

static int
mpool_post(struct mtf_test_info *info)
{
    fault_reset();

    return mpool_test_post(info);
}

/* Split a buffer into random pieces, some of which are empty. */
static int
iov_random(struct iovec *iov, int iovmax, uint8_t *base, size_t len, size_t piecemax)
{
    size_t off = 0;
    int c = 0;

    while (off < len) {
        size_t piece = rand_r(&seed) % 5 ? rand_r(&seed) % piecemax : 0;

        if (piece > len - off || c == iovmax - 1)
            piece = len - off;

        iov[c].iov_base = base + off;
        iov[c++].iov_len = piece;
        off += piece;
    }

    return c;
}

MTF_BEGIN_UTEST_COLLECTION_PREPOST(io_sync_test, collection_pre, collection_post)

MTF_DEFINE_UTEST_PREPOST(io_sync_test, partial_transfers, file_pre, file_post)
{
    static struct iovec iov[3 * IOV_MAX];
    int manyc = 0;

    for (int i = 0; i < 3000; i++) {
        const bool write = i % 2;
        /* now and then, more buffers than what fits into a system call */
        const bool many = i % 50 < 2;
        const size_t len = 1 + rand_r(&seed) % (many ? 100000 : 40000);
        const off_t off = rand_r(&seed) % (FILESZ - len);
        size_t done = 0;
        int iovc;
        merr_t err;

        syscall_fault_preadv(fault_random);
        syscall_fault_pwritev(fault_random);

        if (write) {
            for (int j = 0; j < len; j++)
                buf[j] = rand_r(&seed);
        } else {
            memset(buf, 0xee, len + 1);
        }

        iovc = iov_random(iov, 3 * IOV_MAX, buf, len, many ? 80 : 8000);
        manyc += iovc > IOV_MAX;

        if (write)
            err = io_sync_ops.write(fd, off, iov, iovc, 0, i % 3 ? &done : NULL);
        else
            err = io_sync_ops.read(fd, off, iov, iovc, 0, i % 3 ? &done : NULL);
        ASSERT_EQ(0, merr_errno(err));
        if (i % 3)
            ASSERT_EQ(len, done);

        fault_reset();

        if (write) {
            memcpy(image + off, buf, len);
        } else {
            ASSERT_EQ(0, memcmp(image + off, buf, len));
            ASSERT_EQ(0xee, buf[len]);
        }
    }

    ASSERT_GT(manyc, 10);

    /* Nothing else has changed. */
    ASSERT_EQ(FILESZ, pread(fd, buf, FILESZ, 0));
    ASSERT_EQ(0, memcmp(image, buf, FILESZ));
}

MTF_DEFINE_UTEST_PREPOST(io_sync_test, end_of_file, file_pre, file_post)
{
    struct iovec iov[3] = {
        { .iov_base = buf, .iov_len = 1000 },
        { .iov_base = buf + 1000, .iov_len = 1000 },
        { .iov_base = buf + 2000, .iov_len = 1000 },
    };
    size_t done;
    merr_t err;

    done = 0;
    err = io_sync_ops.read(fd, FILESZ - 1500, iov, 3, 0, &done);
    ASSERT_EQ(0, merr_errno(err));
    ASSERT_EQ(1500, done);
    ASSERT_EQ(0, memcmp(data + FILESZ - 1500, buf, 1500));

    done = 1;
    err = io_sync_ops.read(fd, FILESZ, iov, 3, 0, &done);
    ASSERT_EQ(0, merr_errno(err));
    ASSERT_EQ(0, done);

    /* nothing to do */
    done = 1;
    err = io_sync_ops.read(fd, 0, iov, 0, 0, &done);
    ASSERT_EQ(0, merr_errno(err));
    ASSERT_EQ(0, done);
}

MTF_DEFINE_UTEST_PREPOST(io_sync_test, errors, file_pre, file_post)
{
    struct iovec iov = { .iov_base = buf, .iov_len = 10000 };
    merr_t err;

    memset(buf, 0, 10000);

    /* The error comes after a part was transferred. */
    limit = 3000;
    fail_call = 3;
    fail_rc = -EIO;
    syscall_fault_preadv(fault_limit);
    err = io_sync_ops.read(fd, 0, &iov, 1, 0, NULL);
    ASSERT_EQ(EIO, merr_errno(err));
    ASSERT_EQ(3, calls);

    calls = 0;
    fail_rc = -ENOSPC;
    syscall_fault_pwritev(fault_limit);
    err = io_sync_ops.write(fd, 0, &iov, 1, 0, NULL);
    ASSERT_EQ(ENOSPC, merr_errno(err));
    ASSERT_EQ(3, calls);

    /* A write that does not get anywhere must neither succeed nor go on forever. */
    calls = 0;
    fail_rc = 0;
    err = io_sync_ops.write(fd, 0, &iov, 1, 0, NULL);
    ASSERT_EQ(EIO, merr_errno(err));
    ASSERT_EQ(3, calls);
}

MTF_DEFINE_UTEST_PREPOST(io_sync_test, partial_copy, file_pre, file_post)
{
    merr_t err;

    /* The second half of the file is the target. */
    for (int i = 0; i < 200; i++) {
        const size_t len = 1 + rand_r(&seed) % 100000;
        const off_t src = rand_r(&seed) % (FILESZ / 2 - len);
        const off_t tgt = FILESZ / 2 + rand_r(&seed) % (FILESZ / 2 - len);

        syscall_fault_copy(fault_random);
        err = io_sync_ops.clone(fd, src, fd, tgt, len, 0);
        ASSERT_EQ(0, merr_errno(err));
        fault_reset();

        memcpy(image + tgt, image + src, len);

        /* In particular, what follows the target must be the same as before. */
        ASSERT_EQ(FILESZ, pread(fd, buf, FILESZ, 0));
        ASSERT_EQ(0, memcmp(image, buf, FILESZ));
    }

    limit = 3000;
    fail_call = 3;
    fail_rc = -EIO;
    syscall_fault_copy(fault_limit);
    err = io_sync_ops.clone(fd, 0, fd, FILESZ / 2, 10000, 0);
    ASSERT_EQ(EIO, merr_errno(err));
    ASSERT_EQ(3, calls);

    calls = fail_rc = 0;
    err = io_sync_ops.clone(fd, 0, fd, FILESZ / 2, 10000, 0);
    ASSERT_EQ(EIO, merr_errno(err));
    ASSERT_EQ(3, calls);
}

MTF_DEFINE_UTEST_PREPOST(io_sync_test, mblock, mpool_pre, mpool_post)
{
    const size_t len = 16 * PAGE_SIZE;
    struct iovec wriov, rdiov;
    struct mpool *mp;
    uint64_t mbid;
    void *mem;
    merr_t err;

    err = mpool_create(mtf_kvdb_home, &tcparams);
    ASSERT_EQ(0, merr_errno(err));
    err = mpool_open(mtf_kvdb_home, &trparams, O_RDWR, &mp);
    ASSERT_EQ(0, merr_errno(err));

    ASSERT_EQ(0, posix_memalign(&mem, PAGE_SIZE, 2 * len));
    memcpy(mem, data, len);
    memset(mem + len, 0, len);
    wriov.iov_base = mem;
    rdiov.iov_base = mem + len;
    wriov.iov_len = rdiov.iov_len = len;

    err = mpool_mblock_alloc(mp, HSE_MCLASS_CAPACITY, 0, &mbid, NULL);
    ASSERT_EQ(0, merr_errno(err));

    limit = 5 * PAGE_SIZE;
    syscall_fault_pwritev(fault_limit);
    syscall_fault_preadv(fault_limit);

    err = mpool_mblock_write(mp, mbid, &wriov, 1);
    ASSERT_EQ(0, merr_errno(err));
    ASSERT_EQ(4, calls);
    err = mpool_mblock_commit(mp, mbid);
    ASSERT_EQ(0, merr_errno(err));

    calls = 0;
    err = mpool_mblock_read(mp, mbid, &rdiov, 1, 0);
    ASSERT_EQ(0, merr_errno(err));
    ASSERT_EQ(4, calls);
    ASSERT_EQ(0, memcmp(mem + len, data, len));

    /* The file ends in the middle of the mblock. */
    calls = fail_rc = 0;
    fail_call = 3;
    err = mpool_mblock_read(mp, mbid, &rdiov, 1, 0);
    ASSERT_EQ(EIO, merr_errno(err));

    calls = 0;
    fail_rc = -EIO;
    err = mpool_mblock_read(mp, mbid, &rdiov, 1, 0);
    ASSERT_EQ(EIO, merr_errno(err));

    fault_reset();
    free(mem);

    err = mpool_mblock_delete(mp, mbid);
    ASSERT_EQ(0, merr_errno(err));
    err = mpool_close(mp);
    ASSERT_EQ(0, merr_errno(err));
    err = mpool_destroy(mtf_kvdb_home, &tdparams);
    ASSERT_EQ(0, merr_errno(err));
}

/* The file is usable, has the requested size, and tells the truth about its space. */
MTF_DEFINE_UTEST_PREPOST(io_sync_test, preallocation, mpool_pre, mpool_post)
{
    const char *namev[] = { "allocated", "nospace", "sparse" };
    const size_t capacity = 8 * MB;
    struct rlimit saved, limited;
    struct sigaction ignore = { .sa_handler = SIG_IGN }, original;
    struct mpool_file *file;
    struct stat st;
    struct mpool *mp;
    char path[2 * PATH_MAX], rdbuf[100];
    size_t cc;
    merr_t err;

    err = mpool_create(mtf_kvdb_home, &tcparams);
    ASSERT_EQ(0, merr_errno(err));
    err = mpool_open(mtf_kvdb_home, &trparams, O_RDWR, &mp);
    ASSERT_EQ(0, merr_errno(err));

    for (int i = 0; i < 3; i++) {
        fault_reset();
        fail_call = 1;
        fail_rc = -ENOSPC;
        if (i == 1)
            syscall_fault_fallocate(fault_limit);

        err = mpool_file_open(mp, HSE_MCLASS_CAPACITY, namev[i], O_RDWR, capacity, i == 2, &file);
        ASSERT_EQ(0, merr_errno(err));
        ASSERT_EQ(i == 1, calls);

        snprintf(path, sizeof(path), "%s/%s", capacity_path, namev[i]);
        ASSERT_EQ(0, stat(path, &st));
        ASSERT_EQ(capacity, st.st_size);
        if (i == 0)
            ASSERT_GE(st.st_blocks * 512, capacity);
        else
            ASSERT_LT(st.st_blocks * 512, capacity);

        err = mpool_file_write(file, capacity - 100, (char *)data, 100, NULL);
        ASSERT_EQ(0, merr_errno(err));
        err = mpool_file_read(file, capacity - 100, rdbuf, 100, &cc);
        ASSERT_EQ(0, merr_errno(err));
        ASSERT_EQ(100, cc);
        ASSERT_EQ(0, memcmp(rdbuf, data, 100));

        err = mpool_file_close(file);
        ASSERT_EQ(0, merr_errno(err));
        err = mpool_file_destroy(mp, HSE_MCLASS_CAPACITY, namev[i]);
        ASSERT_EQ(0, merr_errno(err));
    }

    /* XFS can represent SSIZE_MAX. Force a real EFBIG in this process. */
    ASSERT_EQ(0, getrlimit(RLIMIT_FSIZE, &saved));
    limited = saved;
    limited.rlim_cur = capacity;
    ASSERT_EQ(0, sigemptyset(&ignore.sa_mask));
    ASSERT_EQ(0, sigaction(SIGXFSZ, &ignore, &original));
    ASSERT_EQ(0, setrlimit(RLIMIT_FSIZE, &limited));
    err = mpool_file_open(mp, HSE_MCLASS_CAPACITY, "large", O_RDWR, SSIZE_MAX, true, &file);
    ASSERT_EQ(0, setrlimit(RLIMIT_FSIZE, &saved));
    ASSERT_EQ(0, sigaction(SIGXFSZ, &original, NULL));
    ASSERT_EQ(EFBIG, merr_errno(err));
    snprintf(path, sizeof(path), "%s/large", capacity_path);
    ASSERT_EQ(-1, access(path, F_OK));

    err = mpool_close(mp);
    ASSERT_EQ(0, merr_errno(err));
    err = mpool_destroy(mtf_kvdb_home, &tdparams);
    ASSERT_EQ(0, merr_errno(err));
}

MTF_END_UTEST_COLLECTION(io_sync_test)
