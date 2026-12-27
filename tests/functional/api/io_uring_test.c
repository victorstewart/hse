/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2026 The HSE authors
 */

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <sys/epoll.h>
#include <sys/stat.h>

#include <hse/experimental.h>
#include <hse/hse.h>

#include <hse/util/base.h>

#include <hse/test/fixtures/kvdb.h>
#include <hse/test/fixtures/kvs.h>
#include <hse/test/mtf/framework.h>
#include <hse/test/support/io_fault.h>

#define KEYC     12000
#define VLEN_MAX (300 << 10)

static uint32_t genv[KEYC]; /* what each key should contain, 0 if it does not exist */
static uint32_t gen;
static bool full_compact; /* compact all from the open on, instead of nothing */
static uint64_t *valbuf, *expectbuf, *pattern;

static int
collection_pre(struct mtf_test_info *info)
{
    valbuf = malloc(VLEN_MAX);
    expectbuf = malloc(VLEN_MAX);
    pattern = malloc(3 * VLEN_MAX);

    /* Half of it can be compressed. */
    for (size_t i = 0; i < 3 * VLEN_MAX / 8; i++)
        pattern[i] = i % 8 < 4 ? 0 : i * 0x9e3779b97f4a7c15ul;

    return 0;
}

static int
collection_post(struct mtf_test_info *info)
{
    free(valbuf);
    free(expectbuf);
    free(pattern);

    return 0;
}

static int
test_pre(struct mtf_test_info *info)
{
    memset(genv, 0, sizeof(genv));
    gen = 0;

    return 0;
}

static int
test_post(struct mtf_test_info *info)
{
    io_fault_inject(NULL);
    io_fault_fdatasync(NULL);
    io_fault_pwritev(NULL);
    io_fault_queue_init(NULL);
    io_fault_fsync(NULL);
    full_compact = false;

    return 0;
}

MTF_BEGIN_UTEST_COLLECTION_PREPOST(io_uring_test, collection_pre, collection_post)

static uint32_t
mix(uint64_t x)
{
    return (x + 1) * 0x9e3779b97f4a7c15ul >> 33;
}

/* From values that go into the kblocks to those that need several reads */
static size_t
val_make(uint64_t *buf, uint32_t key, uint32_t g)
{
    const uint32_t r = mix(key * 1000003ul + g);
    const size_t maxv[] = { 9, 100, 1000, 5000, 5000, 5000, 20000, 20000 };
    const size_t max = r % 500 == 0 ? VLEN_MAX : maxv[r % 8];
    const size_t len = 1 + r / 8 % max;

    memcpy(buf, pattern + r % (VLEN_MAX / 8), len);
    if (len >= 8) {
        ((uint32_t *)buf)[0] = key;
        ((uint32_t *)buf)[1] = g;
    }

    return len;
}

/* Put or delete @c keys. */
static void
update(struct mtf_test_info *lcl_ti, struct hse_kvs *kvs, int c, bool may_fail)
{
    char key[32];
    hse_err_t err;

    for (int i = 0; i < c; i++) {
        const uint32_t k = mix(++gen) % KEYC;
        const size_t klen = sprintf(key, "key%06u", k);

        if (mix(gen * 7ul) % 10 == 0) {
            err = hse_kvs_delete(kvs, 0, NULL, key, klen);
            if (!err)
                genv[k] = 0;
        } else {
            err = hse_kvs_put(kvs, 0, NULL, key, klen, valbuf, val_make(valbuf, k, gen));
            if (!err)
                genv[k] = gen;
        }
        if (!may_fail)
            ASSERT_EQ(0, hse_err_to_errno(err));
    }
}

