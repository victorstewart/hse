/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2026 The HSE authors
 */

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/uio.h>

#include <hse/error/merr.h>
#include <hse/mpool/mpool.h>
#include <hse/util/base.h>
#include <hse/util/minmax.h>
#include <hse/util/page.h>

#include <hse/test/mock/api.h>
#include <hse/test/mtf/framework.h>
#include <hse/test/support/io_fault.h>
#include <hse/test/support/random_buffer.h>

#include "common.h"
#include "mpool_internal.h"

#define DEPTH   4
#define TAGC    3
#define DATALEN (24ul << 20)
#define IOVC    20 /* more than fit in a request without an allocation */

static struct mpool *mp;
static char *data, *readbuf;

static int
collection_pre(struct mtf_test_info *info)
{
    data = aligned_alloc(PAGE_SIZE, DATALEN);
    readbuf = aligned_alloc(PAGE_SIZE, DATALEN);
    if (!data || !readbuf)
        return ENOMEM;

    randomize_buffer(data, DATALEN, 42);

    return mpool_collection_pre(info);
}

static int
collection_post(struct mtf_test_info *info)
{
    free(data);
    free(readbuf);

    return 0;
}

static int
test_pre(struct mtf_test_info *info)
{
    merr_t err;

    mpool_test_pre(info);
    trparams.io_uring = true;

    err = mpool_create(mtf_kvdb_home, &tcparams);
    if (!err)
        err = mpool_open(mtf_kvdb_home, &trparams, O_RDWR, &mp);

    return merr_errno(err);
}

static int
test_post(struct mtf_test_info *info)
{
    io_fault_inject(NULL);
    io_fault_fdatasync(NULL);
    io_fault_pwritev(NULL);
    io_fault_queue_init(NULL);

    mpool_close(mp);
    trparams.io_uring = false;
    mpool_destroy(mtf_kvdb_home, &tdparams);

    return mpool_test_post(info);
}

MTF_BEGIN_UTEST_COLLECTION_PREPOST(mbio_test, collection_pre, collection_post)

static uint32_t
mix(uint64_t x)
{
    return (x + 1) * 0x9e3779b97f4a7c15ul >> 33;
}

static struct io_fault
fault_submit_sometimes(uint64_t nr)
{
    const int errv[] = { -EAGAIN, -EBUSY, -ENOMEM, -EINTR, 0 };

    if (mix(nr) % 3)
        return (struct io_fault){ 0 };

    return (struct io_fault){ IO_FAULT_SUBMIT, errv[mix(nr) / 3 % 5] };
}

static struct io_fault
fault_submit_always(uint64_t nr)
{
    return (struct io_fault){ IO_FAULT_SUBMIT, -EAGAIN };
}

static struct io_fault
fault_result(uint64_t nr)
{
    const int resv[] = { -EAGAIN, -EINTR, -ECANCELED, 0 };

    return (struct io_fault){ IO_FAULT_RESULT, resv[nr % 4] };
}

static struct io_fault
fault_short(uint64_t nr)
{
    return (struct io_fault){ IO_FAULT_SHORT, (1 + mix(nr) % 40) * PAGE_SIZE };
}

static struct io_fault
fault_mix(uint64_t nr)
{
    switch (mix(nr) % 5) {
    case 0:
        return fault_submit_sometimes(nr);
    case 1:
        return fault_result(mix(nr) / 5);
    case 2:
        return fault_short(nr);
    default:
        return (struct io_fault){ 0 };
    }
}

static struct io_fault (* const transient_faultv[])(uint64_t nr) = {
    NULL, fault_submit_sometimes, fault_submit_always, fault_result, fault_short, fault_mix,
};

/* Make an iovec of up to IOVC buffers of odd numbers of pages, which are not adjacent in
 * memory for reads.
 */
