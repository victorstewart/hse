/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2026 The HSE authors
 */

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <hse/hse.h>

#include <hse/util/base.h>

#include <hse/test/fixtures/kvdb.h>
#include <hse/test/fixtures/kvs.h>
#include <hse/test/mtf/framework.h>
#include <hse/test/support/syscall_fault.h>

/* Fill up a buffer of the WAL with records that take hardly any space in c0, so that c0 does not
 * see a reason to start an ingest.  Only an ingest frees the buffer, though.
 */

#define WRITERS 3
#define KEYC    5000

/* The records of a transaction with one small put take more than 200 bytes.  A buffer has 256 MiB. */
#define TXNC (2u << 20)

/* This is far more than what any of the tests need.  If a writer hangs, nothing else ends it. */
#define TIMEOUT_SEC 100

enum mode { MODE_COMMIT, MODE_ABORT /* most of the transactions */ };

struct writer {
    pthread_t tid;
    int id;
    enum mode mode;
    unsigned int count;             /* how many transactions to do */
    uint32_t valv[KEYC / WRITERS];  /* what was committed last */
    uint32_t syncv[KEYC / WRITERS]; /* the same at the time of the last sync */
    uint32_t failed;                /* the commit that failed, thus may be visible or not */
    hse_err_t err;
};

static struct hse_kvdb *kvdb;
static struct hse_kvs *kvs;
static struct writer writerv[WRITERS];
static cpu_set_t cpus;
static atomic_ulong txnc; /* of all writers */

static const char *kvdb_paramv[] = { "durability.buffer.size=256", "c0_ingest_width=8",
                                     /* The system calls are easier to intercept. */
                                     "storage.io_uring.enabled=false",
                                     /* Must be last */
                                     "durability.buffer.managed=true" };
static size_t kvdb_paramc;
static const char *kvs_paramv[] = { "transactions.enabled=true" };

static int
setup(bool managed)
{
    cpu_set_t one;
    hse_err_t err;

    alarm(TIMEOUT_SEC);
    memset(writerv, 0, sizeof(writerv));
    kvdb_paramc = NELEM(kvdb_paramv) - !managed;

    err = fxt_kvdb_setup(mtf_kvdb_home, kvdb_paramc, kvdb_paramv, 0, NULL, &kvdb);
    if (!err)
        err = fxt_kvs_setup(kvdb, "kvs", NELEM(kvs_paramv), kvs_paramv, 0, NULL, &kvs);
    if (err)
        return hse_err_to_errno(err);

    /* The CPU determines the buffer. Bind the writers, but not the threads of HSE. */
    if (sched_getaffinity(0, sizeof(cpus), &cpus))
        return errno;
    CPU_ZERO(&one);
    for (int i = 0; i < CPU_SETSIZE; i++) {
        if (CPU_ISSET(i, &cpus)) {
            CPU_SET(i, &one);
            break;
        }
    }

    return sched_setaffinity(0, sizeof(one), &one) ? errno : 0;
}

static int
test_pre(struct mtf_test_info *info)
{
    return setup(false);
}

/* c0 uses the data in the buffer instead of copying it, thus the space is occupied for longer. */
static int
test_pre_managed(struct mtf_test_info *info)
{
    return setup(true);
}

static int
test_post(struct mtf_test_info *info)
{
    hse_err_t err;

    syscall_fault_pwritev(NULL);

    if (sched_setaffinity(0, sizeof(cpus), &cpus))
        return errno;

    err = fxt_kvdb_teardown(mtf_kvdb_home, kvdb);
    alarm(0);

    return hse_err_to_errno(err);
}

