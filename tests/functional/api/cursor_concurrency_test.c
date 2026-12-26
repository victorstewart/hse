/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2026 The HSE authors
 */

/* Scans while others change the data, and while it moves from c0 to cN and gets compacted.
 *
 * There is a fixed number of tokens.  Each one is the value of exactly one key, and moves from one
 * key to another in a transaction that deletes the old key and puts the new one.  Thus a cursor
 * that returns a deleted key, misses a key, or mixes two views, does not find each token exactly
 * once.  In addition, a scan has to find what its thread has committed before, and within a
 * transaction a cursor and the lookups have to agree about each key.
 */

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <hse/experimental.h>
#include <hse/hse.h>

#include <hse/error/merr.h>
#include <hse/logging/logging.h>
#include <hse/util/arch.h>
#include <hse/util/base.h>
#include <hse/util/time.h>

#include <hse/test/fixtures/kvdb.h>
#include <hse/test/fixtures/kvs.h>
#include <hse/test/mtf/framework.h>

#define PFXLEN  4
#define GROUPC  16
#define GROUPSZ 24 /* keys per group */
#define KEYC    (GROUPC * GROUPSZ)
#define TOKENC  120
#define ALL     -1

#define WRITERS  2
#define READERS  2
#define TEST_SEC 15

static struct hse_kvdb *kvdb;
static struct hse_kvs *kvs;
static atomic_bool stop;
static atomic_ulong movec, scanc, flushc, compactc, badc;

struct token {
    uint32_t id;
    uint32_t pad[7]; /* 32 bytes, so that some of the values have to be read from a vblock */
};

/* A thread that moves the tokens [first, first + cnt). */
struct mover {
    pthread_t tid;
    unsigned int seed;
    int first, cnt;
    int keyv[TOKENC]; /* the key of each token */
};

static struct mover writerv[WRITERS];

static size_t
key_make(char *key, int i)
{
    return sprintf(key, "%04d.%04d", i / GROUPSZ, i % GROUPSZ);
}

static bool
key_parse(const void *key, size_t klen, int *i)
{
    char buf[16], expect[32];
    int group, pos;

    if (klen >= sizeof(buf))
        return false;
    memcpy(buf, key, klen);
    buf[klen] = 0;

    if (sscanf(buf, "%d.%d", &group, &pos) != 2)
        return false;
    *i = group * GROUPSZ + pos;

    return *i >= 0 && *i < KEYC && key_make(expect, *i) == klen && !memcmp(expect, buf, klen);
}

/* The keys of each writer are its own, otherwise most of the transactions would conflict. */
static int
key_choose(struct mover *m)
{
    const int parts = TOKENC / m->cnt;

    return (rand_r(&m->seed) % (KEYC / parts)) * parts + m->first / m->cnt;
}

/* Move some tokens of @m within @txn.  @keyv is updated even if the transaction fails later on. */
static hse_err_t
move(struct mover *m, struct hse_kvdb_txn *txn, int *keyv, bool *occupied, int cnt)
{
    while (cnt-- > 0) {
        const int t = m->first + rand_r(&m->seed) % m->cnt;
        struct token token = { .id = t };
        const int to = key_choose(m);
        char key[32];
        hse_err_t err;

        if (occupied[to])
            continue;

        err = hse_kvs_delete(kvs, 0, txn, key, key_make(key, keyv[t]));
        if (!err)
            err = hse_kvs_put(kvs, 0, txn, key, key_make(key, to), &token, sizeof(token));
        if (err)
            return err;

        occupied[keyv[t]] = false;
        occupied[to] = true;
        keyv[t] = to;
    }

    return 0;
}

static void
report(const char *fmt, int a, int b, hse_err_t err)
{
    char buf[128];

    /* Do not flood the log if everything fails. */
    if (atomic_fetch_add(&badc, 1) < 10) {
        snprintf(buf, sizeof(buf), fmt, a, b);
        log_errx("%s", err, buf);
    }
}