static int
iov_make(struct iovec *iov, char *buf, size_t max, uint64_t seed, size_t *len)
{
    const int iovc = 1 + mix(seed) % IOVC;
    int i;

    *len = 0;
    for (i = 0; i < iovc && *len < max; i++) {
        iov[i].iov_base = buf + *len;
        iov[i].iov_len = min_t(size_t, max - *len, (1 + mix(seed * 32 + i) % 16) * PAGE_SIZE);
        *len += iov[i].iov_len;
    }

    return i;
}

static uint64_t
mblock_write(struct mtf_test_info *lcl_ti, struct mpool_mbio *mbio, uint64_t seed)
{
    struct mpool_mbio_tag tagv[TAGC] = {};
    size_t len, done = 0;
    uint64_t mbid;
    merr_t err;

    err = mpool_mblock_alloc(mp, HSE_MCLASS_CAPACITY, MPOOL_MBLOCK_PREALLOC, &mbid, NULL);
    ASSERT_EQ_RET(0, merr_errno(err), 0);

    for (int i = 0; done < DATALEN; i++, done += len) {
        struct iovec iov[IOVC];
        const int iovc = iov_make(iov, data + done, DATALEN - done, seed + i, &len);

        err = mpool_mbio_write(mbio, mbid, iov, iovc, &tagv[i % TAGC]);
        ASSERT_EQ_RET(0, merr_errno(err), 0);

        /* The iovec is not needed anymore. */
        memset(iov, 0xff, sizeof(iov));

        if (i % 16 == 0)
            mpool_mbio_poll(mbio);
    }

    for (int i = 0; i < TAGC; i++) {
        err = mpool_mbio_wait(mbio, &tagv[i]);
        ASSERT_EQ_RET(0, merr_errno(err), 0);
        ASSERT_EQ_RET(0, tagv[i].pending, 0);
    }

    return mbid;
}

MTF_DEFINE_UTEST_PREPOST(mbio_test, transient_faults, test_pre, test_post)
{
    for (int f = 0; f < NELEM(transient_faultv); f++) {
        struct mpool_mbio_tag tag = {};
        struct mblock_props props;
        struct mpool_mbio *mbio;
        struct iovec iov;
        uint64_t mbid;
        merr_t err;

        mbio = mpool_mbio_create(mp, DEPTH);
        ASSERT_NE(NULL, mbio);

        io_fault_inject(transient_faultv[f]);
        mbid = mblock_write(lcl_ti, mbio, f * 1000);
        ASSERT_GT(io_fault_submissions(), 10);

        err = mpool_mblock_props_get(mp, mbid, &props);
        ASSERT_EQ(0, merr_errno(err));
        ASSERT_EQ(DATALEN, props.mpr_write_len);

        err = mpool_mblock_commit(mp, mbid);
        ASSERT_EQ(0, merr_errno(err));

        /* Read it synchronously. */
        memset(readbuf, 0, DATALEN);
        iov.iov_base = readbuf;
        iov.iov_len = DATALEN;
        err = mpool_mblock_read(mp, mbid, &iov, 1, 0);
        ASSERT_EQ(0, merr_errno(err));
        ASSERT_EQ(0, memcmp(data, readbuf, DATALEN));

        /* Read it asynchronously. */
        memset(readbuf, 0, DATALEN);
        for (size_t len, done = 0, i = 0; done < DATALEN; done += len, i++) {
            struct iovec iovv[IOVC];
            const int iovc = iov_make(iovv, readbuf + done, DATALEN - done, f * 777 + i, &len);

            err = mpool_mbio_read(mbio, mbid, iovv, iovc, done, &tag);
            ASSERT_EQ(0, merr_errno(err));
        }
        err = mpool_mbio_wait(mbio, &tag);
        ASSERT_EQ(0, merr_errno(err));
        ASSERT_EQ(0, memcmp(data, readbuf, DATALEN));

        io_fault_inject(NULL);
        mpool_mbio_destroy(mbio);

        err = mpool_mblock_delete(mp, mbid);
        ASSERT_EQ(0, merr_errno(err));
    }
}

static struct io_fault
fault_submit_first(uint64_t nr)
{
    return nr < 3 * DEPTH ? (struct io_fault){ IO_FAULT_SUBMIT, -EAGAIN } : (struct io_fault){ 0 };
}