static void
verify(struct mtf_test_info *lcl_ti, struct hse_kvs *kvs)
{
    struct hse_kvs_cursor *cur;
    char key[32];
    hse_err_t err;
    size_t len;
    bool found, eof;

    for (uint32_t k = 0; k < KEYC; k++) {
        const size_t klen = sprintf(key, "key%06u", k);

        err = hse_kvs_get(kvs, 0, NULL, key, klen, &found, valbuf, VLEN_MAX, &len);
        ASSERT_EQ(0, hse_err_to_errno(err));
        ASSERT_EQ(genv[k] != 0, found);
        if (found) {
            ASSERT_EQ(val_make(expectbuf, k, genv[k]), len);
            ASSERT_EQ(0, memcmp(expectbuf, valbuf, len));
        }
    }

    err = hse_kvs_cursor_create(kvs, 0, NULL, NULL, 0, &cur);
    ASSERT_EQ(0, hse_err_to_errno(err));
    for (uint32_t k = 0; k <= KEYC; k++) {
        const void *ckey, *cval;
        size_t cklen, cvlen;

        if (k < KEYC && genv[k] == 0)
            continue;

        err = hse_kvs_cursor_read(cur, 0, &ckey, &cklen, &cval, &cvlen, &eof);
        ASSERT_EQ(0, hse_err_to_errno(err));
        ASSERT_EQ(k == KEYC, eof);
        if (!eof) {
            ASSERT_EQ(sprintf(key, "key%06u", k), cklen);
            ASSERT_EQ(0, memcmp(key, ckey, cklen));
            ASSERT_EQ(val_make(expectbuf, k, genv[k]), cvlen);
            ASSERT_EQ(0, memcmp(expectbuf, cval, cvlen));
        }
    }
    err = hse_kvs_cursor_destroy(cur);
    ASSERT_EQ(0, hse_err_to_errno(err));
}

/* Wait at most @secs.  A compaction that fails is tried again and again. */
static void
compact(struct mtf_test_info *lcl_ti, struct hse_kvdb *kvdb, int secs)
{
    struct hse_kvdb_compact_status status;
    hse_err_t err;

    err = hse_kvdb_compact(kvdb, HSE_KVDB_COMPACT_FULL);
    ASSERT_EQ(0, hse_err_to_errno(err));
    for (int i = 0; i < secs * 10; i++) {
        usleep(100000);
        err = hse_kvdb_compact_status_get(kvdb, &status);
        ASSERT_EQ(0, hse_err_to_errno(err));
        if (!status.kvcs_active)
            break;
    }
}

static struct hse_kvdb *
kvdb_open(struct mtf_test_info *lcl_ti, bool io_uring, bool wal, struct hse_kvs **kvs)
{
    const char *paramv[] = {
        io_uring ? "storage.io_uring.enabled=true" : "storage.io_uring.enabled=false",
        wal ? "durability.enabled=true" : "durability.enabled=false",
        full_compact ? "csched_full_compact=true" : "csched_full_compact=false",
    };
    const char *kvs_paramv[] = { "value.compression.default=on" };
    struct hse_kvdb *kvdb = NULL;
    hse_err_t err;

    err = hse_kvdb_open(mtf_kvdb_home, NELEM(paramv), paramv, &kvdb);
    ASSERT_EQ_RET(0, hse_err_to_errno(err), NULL);

    /* Compress the values in every other round. */
    err = hse_kvdb_kvs_open(kvdb, "kvs", gen % 2, kvs_paramv, kvs);
    ASSERT_EQ_RET(0, hse_err_to_errno(err), NULL);

    return kvdb;
}

static void
kvdb_make(struct mtf_test_info *lcl_ti)
{
    struct hse_kvdb *kvdb;
    struct hse_kvs *kvs;
    hse_err_t err;

    err = fxt_kvdb_setup(mtf_kvdb_home, 0, NULL, 0, NULL, &kvdb);
    ASSERT_EQ(0, hse_err_to_errno(err));
    err = fxt_kvs_setup(kvdb, "kvs", 0, NULL, 0, NULL, &kvs);
    ASSERT_EQ(0, hse_err_to_errno(err));
    err = hse_kvdb_close(kvdb);
    ASSERT_EQ(0, hse_err_to_errno(err));
}

/* All that can happen to a request without being an error */
static struct io_fault
fault_transient(uint64_t nr)
{
    const int errv[] = { -EAGAIN, -EBUSY, -ENOMEM, -EINTR, 0 };
    const int resv[] = { -EAGAIN, -EINTR, -ECANCELED, 0 };
    const uint32_t r = mix(nr);

    switch (r % 8) {
    case 0:
        return (struct io_fault){ IO_FAULT_SUBMIT, errv[r / 8 % 5] };
    case 1:
        return (struct io_fault){ IO_FAULT_RESULT, resv[r / 8 % 4] };
    case 2:
        return (struct io_fault){ IO_FAULT_SHORT, (1 + r / 8 % 40) * 4096 };
    default:
        return (struct io_fault){ 0 };
    }
}

