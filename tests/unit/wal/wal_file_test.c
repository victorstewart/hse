/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2026 The HSE authors
 */

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/stat.h>
#include <sys/uio.h>

#include <hse/error/merr.h>
#include <hse/ikvdb/omf_version.h>
#include <hse/mpool/mpool.h>
#include <hse/util/page.h>
#include <hse/util/workqueue.h>

#include <hse/test/mock/api.h>
#include <hse/test/mtf/framework.h>
#include <hse/test/support/io_fault.h>
#include <hse/test/support/random_buffer.h>

#include "mpool/common.h"
#include "wal.h"
#include "wal_file.h"

/* The WAL writes zeroes ahead of the records in the background.  These tests hold such a write at
 * the worst moment, and verify that the zeroes never end up on top of records.
 */

#define KIB      1024ul
#define HDR_LEN  PAGE_SIZE /* the data begins after the header of the file */
#define CAPACITY (8192 * KIB)

static struct mpool *mp;
static struct wal_fileset *wfset;
static struct workqueue_struct *wq;
static char *data, *readbuf;

static bool hold; /* a write of zeroes waits for held_continue */
static int zero_errno;
static atomic_int zeroc;
static sem_t held, held_continue;

static int
on_write(const struct iovec *iov, int iovc)
{
    const char *buf = iov->iov_base;

    if (iov->iov_len != 1024 * KIB || buf[0] || memcmp(buf, buf + 1, PAGE_SIZE))
        return 0;

    zeroc++;
    if (hold) {
        sem_post(&held);
        sem_wait(&held_continue);
    }

    return zero_errno;
}

static int
collection_pre(struct mtf_test_info *info)
{
    data = aligned_alloc(PAGE_SIZE, CAPACITY);
    readbuf = aligned_alloc(PAGE_SIZE, CAPACITY);
    if (!data || !readbuf)
        return ENOMEM;
    randomize_buffer(data, CAPACITY, 7);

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
    err = mpool_create(mtf_kvdb_home, &tcparams);
    if (!err)
        err = mpool_open(mtf_kvdb_home, &trparams, O_RDWR, &mp);
    if (err)
        return merr_errno(err);

    hold = false;
    zero_errno = 0;
    zeroc = 0;
    sem_init(&held, 0, 0);
    sem_init(&held_continue, 0, 0);
    io_fault_pwritev(on_write);

    wfset = wal_fileset_open(mp, HSE_MCLASS_CAPACITY, CAPACITY, WAL_MAGIC, WAL_VERSION);
    wq = alloc_workqueue("zero_test", 0, 1, 1);
    if (!wfset || !wq)
        return ENOMEM;
    wal_fileset_flags_set(wfset, O_DIRECT | O_CREAT);
    wal_fileset_zerowq_set(wfset, wq);

    return 0;
}

static int
test_post(struct mtf_test_info *info)
{
    destroy_workqueue(wq);
    wal_fileset_close(wfset, UINT64_MAX, UINT64_MAX, UINT64_MAX);
    io_fault_pwritev(NULL);
    mpool_close(mp);
    mpool_destroy(mtf_kvdb_home, &tdparams);

    return mpool_test_post(info);
}

MTF_BEGIN_UTEST_COLLECTION_PREPOST(wal_file_test, collection_pre, collection_post)

struct file {
    struct wal_file *wfile;
    int id;
    size_t len; /* bytes of data in the file */
};

static void
file_open(struct mtf_test_info *lcl_ti, struct file *f, int id)
{
    merr_t err;

    f->id = id;
    f->len = 0;
    err = wal_file_open(wfset, 1, id, false, &f->wfile);
    ASSERT_EQ(0, merr_errno(err));
}

/* Append the next part of the data. */
static merr_t
file_append(struct file *f, size_t len)
{
    merr_t err;

    err = wal_file_write(f->wfile, data + f->len, len, false);
    f->len += len;

    return err;
}

struct append {
    pthread_t tid;
    struct file *f;
    size_t len;
};

static void *
append_thread(void *arg)
{
    struct append *a = arg;

    return (void *)(intptr_t)merr_errno(file_append(a->f, a->len));
}

static void *
complete_thread(void *arg)
{
    struct append *a = arg;

    return (void *)(intptr_t)merr_errno(wal_file_complete(wfset, a->f->wfile));
}

/* The file must contain the data, and zeroes after it. */
static void
file_verify(struct mtf_test_info *lcl_ti, struct file *f)
{
    char path[PATH_MAX + 64];
    struct stat st;
    ssize_t cc;
    int fd;

    snprintf(path, sizeof(path), "%s/%s-1-%d", capacity_path, WAL_FILE_PFX, f->id);
    fd = open(path, O_RDONLY);
    ASSERT_NE(-1, fd);
    ASSERT_EQ(0, fstat(fd, &st));
    ASSERT_EQ(CAPACITY, st.st_size);
    cc = pread(fd, readbuf, CAPACITY - HDR_LEN, HDR_LEN);
    close(fd);

    ASSERT_EQ(CAPACITY - HDR_LEN, cc);
    ASSERT_EQ(0, memcmp(data, readbuf, f->len));

    /* The last page is written as a whole. */
    for (size_t i = PAGE_ALIGN(f->len); i < cc; i++)
        ASSERT_EQ(0, readbuf[i]);
}