/* The context goes back to asynchronous I/O after a series of failures. */
MTF_DEFINE_UTEST_PREPOST(mbio_test, recovery, test_pre, test_post)
{
    const struct iovec iov = { data, PAGE_SIZE };
    struct mpool_mbio_tag tag = {};
    struct mpool_mbio *mbio;
    uint64_t mbid;
    merr_t err;

    err = mpool_mblock_alloc(mp, HSE_MCLASS_CAPACITY, 0, &mbid, NULL);
    ASSERT_EQ(0, merr_errno(err));
    mbio = mpool_mbio_create(mp, DEPTH);
    ASSERT_NE(NULL, mbio);

    io_fault_inject(fault_submit_first);
    for (int i = 0; i < 100; i++) {
        err = mpool_mbio_write(mbio, mbid, &iov, 1, &tag);
        ASSERT_EQ(0, merr_errno(err));

        /* The request was done synchronously, if it does not wait. */
        if (i < DEPTH)
            ASSERT_EQ(0, tag.pending);
    }
    ASSERT_GE(io_fault_submissions(), 90);
    err = mpool_mbio_wait(mbio, &tag);
    ASSERT_EQ(0, merr_errno(err));

    mpool_mbio_destroy(mbio);
    err = mpool_mblock_delete(mp, mbid);
    ASSERT_EQ(0, merr_errno(err));
}

MTF_DEFINE_UTEST_PREPOST(mbio_test, file_write, test_pre, test_post)
{
    for (int f = 0; f < NELEM(transient_faultv); f++) {
        const size_t chunk = 256 << 10;
        struct mpool_mbio_tag tag = {};
        struct mpool_file *file;
        struct mpool_mbio *mbio;
        size_t len;
        merr_t err;

        err = mpool_file_open(
            mp, HSE_MCLASS_CAPACITY, "file", O_RDWR | O_CREAT | O_DIRECT | O_SYNC, DATALEN, false,
            &file);
        ASSERT_EQ(0, merr_errno(err));

        mbio = mpool_mbio_create(mp, DEPTH);
        ASSERT_NE(NULL, mbio);

        io_fault_inject(transient_faultv[f]);
        for (size_t off = 0; off < DATALEN; off += chunk) {
            err = mpool_mbio_file_write(mbio, file, off, data + off, chunk, &tag);
            ASSERT_EQ(0, merr_errno(err));
        }
        err = mpool_mbio_wait(mbio, &tag);
        ASSERT_EQ(0, merr_errno(err));
        ASSERT_GE(io_fault_submissions(), DATALEN / chunk);
        io_fault_inject(NULL);

        memset(readbuf, 0, DATALEN);
        err = mpool_file_read(file, 0, readbuf, DATALEN, &len);
        ASSERT_EQ(0, merr_errno(err));
        ASSERT_EQ(DATALEN, len);
        ASSERT_EQ(0, memcmp(data, readbuf, DATALEN));

        mpool_mbio_destroy(mbio);
        mpool_file_close(file);
        err = mpool_file_destroy(mp, HSE_MCLASS_CAPACITY, "file");
        ASSERT_EQ(0, merr_errno(err));
    }
}

static struct io_fault
fault_eio_second(uint64_t nr)
{
    return nr == 1 ? (struct io_fault){ IO_FAULT_RESULT, -EIO } : (struct io_fault){ 0 };
}