/* Alternate between synchronous and asynchronous I/O on the same KVDB. */
MTF_DEFINE_UTEST_PREPOST(io_uring_test, data_integrity, test_pre, test_post)
{
    hse_err_t err;

    kvdb_make(lcl_ti);
    full_compact = true;

    for (int round = 0; round < 8; round++) {
        const bool io_uring = round % 4 != 1, wal = round % 3 != 2;
        struct hse_kvdb *kvdb;
        struct hse_kvs *kvs;

        gen += (gen ^ round) & 1;
        io_fault_inject(round >= 2 ? fault_transient : NULL);

        kvdb = kvdb_open(lcl_ti, io_uring, wal, &kvs);
        ASSERT_NE(NULL, kvdb);

        for (int i = 0; i < 6; i++) {
            update(lcl_ti, kvs, KEYC / 6, false);
            err = hse_kvdb_sync(kvdb, i % 2 ? HSE_KVDB_SYNC_ASYNC : 0);
            ASSERT_EQ(0, hse_err_to_errno(err));
        }
        verify(lcl_ti, kvs);

        compact(lcl_ti, kvdb, 30);
        verify(lcl_ti, kvs);

        if (io_uring)
            ASSERT_GT(io_fault_submissions(), 0);
        else
            ASSERT_EQ(0, io_fault_submissions());

        err = hse_kvdb_close(kvdb);
        ASSERT_EQ(0, hse_err_to_errno(err));

        /* Verify with the other kind of I/O. */
        kvdb = kvdb_open(lcl_ti, !io_uring, true, &kvs);
        ASSERT_NE(NULL, kvdb);
        verify(lcl_ti, kvs);
        err = hse_kvdb_close(kvdb);
        ASSERT_EQ(0, hse_err_to_errno(err));
    }

    err = hse_kvdb_drop(mtf_kvdb_home);
    ASSERT_EQ(0, hse_err_to_errno(err));
}

static struct io_fault
fault_eio(uint64_t nr)
{
    return (struct io_fault){ IO_FAULT_RESULT, -EIO };
}

/* A sync must not succeed if the write of a record has failed, and neither may a later one. */
MTF_DEFINE_UTEST_PREPOST(io_uring_test, wal_error, test_pre, test_post)
{
    static uint32_t synced[KEYC];
    struct hse_kvdb *kvdb;
    struct hse_kvs *kvs;
    hse_err_t err;

    kvdb_make(lcl_ti);
    kvdb = kvdb_open(lcl_ti, true, true, &kvs);
    ASSERT_NE(NULL, kvdb);

    update(lcl_ti, kvs, KEYC / 2, false);
    err = hse_kvdb_sync(kvdb, 0);
    ASSERT_EQ(0, hse_err_to_errno(err));
    memcpy(synced, genv, sizeof(synced));

    io_fault_inject(fault_eio);
    update(lcl_ti, kvs, KEYC, true);
    err = hse_kvdb_sync(kvdb, 0);
    ASSERT_NE(0, hse_err_to_errno(err));
    ASSERT_GT(io_fault_submissions(), 0);

    io_fault_inject(NULL);
    err = hse_kvdb_sync(kvdb, 0);
    ASSERT_NE(0, hse_err_to_errno(err));

    hse_kvdb_close(kvdb);

    /* What was synced before the error is still there, unless it was overwritten later. */
    kvdb = kvdb_open(lcl_ti, true, true, &kvs);
    ASSERT_NE(NULL, kvdb);
    for (uint32_t k = 0; k < KEYC; k++) {
        char key[32];
        const size_t klen = sprintf(key, "key%06u", k);
        size_t len;
        bool found;

        if (synced[k] != genv[k])
            continue;

        err = hse_kvs_get(kvs, 0, NULL, key, klen, &found, valbuf, VLEN_MAX, &len);
        ASSERT_EQ(0, hse_err_to_errno(err));
        ASSERT_EQ(genv[k] != 0, found);
        if (found) {
            ASSERT_EQ(val_make(expectbuf, k, genv[k]), len);
            ASSERT_EQ(0, memcmp(expectbuf, valbuf, len));
        }
    }

    err = fxt_kvdb_teardown(mtf_kvdb_home, kvdb);
    ASSERT_EQ(0, hse_err_to_errno(err));
}