static void *
writer_main(void *arg)
{
    struct writer * const w = arg;
    struct hse_kvdb_txn *txn;

    txn = hse_kvdb_txn_alloc(kvdb);
    if (!txn)
        return NULL;

    for (uint32_t i = 1; i <= w->count && !w->err; i++) {
        /* An aborted transaction uses the same keys, and must not leave a trace. */
        const uint32_t slot = i % NELEM(w->valv), key = slot * WRITERS + w->id;
        const bool commit = w->mode == MODE_COMMIT || i % 100 == 0;

        w->err = hse_kvdb_txn_begin(kvdb, txn);
        if (!w->err)
            w->err = hse_kvs_put(kvs, 0, txn, &key, sizeof(key), &i, sizeof(i));
        if (!w->err && commit) {
            w->err = hse_kvdb_txn_commit(kvdb, txn);
            if (w->err)
                w->failed = i;
            else
                w->valv[slot] = i;
        } else if (!w->err) {
            w->err = hse_kvdb_txn_abort(kvdb, txn);
        }
        atomic_fetch_add(&txnc, 1);
    }

    hse_kvdb_txn_free(kvdb, txn);

    return NULL;
}

static int
writers_run(enum mode mode, unsigned int count)
{
    for (int i = 0; i < WRITERS; i++) {
        writerv[i].id = i;
        writerv[i].mode = mode;
        writerv[i].count = count / WRITERS;
        writerv[i].err = 0;
        writerv[i].failed = 0;
        if (pthread_create(&writerv[i].tid, NULL, writer_main, &writerv[i]))
            return -1;
    }

    for (int i = 0; i < WRITERS; i++) {
        if (pthread_join(writerv[i].tid, NULL))
            return -1;
    }

    return 0;
}

enum state {
    HEALTHY,
    FAILED,    /* A KVDB in bad health may refuse a lookup, but must not return a wrong result. */
    RECOVERED, /* What was not synced before the failure may be lost. */
};

/* Returns the number of keys with a wrong result. */
static int
check(enum state state)
{
    int bad = 0;

    for (uint32_t key = 0; key < NELEM(writerv->valv) * WRITERS; key++) {
        const struct writer *w = &writerv[key % WRITERS];
        const uint32_t slot = key / WRITERS, last = w->valv[slot];
        const uint32_t first = state == RECOVERED ? w->syncv[slot] : last;
        uint32_t val = 0;
        hse_err_t err;
        bool found;
        size_t len;

        err = hse_kvs_get(kvs, 0, NULL, &key, sizeof(key), &found, &val, sizeof(val), &len);
        if (err)
            bad += state != FAILED;
        else if (!found)
            bad += first != 0;
        else
            bad += len != sizeof(val) || val % NELEM(w->valv) != slot || val < first ||
                (val > last && val != w->failed);
    }

    return bad;
}

static hse_err_t
reopen(void)
{
    hse_err_t err;

    err = hse_kvdb_close(kvdb);
    if (!err)
        err = hse_kvdb_open(mtf_kvdb_home, kvdb_paramc, kvdb_paramv, &kvdb);
    if (!err)
        err = hse_kvdb_kvs_open(kvdb, "kvs", NELEM(kvs_paramv), kvs_paramv, &kvs);

    return err;
}

static hse_err_t
sync_all(void)
{
    for (int i = 0; i < WRITERS; i++)
        memcpy(writerv[i].syncv, writerv[i].valv, sizeof(writerv->valv));

    return hse_kvdb_sync(kvdb, 0);
}

static bool
is_wal_file(int fd)
{
    char link[64], path[PATH_MAX];
    ssize_t len;

    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    len = readlink(link, path, sizeof(path) - 1);
    if (len <= 0)
        return false;
    path[len] = 0;

    return strstr(path, "/wal-") != NULL;
}

/* Wait until the buffer is full, and thus all writers are waiting as well. */
static void
writers_stuck(void)
{
    unsigned long last;

    do {
        last = atomic_load(&txnc);
        usleep(300000);
    } while (atomic_load(&txnc) != last);
}

static ssize_t
slow_ingest(int fd, size_t len, off_t off)
{
    static atomic_ulong seen;

    if (!is_wal_file(fd) && atomic_load(&seen) != atomic_load(&txnc)) {
        writers_stuck();
        atomic_store(&seen, atomic_load(&txnc));
    }

    return len;
}

static ssize_t
fault_ingest(int fd, size_t len, off_t off)
{
    if (is_wal_file(fd))
        return len;

    writers_stuck();

    return -EIO;
}