/* The group with the failed request gets the error, and so do all later requests. */
MTF_DEFINE_UTEST_PREPOST(mbio_test, permanent_error, test_pre, test_post)
{
    const struct iovec iov = { data, 1 << 20 };
    struct mpool_mbio_tag tagv[DEPTH] = {};
    struct mpool_mbio *mbio;
    uint64_t mbid, submissions;
    merr_t err;

    err = mpool_mblock_alloc(mp, HSE_MCLASS_CAPACITY, 0, &mbid, NULL);
    ASSERT_EQ(0, merr_errno(err));
    mbio = mpool_mbio_create(mp, DEPTH);
    ASSERT_NE(NULL, mbio);

    io_fault_inject(fault_eio_second);
    for (int i = 0; i < DEPTH; i++) {
        err = mpool_mbio_write(mbio, mbid, &iov, 1, &tagv[i]);
        ASSERT_EQ(0, merr_errno(err));
    }
    for (int i = 0; i < DEPTH; i++) {
        err = mpool_mbio_wait(mbio, &tagv[i]);
        ASSERT_EQ(i == 1 ? EIO : 0, merr_errno(err));
    }

    submissions = io_fault_submissions();
    err = mpool_mbio_write(mbio, mbid, &iov, 1, &tagv[1]);
    ASSERT_EQ(EIO, merr_errno(err));
    err = mpool_mbio_read(mbio, mbid, &iov, 1, 0, &tagv[1]);
    ASSERT_EQ(EIO, merr_errno(err));
    ASSERT_EQ(submissions, io_fault_submissions());
    ASSERT_EQ(0, tagv[1].pending);

    mpool_mbio_destroy(mbio);
    err = mpool_mblock_delete(mp, mbid);
    ASSERT_EQ(0, merr_errno(err));
}

static atomic_int writec;

static int
rest_interrupted(const struct iovec *iov, int iovc)
{
    return writec++ < 3 ? EINTR : 0;
}

static int
rest_fails(const struct iovec *iov, int iovc)
{
    writec++;

    return EIO;
}

static struct io_fault
fault_short_page(uint64_t nr)
{
    return (struct io_fault){ IO_FAULT_SHORT, PAGE_SIZE };
}

/* The rest of a short write is written synchronously, which can be interrupted or fail too. */
MTF_DEFINE_UTEST_PREPOST(mbio_test, short_write_rest, test_pre, test_post)
{
    const struct iovec iov = { data, 1 << 20 }, riov = { readbuf, 1 << 20 };
    struct mpool_mbio *mbio;
    merr_t err;

    for (int fail = 0; fail < 2; fail++) {
        struct mpool_mbio_tag tag = {};
        uint64_t mbid;

        err = mpool_mblock_alloc(mp, HSE_MCLASS_CAPACITY, 0, &mbid, NULL);
        ASSERT_EQ(0, merr_errno(err));
        mbio = mpool_mbio_create(mp, DEPTH);
        ASSERT_NE(NULL, mbio);

        writec = 0;
        io_fault_inject(fault_short_page);
        io_fault_pwritev(fail ? rest_fails : rest_interrupted);
        err = mpool_mbio_write(mbio, mbid, &iov, 1, &tag);
        ASSERT_EQ(0, merr_errno(err));
        err = mpool_mbio_wait(mbio, &tag);
        ASSERT_EQ(fail ? EIO : 0, merr_errno(err));
        ASSERT_EQ(fail ? 1 : 4, writec);
        io_fault_inject(NULL);
        io_fault_pwritev(NULL);
        mpool_mbio_destroy(mbio);

        if (!fail) {
            err = mpool_mblock_commit(mp, mbid);
            ASSERT_EQ(0, merr_errno(err));
            memset(readbuf, 0, 1 << 20);
            err = mpool_mblock_read(mp, mbid, &riov, 1, 0);
            ASSERT_EQ(0, merr_errno(err));
            ASSERT_EQ(0, memcmp(data, readbuf, 1 << 20));
        }
        err = mpool_mblock_delete(mp, mbid);
        ASSERT_EQ(0, merr_errno(err));
    }
}