/* A compaction that fails must leave its input alone. */
MTF_DEFINE_UTEST_PREPOST(io_uring_test, compaction_error, test_pre, test_post)
{
    struct hse_kvdb *kvdb;
    struct hse_kvs *kvs;
    hse_err_t err;

    kvdb_make(lcl_ti);
    for (int i = 0; i < 3; i++) {
        /* The close ingests everything. */
        kvdb = kvdb_open(lcl_ti, true, true, &kvs);
        ASSERT_NE(NULL, kvdb);
        update(lcl_ti, kvs, KEYC, false);
        err = hse_kvdb_close(kvdb);
        ASSERT_EQ(0, hse_err_to_errno(err));
    }

    full_compact = true;
    io_fault_inject(fault_eio);
    kvdb = kvdb_open(lcl_ti, true, true, &kvs);
    ASSERT_NE(NULL, kvdb);
    compact(lcl_ti, kvdb, 3);
    ASSERT_GT(io_fault_submissions(), 0);
    hse_kvdb_close(kvdb);

    for (int i = 0; i < 2; i++) {
        io_fault_inject(NULL);
        kvdb = kvdb_open(lcl_ti, true, true, &kvs);
        ASSERT_NE(NULL, kvdb);
        verify(lcl_ti, kvs);

        /* It succeeds without the error. */
        compact(lcl_ti, kvdb, 30);
        verify(lcl_ti, kvs);
        err = hse_kvdb_close(kvdb);
        ASSERT_EQ(0, hse_err_to_errno(err));
    }

    err = hse_kvdb_drop(mtf_kvdb_home);
    ASSERT_EQ(0, hse_err_to_errno(err));
}

static uint64_t fault_nr;
static atomic_bool fault_hit;

static struct io_fault
fault_eio_once(uint64_t nr)
{
    if (nr != fault_nr)
        return (struct io_fault){ 0 };

    atomic_store(&fault_hit, true);

    return (struct io_fault){ IO_FAULT_RESULT, -EIO };
}

/* Fail each request in turn.  The last one matters most, because no later request can report
 * the error in its place.
 */
MTF_DEFINE_UTEST_PREPOST(io_uring_test, wal_error_each, test_pre, test_post)
{
    struct hse_kvdb *kvdb;
    struct hse_kvs *kvs;
    hse_err_t err;

    for (fault_nr = 0, atomic_store(&fault_hit, true); fault_hit; fault_nr++) {
        ASSERT_LT(fault_nr, 100);

        /* There is nothing to compact in a new KVDB.  Hence, all requests are for the WAL. */
        kvdb_make(lcl_ti);
        kvdb = kvdb_open(lcl_ti, true, true, &kvs);
        ASSERT_NE(NULL, kvdb);

        atomic_store(&fault_hit, false);
        io_fault_inject(fault_eio_once);
        for (int i = 0; i < 40; i++) {
            err = hse_kvs_put(kvs, 0, NULL, &i, sizeof(i), pattern, VLEN_MAX);
            if (!fault_hit)
                ASSERT_EQ(0, hse_err_to_errno(err));
        }
        err = hse_kvdb_sync(kvdb, 0);
        ASSERT_EQ(fault_hit, hse_err_to_errno(err) != 0);

        io_fault_inject(NULL);
        hse_kvdb_close(kvdb);
        err = hse_kvdb_drop(mtf_kvdb_home);
        ASSERT_EQ(0, hse_err_to_errno(err));
    }
    ASSERT_GT(fault_nr, 3);
}