/* Scan, and check that each token is there once, or no more than once if only one group is
 * scanned.  The tokens of @m, if given, must be where it has put them.
 */
static void
scan(struct hse_kvdb_txn *txn, unsigned int *seed, const struct mover *m)
{
    const int group = rand_r(seed) % 3 ? ALL : (int)(rand_r(seed) % GROUPC);
    const bool reverse = rand_r(seed) % 2;
    int where[TOKENC], at[KEYC], last = -1, tokens = 0, first = 0, end = KEYC;
    struct hse_kvs_cursor *cursor;
    char pfx[32];
    hse_err_t err;

    memset(where, -1, sizeof(where));
    memset(at, -1, sizeof(at));

    if (group != ALL) {
        first = group * GROUPSZ;
        end = first + GROUPSZ;
        key_make(pfx, first);
    }

    err = hse_kvs_cursor_create(
        kvs, reverse ? HSE_CURSOR_CREATE_REV : 0, txn, group == ALL ? NULL : pfx,
        group == ALL ? 0 : PFXLEN, &cursor);
    if (err) {
        report("cannot create a cursor for group %d, reverse %d", group, reverse, err);
        return;
    }

    /* A part of the scans starts somewhere else first. */
    if (rand_r(seed) % 4 == 0) {
        const void *found;
        size_t flen;
        char key[32];

        err = hse_kvs_cursor_seek(
            cursor, 0, key, key_make(key, first + rand_r(seed) % (end - first)), &found, &flen);
        if (!err)
            err = hse_kvs_cursor_seek(
                cursor, 0, key, key_make(key, reverse ? end - 1 : first), &found, &flen);
    }

    while (!err) {
        const void *key, *val;
        struct token token;
        size_t klen, vlen;
        bool eof;
        int i;

        err = hse_kvs_cursor_read(cursor, 0, &key, &klen, &val, &vlen, &eof);
        if (err || eof)
            break;

        if (!key_parse(key, klen, &i) || i < first || i >= end || vlen != sizeof(token)) {
            report("strange key or value, len %d %d", klen, vlen, 0);
            break;
        }
        memcpy(&token, val, sizeof(token));

        if (token.id >= TOKENC) {
            report("strange token %d at key %d", token.id, i, 0);
            break;
        }
        if (last >= 0 && (reverse ? i >= last : i <= last))
            report("key %d comes after key %d", i, last, 0);
        if (where[token.id] >= 0)
            report("the same token is at key %d and at key %d", where[token.id], i, 0);

        last = i;
        where[token.id] = i;
        at[i] = token.id;
        tokens++;
    }
    if (err)
        report("cannot scan group %d, reverse %d", group, reverse, err);

    if (group == ALL && tokens != TOKENC)
        report("found %d tokens, reverse %d", tokens, reverse, 0);

    err = hse_kvs_cursor_destroy(cursor);
    if (err)
        report("cannot destroy a cursor of group %d, reverse %d", group, reverse, err);

    for (int t = 0; m && t < m->cnt; t++) {
        const int key = m->keyv[m->first + t], found = where[m->first + t];

        if (found != (key >= first && key < end ? key : -1))
            report("a token that was put at key %d is at key %d", key, found, 0);
    }

    /* Without a transaction, a lookup has a later view than the cursor. */
    for (int i = first; txn && i < end; i++) {
        struct token token = { 0 };
        char key[32];
        bool found;
        size_t len;

        err = hse_kvs_get(kvs, 0, txn, key, key_make(key, i), &found, &token, sizeof(token), &len);
        if (err || found != (at[i] >= 0) || (found && token.id != at[i]))
            report("the cursor has token %d at key %d, unlike the lookup", at[i], i, err);
    }

    atomic_fetch_add(&scanc, 1);
}