MTF_DEFINE_UTEST_PREPOST(mbio_test, invalid_arguments, test_pre, test_post)
{
    struct iovec iov = { data, PAGE_SIZE };
    struct mpool_mbio_tag tag = {};
    struct mpool_mbio *mbio;
    uint64_t mbid;
    merr_t err;

    err = mpool_mblock_alloc(mp, HSE_MCLASS_CAPACITY, 0, &mbid, NULL);
    ASSERT_EQ(0, merr_errno(err));
    mbio = mpool_mbio_create(mp, DEPTH);
    ASSERT_NE(NULL, mbio);

    err = mpool_mbio_write(mbio, mbid, &iov, 0, &tag);
    ASSERT_EQ(EINVAL, merr_errno(err));
    err = mpool_mbio_write(mbio, mbid, &iov, IOV_MAX + 1, &tag);
    ASSERT_EQ(EINVAL, merr_errno(err));

    /* Such mistakes do not end up in the context. */
    iov.iov_len = MPOOL_MBLOCK_SIZE_DEFAULT + PAGE_SIZE;
    err = mpool_mbio_write(mbio, mbid, &iov, 1, &tag);
    ASSERT_NE(0, merr_errno(err));
    iov.iov_len = PAGE_SIZE;
    err = mpool_mbio_write(mbio, mbid, &iov, 1, &tag);
    ASSERT_EQ(0, merr_errno(err));
    err = mpool_mbio_wait(mbio, &tag);
    ASSERT_EQ(0, merr_errno(err));

    mpool_mbio_destroy(mbio);
    mpool_mbio_destroy(NULL);

    err = mpool_mblock_commit(mp, mbid);
    ASSERT_EQ(0, merr_errno(err));
    err = mpool_mblock_delete(mp, mbid);
    ASSERT_EQ(0, merr_errno(err));
}

MTF_DEFINE_UTEST_PREPOST(mbio_test, disabled, test_pre, test_post)
{
    merr_t err;

    mpool_close(mp);
    trparams.io_uring = false;
    err = mpool_open(mtf_kvdb_home, &trparams, O_RDWR, &mp);
    ASSERT_EQ(0, merr_errno(err));

    ASSERT_EQ(NULL, mpool_mbio_create(mp, DEPTH));
}

static uint64_t
mblock_write_small(struct mtf_test_info *lcl_ti, bool async)
{
    const struct iovec iov = { data, PAGE_SIZE };
    uint64_t mbid;
    merr_t err;

    err = mpool_mblock_alloc(mp, HSE_MCLASS_CAPACITY, 0, &mbid, NULL);
    ASSERT_EQ_RET(0, merr_errno(err), 0);

    if (async) {
        struct mpool_mbio *mbio = mpool_mbio_create(mp, 1);
        struct mpool_mbio_tag tag = {};

        err = mpool_mbio_write(mbio, mbid, &iov, 1, &tag);
        if (!err)
            err = mpool_mbio_wait(mbio, &tag);
        mpool_mbio_destroy(mbio);
    } else {
        err = mpool_mblock_write(mp, mbid, &iov, 1);
    }
    ASSERT_EQ_RET(0, merr_errno(err), 0);

    return mbid;
}

/* All mblocks go to one file, such that they share the syncs. */
static int
test_pre_one_file(struct mtf_test_info *info)
{
    merr_t err;

    setup_mclass_with_params(
        HSE_MCLASS_CAPACITY, 1, MPOOL_MBLOCK_SIZE_DEFAULT, MPOOL_MCLASS_FILESZ_DEFAULT);
    trparams.io_uring = true;

    err = mpool_create(mtf_kvdb_home, &tcparams);
    if (!err)
        err = mpool_open(mtf_kvdb_home, &trparams, O_RDWR, &mp);

    return merr_errno(err);
}

static atomic_int syncc;

/* Count the syncs of the data, and leave those of the metadata alone. */
static bool
is_data(int fd)
{
    char path[64], name[PATH_MAX] = "";

    snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
    if (readlink(path, name, sizeof(name) - 1) == -1 || !strstr(name, "/mblock-data"))
        return false;

    syncc++;

    return true;
}

static int
sync_ok(int fd)
{
    is_data(fd);

    return 0;
}