MTF_DEFINE_UTEST_PREPOST(io_uring_test, compaction_error_each, test_pre, test_post)
{
    struct hse_kvdb *kvdb;
    struct hse_kvs *kvs;
    hse_err_t err;

    for (fault_nr = 0, atomic_store(&fault_hit, true); fault_hit; fault_nr++) {
        ASSERT_LT(fault_nr, 200);

        /* A retried read can succeed and consume both inputs. Give each
         * fault position the same two ingests, even after a successful merge.
         */
        memset(genv, 0, sizeof(genv));
        gen = 0;
        kvdb_make(lcl_ti);
        for (int i = 0; i < 2; i++) {
            kvdb = kvdb_open(lcl_ti, true, true, &kvs);
            ASSERT_NE(NULL, kvdb);
            update(lcl_ti, kvs, KEYC / 20, false);
            err = hse_kvdb_close(kvdb);
            ASSERT_EQ(0, hse_err_to_errno(err));
        }

        /* The compaction can start before the open returns. */
        full_compact = true;
        atomic_store(&fault_hit, false);
        io_fault_inject(fault_eio_once);
        kvdb = kvdb_open(lcl_ti, true, true, &kvs);
        ASSERT_NE(NULL, kvdb);
        compact(lcl_ti, kvdb, 1);
        hse_kvdb_close(kvdb);
        io_fault_inject(NULL);

        full_compact = false;
        kvdb = kvdb_open(lcl_ti, true, true, &kvs);
        ASSERT_NE(NULL, kvdb);
        verify(lcl_ti, kvs);
        err = hse_kvdb_close(kvdb);
        ASSERT_EQ(0, hse_err_to_errno(err));
        err = hse_kvdb_drop(mtf_kvdb_home);
        ASSERT_EQ(0, hse_err_to_errno(err));
    }
    ASSERT_GT(fault_nr, 10);
}

/* The WAL writes zeroes ahead of the records on another thread, one mebibyte at a time. */
static bool
is_zero_ahead(const struct iovec *iov, int iovc)
{
    const char *buf = iov->iov_base;

    return iovc == 1 && iov->iov_len == 1 << 20 && !buf[0] && !memcmp(buf, buf + 1, 4095);
}

static atomic_int zeroc;

static int
slow_zeroes(const struct iovec *iov, int iovc)
{
    if (is_zero_ahead(iov, iovc))
        usleep(mix(atomic_fetch_add(&zeroc, 1)) % 20000);

    return 0;
}

static int
fail_zeroes(const struct iovec *iov, int iovc)
{
    return is_zero_ahead(iov, iovc) ? EIO : 0;
}

static int
fail_records(const struct iovec *iov, int iovc)
{
    return is_zero_ahead(iov, iovc) ? 0 : EIO;
}

#define ZTHREADS 4
#define ZSYNCS   900                  /* enough for the WAL to switch to new files a few times */
#define KEYC_ENV "IO_URING_TEST_KEYC" /* number of keys of each thread */

struct zero_worker {
    pthread_t tid;
    struct hse_kvdb *kvdb;
    struct hse_kvs *kvs;
    int idx;
    int keyc;
    hse_err_t err;
};

/* Many small syncs make the WAL write zeroes ahead, and then a large one catches up with them. */
static void *
zero_worker(void *arg)
{
    struct zero_worker *w = arg;
    uint64_t *buf = malloc(VLEN_MAX);

    for (int i = 0; i < ZSYNCS && !w->err; i++) {
        const int c = mix(i * ZTHREADS + w->idx) % 25 ? 1 : 12;

        for (int j = 0; j < c && !w->err; j++) {
            const uint32_t k = w->keyc * ZTHREADS + w->idx;

            memcpy(buf, pattern + 4 + k % 1000 * 8, VLEN_MAX);
            buf[0] = k;
            w->err = hse_kvs_put(
                w->kvs, 0, NULL, &k, sizeof(k), buf, c > 1 ? VLEN_MAX : 1000 + k % 3000);
            w->keyc += !w->err;
        }
        if (!w->err)
            w->err = hse_kvdb_sync(w->kvdb, 0);
    }
    free(buf);

    return NULL;
}

/* Open the KVDB in a new process, like the restart after a crash, and verify the keys of each
 * thread there.
 */