static void *
writer_main(void *arg)
{
    struct mover *m = arg;
    struct hse_kvdb_txn *txn = hse_kvdb_txn_alloc(kvdb);

    while (!atomic_load(&stop)) {
        const bool commit = rand_r(&m->seed) % 8;
        const int cnt = 1 + rand_r(&m->seed) % 6;
        int keyv[TOKENC];
        bool occupied[KEYC] = { 0 };
        hse_err_t err;

        memcpy(keyv, m->keyv, sizeof(keyv));
        for (int t = m->first; t < m->first + m->cnt; t++)
            occupied[keyv[t]] = true;

        err = hse_kvdb_txn_begin(kvdb, txn);
        if (!err)
            err = move(m, txn, keyv, occupied, cnt);

        if (!err && commit) {
            err = hse_kvdb_txn_commit(kvdb, txn);
            if (!err) {
                memcpy(m->keyv, keyv, sizeof(keyv));
                atomic_fetch_add(&movec, cnt);

                /* Whoever comes after the commit has to see it. */
                if (rand_r(&m->seed) % 8 == 0)
                    scan(NULL, &m->seed, m);
            }
        } else {
            hse_kvdb_txn_abort(kvdb, txn);
        }

        /* The readers move tokens as well, but do not commit. */
        if (err && hse_err_to_errno(err) != ECANCELED)
            report("writer %d cannot move %d tokens", m - writerv, cnt, err);

        usleep(rand_r(&m->seed) % 200);
    }

    hse_kvdb_txn_free(kvdb, txn);

    return NULL;
}

/* Find out where the tokens are in the view of a transaction. */
static void
locate(struct hse_kvdb_txn *txn, struct mover *m, int *keyv, bool *occupied)
{
    memset(occupied, 0, KEYC * sizeof(*occupied));

    for (int i = 0; i < KEYC; i++) {
        struct token token = { 0 };
        char key[32];
        bool found;
        size_t len;
        hse_err_t err;

        err = hse_kvs_get(kvs, 0, txn, key, key_make(key, i), &found, &token, sizeof(token), &len);
        if (err || (found && token.id >= TOKENC)) {
            report("cannot look up key %d, token %d", i, token.id, err);
        } else if (found) {
            occupied[i] = true;
            keyv[token.id] = i;
        }
    }
}

static void *
reader_main(void *arg)
{
    struct hse_kvdb_txn *txn = hse_kvdb_txn_alloc(kvdb);
    unsigned int seed = 100 + (uintptr_t)arg;

    while (!atomic_load(&stop)) {
        struct mover m = { .seed = rand_r(&seed), .cnt = TOKENC / WRITERS };
        bool occupied[KEYC];
        int keyv[TOKENC];
        hse_err_t err;

        scan(NULL, &seed, NULL);

        err = hse_kvdb_txn_begin(kvdb, txn);
        if (err) {
            report("reader %d cannot begin, %d", (uintptr_t)arg, 0, err);
            break;
        }
        scan(txn, &seed, NULL);

        /* Each scan must include the transaction's own changes up to then. */
        m.first = (rand_r(&seed) % WRITERS) * m.cnt;
        locate(txn, &m, keyv, occupied);
        for (int i = 0; i < 3; i++) {
            if (move(&m, txn, keyv, occupied, 1 + rand_r(&seed) % 4))
                break; /* a conflict with a writer */
            scan(txn, &seed, NULL);
            if (rand_r(&seed) % 4 == 0)
                usleep(rand_r(&seed) % 20000);
        }

        hse_kvdb_txn_abort(kvdb, txn);
    }

    hse_kvdb_txn_free(kvdb, txn);

    return NULL;
}