/* The writes are not synchronous.  Hence, a commit without a sync could lose data. */
MTF_DEFINE_UTEST_PREPOST(mbio_test, commit_syncs, test_pre_one_file, test_post)
{
    uint64_t mbidv[2];
    merr_t err;

    for (int async = 0; async < 2; async++) {
        syncc = 0;
        io_fault_fdatasync(sync_ok);
        mbidv[0] = mblock_write_small(lcl_ti, async);
        mbidv[1] = mblock_write_small(lcl_ti, async);
        for (int i = 0; i < 2; i++) {
            err = mpool_mblock_seal(mp, mbidv[i]);
            ASSERT_EQ(0, merr_errno(err));
        }
        ASSERT_EQ(0, syncc);

        err = mpool_mblock_commit(mp, mbidv[0]);
        ASSERT_EQ(0, merr_errno(err));
        ASSERT_EQ(1, syncc);

        /* This was written before the first sync. */
        err = mpool_mblock_commit(mp, mbidv[1]);
        ASSERT_EQ(0, merr_errno(err));
        ASSERT_EQ(1, syncc);

        mbidv[0] = mblock_write_small(lcl_ti, async);
        err = mpool_mblock_commit(mp, mbidv[0]);
        ASSERT_EQ(0, merr_errno(err));
        ASSERT_EQ(2, syncc);

        /* A clone is no write, but its data needs the sync as well. */
        err = mpool_mblock_clone(mp, mbidv[0], 0, 0, &mbidv[1]);
        ASSERT_EQ(0, merr_errno(err));
        ASSERT_EQ(2, syncc);
        err = mpool_mblock_commit(mp, mbidv[1]);
        ASSERT_EQ(0, merr_errno(err));
        ASSERT_EQ(3, syncc);
    }
}

static int
sync_fails(int fd)
{
    return is_data(fd) ? EIO : 0;
}

/* The kernel reports an error once, and then forgets about the data.  Hence, no commit may
 * succeed anymore, even if a later sync does.
 */
MTF_DEFINE_UTEST_PREPOST(mbio_test, sync_error, test_pre_one_file, test_post)
{
    struct mblock_props props;
    uint64_t mbidv[4];
    merr_t err;

    for (int i = 0; i < 3; i++)
        mbidv[i] = mblock_write_small(lcl_ti, i % 2);

    err = mpool_mblock_commit(mp, mbidv[0]);
    ASSERT_EQ(0, merr_errno(err));

    mbidv[3] = mblock_write_small(lcl_ti, true);
    io_fault_fdatasync(sync_fails);
    err = mpool_mblock_commit(mp, mbidv[1]);
    ASSERT_EQ(EIO, merr_errno(err));

    io_fault_fdatasync(NULL);
    err = mpool_mblock_commit(mp, mbidv[2]);
    ASSERT_EQ(EIO, merr_errno(err));
    err = mpool_mblock_commit(mp, mbidv[3]);
    ASSERT_EQ(EIO, merr_errno(err));

    /* Only the first one exists after a restart. */
    mpool_close(mp);
    err = mpool_open(mtf_kvdb_home, &trparams, O_RDWR, &mp);
    ASSERT_EQ(0, merr_errno(err));
    for (int i = 0; i < 4; i++) {
        err = mpool_mblock_props_get(mp, mbidv[i], &props);
        ASSERT_EQ(i == 0 ? 0 : ENOENT, merr_errno(err));
    }
}

static sem_t sync_started, sync_continue;

static int
sync_blocks(int fd)
{
    if (is_data(fd) && syncc == 1) {
        sem_post(&sync_started);
        sem_wait(&sync_continue);
    }

    return 0;
}

static void *
commit_thread(void *arg)
{
    return (void *)(intptr_t)merr_errno(mpool_mblock_commit(mp, *(uint64_t *)arg));
}