static void
restart_verify(
    struct mtf_test_info *lcl_ti,
    const char *home,
    int keyc0,
    int keyc1,
    int keyc2,
    int keyc3)
{
    char self[PATH_MAX] = "", cmd[3 * PATH_MAX];

    ASSERT_GT(readlink("/proc/self/exe", self, sizeof(self) - 1), 0);
    snprintf(
        cmd, sizeof(cmd), "%s=%d,%d,%d,%d '%s' -C '%s' -1 replay", KEYC_ENV, keyc0, keyc1, keyc2,
        keyc3, self, home);
    ASSERT_EQ(0, system(cmd));
}

static void
zero_ahead(struct mtf_test_info *lcl_ti, int (*fn)(const struct iovec *iov, int iovc))
{
    struct zero_worker workerv[ZTHREADS] = {};
    char copy[PATH_MAX + 16], cmd[5 * PATH_MAX];
    struct hse_kvdb *kvdb;
    struct hse_kvs *kvs;
    hse_err_t err;

    kvdb_make(lcl_ti);
    kvdb = kvdb_open(lcl_ti, true, true, &kvs);
    ASSERT_NE(NULL, kvdb);

    io_fault_pwritev(fn);
    for (int i = 0; i < ZTHREADS; i++) {
        workerv[i].kvdb = kvdb;
        workerv[i].kvs = kvs;
        workerv[i].idx = i;
        ASSERT_EQ(0, pthread_create(&workerv[i].tid, NULL, zero_worker, &workerv[i]));
    }
    for (int i = 0; i < ZTHREADS; i++) {
        pthread_join(workerv[i].tid, NULL);
        ASSERT_EQ(0, hse_err_to_errno(workerv[i].err));
    }

    /* All is in the WAL.  Copy it as a crash would leave it. */
    snprintf(copy, sizeof(copy), "%s-copy", mtf_kvdb_home);
    snprintf(
        cmd, sizeof(cmd), "rm -rf '%s' && cp -R --sparse=always '%s' '%s' && rm -f '%s/kvdb.pid'",
        copy, mtf_kvdb_home, copy, copy);
    ASSERT_EQ(0, system(cmd));

    /* The close completes the files while zeroes may still be written. */
    err = fxt_kvdb_teardown(mtf_kvdb_home, kvdb);
    ASSERT_EQ(0, hse_err_to_errno(err));
    io_fault_pwritev(NULL);

    restart_verify(
        lcl_ti, copy, workerv[0].keyc, workerv[1].keyc, workerv[2].keyc, workerv[3].keyc);
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", copy);
    ASSERT_EQ(0, system(cmd));
}

/* This is the new process of restart_verify(). */
MTF_DEFINE_UTEST_PREPOST(io_uring_test, replay, test_pre, test_post)
{
    const char *env = getenv(KEYC_ENV);
    struct hse_kvdb *kvdb;
    struct hse_kvs *kvs;
    int keycv[ZTHREADS];
    hse_err_t err;

    if (!env)
        return;

    ASSERT_EQ(4, sscanf(env, "%d,%d,%d,%d", &keycv[0], &keycv[1], &keycv[2], &keycv[3]));
    kvdb = kvdb_open(lcl_ti, true, true, &kvs);
    ASSERT_NE(NULL, kvdb);

    for (int i = 0; i < ZTHREADS; i++) {
        ASSERT_GT(keycv[i], 0);

        for (int n = 0; n < keycv[i]; n++) {
            const uint32_t k = n * ZTHREADS + i;
            size_t len;
            bool found;

            err = hse_kvs_get(kvs, 0, NULL, &k, sizeof(k), &found, valbuf, VLEN_MAX, &len);
            ASSERT_EQ(0, hse_err_to_errno(err));
            ASSERT_TRUE(found);
            ASSERT_TRUE(len == VLEN_MAX || len == 1000 + k % 3000);
            ASSERT_EQ(k, valbuf[0]);
            ASSERT_EQ(0, memcmp(valbuf + 1, pattern + 5 + k % 1000 * 8, len - 8));
        }
    }

    err = hse_kvdb_close(kvdb);
    ASSERT_EQ(0, hse_err_to_errno(err));
}