/* Records arrive at the zeroes while those are being written. */
MTF_DEFINE_UTEST_PREPOST(wal_file_test, overlap_in_progress, test_pre, test_post)
{
    struct append a;
    struct file f;
    void *rc;

    file_open(lcl_ti, &f, 0);
    ASSERT_EQ(0, merr_errno(file_append(&f, 5000)));

    hold = true;
    wal_file_zero_ahead(f.wfile);
    sem_wait(&held);

    /* Records before the zeroes do not wait. */
    ASSERT_EQ(0, merr_errno(file_append(&f, 100 * KIB)));

    a.f = &f;
    a.len = 700 * KIB;
    ASSERT_EQ(0, pthread_create(&a.tid, NULL, append_thread, &a));
    usleep(100000);
    ASSERT_EQ(EBUSY, pthread_tryjoin_np(a.tid, &rc));

    sem_post(&held_continue);
    ASSERT_EQ(0, pthread_join(a.tid, &rc));
    ASSERT_EQ(0, (intptr_t)rc);
    ASSERT_EQ(1, zeroc);
    file_verify(lcl_ti, &f);

    ASSERT_EQ(0, merr_errno(wal_file_complete(wfset, f.wfile)));
}

/* Records arrive at the zeroes before the worker gets to write those. */
MTF_DEFINE_UTEST_PREPOST(wal_file_test, overlap_queued, test_pre, test_post)
{
    struct file fv[2];

    for (int i = 0; i < 2; i++) {
        file_open(lcl_ti, &fv[i], i);
        ASSERT_EQ(0, merr_errno(file_append(&fv[i], 5000)));
    }

    /* File 0 keeps the only worker busy. */
    hold = true;
    wal_file_zero_ahead(fv[0].wfile);
    sem_wait(&held);
    wal_file_zero_ahead(fv[1].wfile);

    /* This does not wait for the worker, but takes the work away. */
    ASSERT_EQ(0, merr_errno(file_append(&fv[1], 700 * KIB)));

    /* It is not queued twice. */
    wal_file_zero_ahead(fv[1].wfile);

    hold = false;
    sem_post(&held_continue);
    flush_workqueue(wq);
    ASSERT_EQ(1, zeroc);
    file_verify(lcl_ti, &fv[0]);
    file_verify(lcl_ti, &fv[1]);

    /* From now on, zeroes are written again. */
    wal_file_zero_ahead(fv[1].wfile);
    flush_workqueue(wq);
    ASSERT_EQ(2, zeroc);
    file_verify(lcl_ti, &fv[1]);

    for (int i = 0; i < 2; i++)
        ASSERT_EQ(0, merr_errno(wal_file_complete(wfset, fv[i].wfile)));
}

/* A file can be closed after its completion.  Hence, that waits for the worker. */
MTF_DEFINE_UTEST_PREPOST(wal_file_test, complete, test_pre, test_post)
{
    struct append av[2];
    struct file fv[2];
    void *rc;

    for (int i = 0; i < 2; i++) {
        file_open(lcl_ti, &fv[i], i);
        ASSERT_EQ(0, merr_errno(file_append(&fv[i], 5000)));
    }

    /* The zeroes of file 0 are being written, and those of file 1 are queued. */
    hold = true;
    wal_file_zero_ahead(fv[0].wfile);
    sem_wait(&held);
    wal_file_zero_ahead(fv[1].wfile);

    for (int i = 0; i < 2; i++) {
        av[i].f = &fv[i];
        ASSERT_EQ(0, pthread_create(&av[i].tid, NULL, complete_thread, &av[i]));
    }
    usleep(100000);
    for (int i = 0; i < 2; i++)
        ASSERT_EQ(EBUSY, pthread_tryjoin_np(av[i].tid, &rc));

    sem_post(&held_continue);
    for (int i = 0; i < 2; i++) {
        ASSERT_EQ(0, pthread_join(av[i].tid, &rc));
        ASSERT_EQ(0, (intptr_t)rc);
    }
    ASSERT_EQ(1, zeroc);
    file_verify(lcl_ti, &fv[0]);
    file_verify(lcl_ti, &fv[1]);
}

/* An error is no problem, because the records do not depend on the zeroes. */
MTF_DEFINE_UTEST_PREPOST(wal_file_test, error, test_pre, test_post)
{
    struct file f;

    zero_errno = EIO;
    file_open(lcl_ti, &f, 0);
    for (int i = 0; i < 40; i++) {
        ASSERT_EQ(0, merr_errno(file_append(&f, 50 * KIB + i)));
        wal_file_zero_ahead(f.wfile);
    }
    flush_workqueue(wq);
    ASSERT_GT(zeroc, 0);
    file_verify(lcl_ti, &f);
    ASSERT_EQ(0, merr_errno(wal_file_complete(wfset, f.wfile)));
}

/* Fill the file up to its end, where no space is left for zeroes. */
MTF_DEFINE_UTEST_PREPOST(wal_file_test, end_of_file, test_pre, test_post)
{
    struct file f;

    file_open(lcl_ti, &f, 0);
    while (f.len + 17 * KIB < CAPACITY - HDR_LEN) {
        ASSERT_EQ(0, merr_errno(file_append(&f, 3 * KIB + f.len % 13000)));
        wal_file_zero_ahead(f.wfile);
    }
    flush_workqueue(wq);
    ASSERT_GE(zeroc, 5);
    ASSERT_LE(zeroc, 8);
    file_verify(lcl_ti, &f);
    ASSERT_EQ(0, merr_errno(wal_file_complete(wfset, f.wfile)));
}

MTF_END_UTEST_COLLECTION(wal_file_test)
