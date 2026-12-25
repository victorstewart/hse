/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2026 The HSE authors
 */

#include <errno.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <sys/epoll.h>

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
    pattern = malloc(2 * VLEN_MAX);

    /* Half of it can be compressed. */
    for (size_t i = 0; i < 2 * VLEN_MAX / 8; i++)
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

    kvdb_make(lcl_ti);
    for (int i = 0; i < 2; i++) {
        kvdb = kvdb_open(lcl_ti, true, true, &kvs);
        ASSERT_NE(NULL, kvdb);
        update(lcl_ti, kvs, KEYC / 20, false);
        err = hse_kvdb_close(kvdb);
        ASSERT_EQ(0, hse_err_to_errno(err));
    }

    for (fault_nr = 0, atomic_store(&fault_hit, true); fault_hit; fault_nr++) {
        ASSERT_LT(fault_nr, 200);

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
    }
    ASSERT_GT(fault_nr, 10);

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