static ssize_t
fault_flush(int fd, size_t len, off_t off)
{
    if (!is_wal_file(fd))
        return len;

    writers_stuck();

    return -EIO;
}

MTF_BEGIN_UTEST_COLLECTION(wal_full_test)

static void
writers_succeed(struct mtf_test_info *lcl_ti, enum mode mode)
{
    ASSERT_EQ(0, writers_run(mode, TXNC));
    for (int i = 0; i < WRITERS; i++)
        ASSERT_EQ(0, hse_err_to_errno(writerv[i].err));

    ASSERT_EQ(0, check(HEALTHY));
    ASSERT_EQ(0, hse_err_to_errno(reopen()));
    ASSERT_EQ(0, check(HEALTHY));
}

MTF_DEFINE_UTEST_PREPOST(wal_full_test, commits, test_pre, test_post)
{
    writers_succeed(lcl_ti, MODE_COMMIT);
}

MTF_DEFINE_UTEST_PREPOST(wal_full_test, commits_managed, test_pre_managed, test_post)
{
    writers_succeed(lcl_ti, MODE_COMMIT);
}

/* The buffer frees up only after it was full for some time. */
MTF_DEFINE_UTEST_PREPOST(wal_full_test, slow_ingests, test_pre, test_post)
{
    syscall_fault_pwritev(slow_ingest);
    writers_succeed(lcl_ti, MODE_COMMIT);
}

MTF_DEFINE_UTEST_PREPOST(wal_full_test, slow_ingests_managed, test_pre_managed, test_post)
{
    syscall_fault_pwritev(slow_ingest);
    writers_succeed(lcl_ti, MODE_COMMIT);
}

MTF_DEFINE_UTEST_PREPOST(wal_full_test, aborts, test_pre, test_post)
{
    writers_succeed(lcl_ti, MODE_ABORT);
}

MTF_DEFINE_UTEST_PREPOST(wal_full_test, aborts_managed, test_pre_managed, test_post)
{
    writers_succeed(lcl_ti, MODE_ABORT);
}

/* If space cannot become available any more, then writers must get an error, and not wait. */
MTF_DEFINE_UTEST_PREPOST(wal_full_test, ingest_fails, test_pre, test_post)
{
    ASSERT_EQ(0, writers_run(MODE_COMMIT, KEYC));
    ASSERT_EQ(0, hse_err_to_errno(sync_all()));

    syscall_fault_pwritev(fault_ingest);
    ASSERT_EQ(0, writers_run(MODE_ABORT, UINT_MAX));
    for (int i = 0; i < WRITERS; i++)
        ASSERT_EQ(EIO, hse_err_to_errno(writerv[i].err));
    syscall_fault_pwritev(NULL);

    ASSERT_EQ(0, check(FAILED));
    ASSERT_EQ(0, hse_err_to_errno(reopen()));
    ASSERT_EQ(0, check(RECOVERED));

    /* All is well after the restart. */
    ASSERT_EQ(0, writers_run(MODE_COMMIT, KEYC * WRITERS));
    for (int i = 0; i < WRITERS; i++)
        ASSERT_EQ(0, hse_err_to_errno(writerv[i].err));
    ASSERT_EQ(0, check(HEALTHY));
}

MTF_DEFINE_UTEST_PREPOST(wal_full_test, flush_fails, test_pre, test_post)
{
    ASSERT_EQ(0, writers_run(MODE_COMMIT, KEYC));
    ASSERT_EQ(0, hse_err_to_errno(sync_all()));

    syscall_fault_pwritev(fault_flush);
    ASSERT_EQ(0, writers_run(MODE_ABORT, UINT_MAX));
    for (int i = 0; i < WRITERS; i++)
        ASSERT_EQ(EIO, hse_err_to_errno(writerv[i].err));
    ASSERT_NE(0, hse_err_to_errno(hse_kvdb_sync(kvdb, 0)));
    syscall_fault_pwritev(NULL);

    ASSERT_EQ(0, check(FAILED));
    ASSERT_EQ(0, hse_err_to_errno(reopen()));
    ASSERT_EQ(0, check(RECOVERED));
}

MTF_END_UTEST_COLLECTION(wal_full_test)