/* The zeroes must never overwrite records, no matter how late they are written. */
MTF_DEFINE_UTEST_PREPOST(io_uring_test, zeroes_slow, test_pre, test_post)
{
    atomic_store(&zeroc, 0);
    zero_ahead(lcl_ti, slow_zeroes);
    ASSERT_GT(zeroc, 10);
}

/* The zeroes are not essential. */
MTF_DEFINE_UTEST_PREPOST(io_uring_test, zeroes_fail, test_pre, test_post)
{
    zero_ahead(lcl_ti, fail_zeroes);
}

static atomic_int initc;

static int
init_fails_often(unsigned int flags)
{
    return mix(atomic_fetch_add(&initc, 1)) % 3 ? ENOMEM : 0;
}

/* Without a ring, the same code must do synchronous I/O. */
MTF_DEFINE_UTEST_PREPOST(io_uring_test, ring_errors, test_pre, test_post)
{
    struct hse_kvdb *kvdb;
    struct hse_kvs *kvs;
    hse_err_t err;

    kvdb_make(lcl_ti);
    full_compact = true;
    atomic_store(&initc, 0);

    for (int round = 0; round < 8; round++) {
        /* Let the check at the open succeed. */
        io_fault_queue_init(NULL);
        kvdb = kvdb_open(lcl_ti, true, round % 2, &kvs);
        ASSERT_NE(NULL, kvdb);
        io_fault_queue_init(init_fails_often);

        verify(lcl_ti, kvs);
        for (int i = 0; i < 3; i++) {
            update(lcl_ti, kvs, KEYC / 6, false);
            err = hse_kvdb_sync(kvdb, 0);
            ASSERT_EQ(0, hse_err_to_errno(err));
        }
        compact(lcl_ti, kvdb, 30);
        verify(lcl_ti, kvs);

        err = hse_kvdb_close(kvdb);
        ASSERT_EQ(0, hse_err_to_errno(err));
    }
    ASSERT_GT(initc, 30);
    io_fault_queue_init(NULL);

    kvdb = kvdb_open(lcl_ti, false, true, &kvs);
    ASSERT_NE(NULL, kvdb);
    verify(lcl_ti, kvs);
    err = fxt_kvdb_teardown(mtf_kvdb_home, kvdb);
    ASSERT_EQ(0, hse_err_to_errno(err));
}

static atomic_int fsyncc;

/* HSE does this for a directory in which it has created a file. */
static int
dir_sync_fails(int fd)
{
    struct stat st;

    if (fstat(fd, &st) == -1 || !S_ISDIR(st.st_mode))
        return 0;

    atomic_fetch_add(&fsyncc, 1);

    return EIO;
}

struct sync_worker {
    pthread_t tid;
    struct hse_kvdb *kvdb;
    struct hse_kvs *kvs;
    int idx;
    int keyc; /* keys that were synced */
    int err;
};

static void *
sync_worker(void *arg)
{
    struct sync_worker *w = arg;
    uint64_t *buf = malloc(VLEN_MAX);

    while (!w->err && w->keyc < 100000) {
        const uint32_t k = w->keyc * ZTHREADS + w->idx;
        hse_err_t err;

        memcpy(buf, pattern + 4 + k % 1000 * 8, VLEN_MAX);
        buf[0] = k;
        err = hse_kvs_put(w->kvs, 0, NULL, &k, sizeof(k), buf, VLEN_MAX);
        if (!err)
            err = hse_kvdb_sync(w->kvdb, 0);
        w->err = hse_err_to_errno(err);
        w->keyc += !w->err;
    }
    free(buf);

    return NULL;
}

/* The WAL cannot create its next file.  All threads that wait for a sync must get an error, and
 * what was synced before must remain.
 */