static int
test_pre(struct mtf_test_info *info)
{
    /* A sync moves the data to cN, because there is no WAL. */
    const char *kvdb_paramv[] = { "durability.enabled=false" };
    const char *cparamv[] = { "prefix.length=4" };
    const char *rparamv[] = { "transactions.enabled=true" };
    struct hse_kvdb_txn *txn;
    bool occupied[KEYC] = { 0 };
    hse_err_t err;

    err = fxt_kvdb_setup(mtf_kvdb_home, NELEM(kvdb_paramv), kvdb_paramv, 0, NULL, &kvdb);
    if (!err)
        err = fxt_kvs_setup(kvdb, "kvs", NELEM(rparamv), rparamv, NELEM(cparamv), cparamv, &kvs);
    if (err)
        return hse_err_to_errno(err);

    txn = hse_kvdb_txn_alloc(kvdb);
    err = hse_kvdb_txn_begin(kvdb, txn);

    for (int w = 0; w < WRITERS; w++) {
        struct mover *m = writerv + w;

        m->seed = 1 + w;
        m->cnt = TOKENC / WRITERS;
        m->first = w * m->cnt;

        for (int t = m->first; t < m->first + m->cnt && !err; t++) {
            struct token token = { .id = t };
            char key[32];

            do
                m->keyv[t] = key_choose(m);
            while (occupied[m->keyv[t]]);
            occupied[m->keyv[t]] = true;

            err = hse_kvs_put(kvs, 0, txn, key, key_make(key, m->keyv[t]), &token, sizeof(token));
        }
    }

    if (!err)
        err = hse_kvdb_txn_commit(kvdb, txn);
    hse_kvdb_txn_free(kvdb, txn);

    return hse_err_to_errno(err);
}

static int
test_post(struct mtf_test_info *info)
{
    return hse_err_to_errno(fxt_kvdb_teardown(mtf_kvdb_home, kvdb));
}

MTF_BEGIN_UTEST_COLLECTION(cursor_concurrency_test)

MTF_DEFINE_UTEST_PREPOST(cursor_concurrency_test, moves, test_pre, test_post)
{
    const uint64_t start = get_time_ns();
    pthread_t readerv[READERS];
    unsigned int seed = 1;

    for (int i = 0; i < WRITERS; i++)
        ASSERT_EQ(0, pthread_create(&writerv[i].tid, NULL, writer_main, writerv + i));
    for (uintptr_t i = 0; i < READERS; i++)
        ASSERT_EQ(0, pthread_create(readerv + i, NULL, reader_main, (void *)i));

    while (get_time_ns() - start < TEST_SEC * NSEC_PER_SEC && atomic_load(&badc) == 0) {
        struct hse_kvdb_compact_status status;

        usleep(rand_r(&seed) % 40000);
        EXPECT_EQ(0, hse_err_to_errno(hse_kvdb_sync(kvdb, 0)));
        atomic_fetch_add(&flushc, 1);

        EXPECT_EQ(0, hse_err_to_errno(hse_kvdb_compact_status_get(kvdb, &status)));
        if (!status.kvcs_active && rand_r(&seed) % 16 == 0) {
            EXPECT_EQ(0, hse_err_to_errno(hse_kvdb_compact(kvdb, HSE_KVDB_COMPACT_FULL)));
            atomic_fetch_add(&compactc, 1);
        }
    }

    atomic_store(&stop, true);
    for (int i = 0; i < WRITERS; i++)
        pthread_join(writerv[i].tid, NULL);
    for (int i = 0; i < READERS; i++)
        pthread_join(readerv[i], NULL);

    log_info(
        "%lu moves, %lu scans, %lu ingests, %lu compactions", atomic_load(&movec),
        atomic_load(&scanc), atomic_load(&flushc), atomic_load(&compactc));

    ASSERT_EQ(0, atomic_load(&badc));

    /* Otherwise the test did not test much. */
    ASSERT_GT(atomic_load(&movec), 1000);
    ASSERT_GT(atomic_load(&scanc), 1000);
    ASSERT_GT(atomic_load(&flushc), 50);
    ASSERT_GT(atomic_load(&compactc), 0);
}

MTF_END_UTEST_COLLECTION(cursor_concurrency_test)