/* A commit may only rely on a sync by another thread if that began after the write. */
MTF_DEFINE_UTEST_PREPOST(mbio_test, concurrent_commits, test_pre_one_file, test_post)
{
    pthread_t tidv[3];
    uint64_t mbidv[3];
    void *rc;

    sem_init(&sync_started, 0, 0);
    sem_init(&sync_continue, 0, 0);

    mbidv[0] = mblock_write_small(lcl_ti, true);
    mbidv[1] = mblock_write_small(lcl_ti, true);

    syncc = 0;
    io_fault_fdatasync(sync_blocks);
    ASSERT_EQ(0, pthread_create(&tidv[0], NULL, commit_thread, &mbidv[0]));
    sem_wait(&sync_started);

    /* The sync that is in progress covers mblock 1, but it may miss mblock 2. */
    ASSERT_EQ(0, pthread_create(&tidv[1], NULL, commit_thread, &mbidv[1]));
    usleep(100000);
    ASSERT_EQ(EBUSY, pthread_tryjoin_np(tidv[1], &rc));

    mbidv[2] = mblock_write_small(lcl_ti, true);
    ASSERT_EQ(0, pthread_create(&tidv[2], NULL, commit_thread, &mbidv[2]));
    usleep(100000);
    ASSERT_EQ(EBUSY, pthread_tryjoin_np(tidv[2], &rc));

    sem_post(&sync_continue);
    for (int i = 0; i < 3; i++) {
        ASSERT_EQ(0, pthread_join(tidv[i], &rc));
        ASSERT_EQ(0, (intptr_t)rc);
    }
    ASSERT_EQ(2, syncc);
}

static int
init_rejects_flags(unsigned int flags)
{
    return flags ? EINVAL : 0;
}

static int
init_forbidden(unsigned int flags)
{
    return EPERM;
}

/* Is each file with data open with O_SYNC (1), none (0), or some (-1)? */
static int
data_files_osync(void)
{
    int nosync = 0, osync = 0;

    for (int fd = 0; fd < 1024; fd++) {
        const int flags = fcntl(fd, F_GETFL);

        if (flags == -1 || !is_data(fd))
            continue;
        if ((flags & O_SYNC) == O_SYNC)
            osync++;
        else
            nosync++;
    }

    return osync && nosync ? -1 : osync > 0;
}

/* Kernels before 5.19 do not know the flags for the ring. */
MTF_DEFINE_UTEST_PREPOST(mbio_test, old_kernel, test_pre_one_file, test_post)
{
    merr_t err;

    mpool_close(mp);
    io_fault_queue_init(init_rejects_flags);
    err = mpool_open(mtf_kvdb_home, &trparams, O_RDWR, &mp);
    ASSERT_EQ(0, merr_errno(err));
    ASSERT_TRUE(mpool_mbio_enabled(mp));

    err = mpool_mblock_commit(mp, mblock_write_small(lcl_ti, true));
    ASSERT_EQ(0, merr_errno(err));
}

/* A container may forbid io_uring.  Then, all writes must be synchronous again. */
MTF_DEFINE_UTEST_PREPOST(mbio_test, forbidden, test_pre_one_file, test_post)
{
    merr_t err;

    ASSERT_EQ(0, data_files_osync());

    mpool_close(mp);
    io_fault_queue_init(init_forbidden);
    err = mpool_open(mtf_kvdb_home, &trparams, O_RDWR, &mp);
    ASSERT_EQ(0, merr_errno(err));

    ASSERT_FALSE(mpool_mbio_enabled(mp));
    ASSERT_EQ(NULL, mpool_mbio_create(mp, DEPTH));
    ASSERT_EQ(1, data_files_osync());

    err = mpool_mblock_commit(mp, mblock_write_small(lcl_ti, false));
    ASSERT_EQ(0, merr_errno(err));
}

/* If there is no ring later on, the caller writes synchronously, and the commit still syncs. */
MTF_DEFINE_UTEST_PREPOST(mbio_test, no_more_rings, test_pre_one_file, test_post)
{
    merr_t err;

    io_fault_queue_init(init_forbidden);
    ASSERT_TRUE(mpool_mbio_enabled(mp));
    ASSERT_EQ(NULL, mpool_mbio_create(mp, DEPTH));

    syncc = 0;
    io_fault_fdatasync(sync_ok);
    err = mpool_mblock_commit(mp, mblock_write_small(lcl_ti, false));
    ASSERT_EQ(0, merr_errno(err));
    ASSERT_EQ(1, syncc);
}

MTF_END_UTEST_COLLECTION(mbio_test)