MTF_DEFINE_UTEST_PREPOST(io_uring_test, wal_file_error, test_pre, test_post)
{
    struct sync_worker workerv[ZTHREADS] = {};
    struct hse_kvdb *kvdb;
    struct hse_kvs *kvs;
    hse_err_t err;

    kvdb_make(lcl_ti);
    kvdb = kvdb_open(lcl_ti, true, true, &kvs);
    ASSERT_NE(NULL, kvdb);

    for (int i = 0; i < ZTHREADS; i++) {
        workerv[i].kvdb = kvdb;
        workerv[i].kvs = kvs;
        workerv[i].idx = i;
        ASSERT_EQ(0, pthread_create(&workerv[i].tid, NULL, sync_worker, &workerv[i]));
    }
    usleep(500000);
    atomic_store(&fsyncc, 0);
    io_fault_fsync(dir_sync_fails);
    for (int i = 0; i < ZTHREADS; i++) {
        struct timespec ts;

        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += 60;
        ASSERT_EQ(0, pthread_timedjoin_np(workerv[i].tid, NULL, &ts));
        ASSERT_NE(0, workerv[i].err);
        ASSERT_GT(workerv[i].keyc, 0);
    }
    ASSERT_GT(fsyncc, 0);
    io_fault_fsync(NULL);
    hse_kvdb_close(kvdb);

    restart_verify(
        lcl_ti, mtf_kvdb_home, workerv[0].keyc, workerv[1].keyc, workerv[2].keyc, workerv[3].keyc);
    err = hse_kvdb_drop(mtf_kvdb_home);
    ASSERT_EQ(0, hse_err_to_errno(err));
}

/* A small sync writes synchronously.  See wal_error for the asynchronous writes. */
MTF_DEFINE_UTEST_PREPOST(io_uring_test, wal_error_small, test_pre, test_post)
{
    struct hse_kvdb *kvdb;
    struct hse_kvs *kvs;
    hse_err_t err;

    kvdb_make(lcl_ti);
    kvdb = kvdb_open(lcl_ti, true, true, &kvs);
    ASSERT_NE(NULL, kvdb);

    err = hse_kvs_put(kvs, 0, NULL, "a", 1, "1", 1);
    ASSERT_EQ(0, hse_err_to_errno(err));
    err = hse_kvdb_sync(kvdb, 0);
    ASSERT_EQ(0, hse_err_to_errno(err));

    io_fault_pwritev(fail_records);
    hse_kvs_put(kvs, 0, NULL, "b", 1, "2", 1);
    err = hse_kvdb_sync(kvdb, 0);
    ASSERT_NE(0, hse_err_to_errno(err));

    io_fault_pwritev(NULL);
    err = hse_kvdb_sync(kvdb, 0);
    ASSERT_NE(0, hse_err_to_errno(err));

    hse_kvdb_close(kvdb);
    err = hse_kvdb_drop(mtf_kvdb_home);
    ASSERT_EQ(0, hse_err_to_errno(err));
}

/* The threads of the application do the I/O of hse_kvdb_sync().  If any of it were still in
 * progress afterwards, then its completion would interrupt unrelated system calls.
 */
MTF_DEFINE_UTEST_PREPOST(io_uring_test, no_interruptions, test_pre, test_post)
{
    const int ep = epoll_create1(0);
    struct hse_kvdb *kvdb;
    struct epoll_event ev;
    struct hse_kvs *kvs;
    hse_err_t err;
    int rc;

    kvdb_make(lcl_ti);
    kvdb = kvdb_open(lcl_ti, true, true, &kvs);
    ASSERT_NE(NULL, kvdb);

    for (int i = 0; i < 3000; i++) {
        /* One sync in a hundred is large enough for asynchronous writes. */
        for (int j = 0; j < (i % 100 ? 1 : 20); j++) {
            err = hse_kvs_put(kvs, 0, NULL, &i, sizeof(i), pattern, i % 100 ? 8000 : VLEN_MAX);
            ASSERT_EQ(0, hse_err_to_errno(err));
        }
        err = hse_kvdb_sync(kvdb, 0);
        ASSERT_EQ(0, hse_err_to_errno(err));
        ASSERT_EQ(0, io_fault_inflight());

        rc = epoll_wait(ep, &ev, 1, 1);
        ASSERT_EQ(0, rc);
    }
    close(ep);

    err = fxt_kvdb_teardown(mtf_kvdb_home, kvdb);
    ASSERT_EQ(0, hse_err_to_errno(err));
}

MTF_END_UTEST_COLLECTION(io_uring_test)
