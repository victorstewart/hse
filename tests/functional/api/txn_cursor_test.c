/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2026 The HSE authors
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <hse/hse.h>

#include <hse/util/base.h>

#include <hse/test/fixtures/kvdb.h>
#include <hse/test/fixtures/kvs.h>
#include <hse/test/mtf/framework.h>

/* What the cursors of transactions see */

#define GROUPC  5
#define GROUPSZ 8
#define KEYC    (GROUPC * GROUPSZ)
#define PFXLEN  4
#define ALL     -1

static struct hse_kvdb *kvdb;
static struct hse_kvs *kvs;
static struct hse_kvdb_txn *txn;

/* The value of each key as it is committed, and as the open transaction sees it.  0 means that
 * the key does not exist.
 */
static uint32_t committed[KEYC], current[KEYC];
static uint32_t gen;

static int
collection_pre(struct mtf_test_info *info)
{
    hse_err_t err;

    err = fxt_kvdb_setup(mtf_kvdb_home, 0, NULL, 0, NULL, &kvdb);

    return hse_err_to_errno(err);
}

static int
collection_post(struct mtf_test_info *info)
{
    return hse_err_to_errno(fxt_kvdb_teardown(mtf_kvdb_home, kvdb));
}

static int
kvs_pre(struct mtf_test_info *info)
{
    const char *rparamv[] = { "transactions.enabled=true" };
    const char *cparamv[] = { "prefix.length=4" };
    hse_err_t err;

    memset(committed, 0, sizeof(committed));
    memset(current, 0, sizeof(current));

    err = fxt_kvs_setup(kvdb, "kvs", 1, rparamv, 1, cparamv, &kvs);
    if (err)
        return hse_err_to_errno(err);

    txn = hse_kvdb_txn_alloc(kvdb);

    return txn ? 0 : ENOMEM;
}

static int
kvs_post(struct mtf_test_info *info)
{
    if (txn)
        hse_kvdb_txn_free(kvdb, txn);

    return hse_err_to_errno(fxt_kvs_teardown(kvdb, "kvs", kvs));
}

static size_t
key_make(char *key, int i)
{
    return sprintf(key, "%04d.%04d", i / GROUPSZ, i % GROUPSZ);
}

static hse_err_t
begin(void)
{
    memcpy(current, committed, sizeof(current));

    return hse_kvdb_txn_begin(kvdb, txn);
}

static hse_err_t
commit(void)
{
    memcpy(committed, current, sizeof(current));

    return hse_kvdb_txn_commit(kvdb, txn);
}

static hse_err_t
put(int i)
{
    char key[32];

    current[i] = ++gen;

    return hse_kvs_put(kvs, 0, txn, key, key_make(key, i), &gen, sizeof(gen));
}

static hse_err_t
del(int i)
{
    char key[32];

    current[i] = 0;

    return hse_kvs_delete(kvs, 0, txn, key, key_make(key, i));
}

static hse_err_t
prefix_del(int group)
{
    char key[32];

    key_make(key, group * GROUPSZ);
    memset(current + group * GROUPSZ, 0, GROUPSZ * sizeof(*current));

    return hse_kvs_prefix_delete(kvs, 0, txn, key, PFXLEN);
}

static hse_err_t
cursor_create(struct hse_kvdb_txn *txn, int group, bool reverse, struct hse_kvs_cursor **cursor)
{
    char key[32];

    if (group != ALL)
        key_make(key, group * GROUPSZ);

    return hse_kvs_cursor_create(
        kvs, reverse ? HSE_CURSOR_CREATE_REV : 0, txn, group == ALL ? NULL : key,
        group == ALL ? 0 : PFXLEN, cursor);
}

/* Read up to max keys from the cursor, which should be those that exist from *pos on. Returns the
 * number of differences.
 */
static int
cursor_check(
    struct hse_kvs_cursor *cursor,
    const uint32_t *valv,
    int group,
    bool reverse,
    int max,
    int *pos)
{
    const int first = group == ALL ? 0 : group * GROUPSZ;
    const int last = group == ALL ? KEYC - 1 : first + GROUPSZ - 1;
    const int step = reverse ? -1 : 1;
    int i = pos && *pos >= 0 ? *pos : (reverse ? last : first);

    while (max-- > 0) {
        const void *key, *val;
        size_t klen, vlen;
        char expect[32];
        hse_err_t err;
        bool eof;

        while (i >= first && i <= last && !valv[i])
            i += step;

        err = hse_kvs_cursor_read(cursor, 0, &key, &klen, &val, &vlen, &eof);
        if (err)
            return 1;

        if (i < first || i > last) {
            if (!eof)
                return 1;
            break;
        }

        if (eof || klen != key_make(expect, i) || memcmp(key, expect, klen) ||
            vlen != sizeof(*valv) || memcmp(val, valv + i, vlen))
            return 1;

        i += step;
    }

    if (pos)
        *pos = i;

    return 0;
}

/* Returns the number of scans with a wrong result.  Each one uses its own cursor. */
static int
scan_check(struct hse_kvdb_txn *txn, const uint32_t *valv)
{
    int bad = 0;

    for (int group = ALL; group < GROUPC; group++) {
        for (int reverse = 0; reverse < 2; reverse++) {
            struct hse_kvs_cursor *cursor;

            if (cursor_create(txn, group, reverse, &cursor)) {
                bad++;
                continue;
            }

            bad += cursor_check(cursor, valv, group, reverse, KEYC + 1, NULL);
            bad += !!hse_kvs_cursor_destroy(cursor);
        }
    }

    return bad;
}

MTF_BEGIN_UTEST_COLLECTION_PREPOST(txn_cursor_test, collection_pre, collection_post)

/* Each scan of a transaction must return its uncommitted changes, not just the first one. */
MTF_DEFINE_UTEST_PREPOST(txn_cursor_test, every_scan, kvs_pre, kvs_post)
{
    for (int i = 0; i < 6; i++) {
        ASSERT_EQ(0, begin());
        ASSERT_EQ(0, scan_check(txn, current));

        for (int j = i % 3; j < KEYC; j += 3)
            ASSERT_EQ(0, put(j));
        ASSERT_EQ(0, scan_check(txn, current));

        for (int j = i; j < KEYC; j += 5)
            ASSERT_EQ(0, del(j));
        ASSERT_EQ(0, scan_check(txn, current));
        ASSERT_EQ(0, scan_check(NULL, committed));

        ASSERT_EQ(0, i % 3 == 1 ? hse_kvdb_txn_abort(kvdb, txn) : commit());
        ASSERT_EQ(0, scan_check(NULL, committed));
    }

    /* a prefix delete, which acts as if it came first */
    ASSERT_EQ(0, begin());
    ASSERT_EQ(0, prefix_del(2));
    ASSERT_EQ(0, scan_check(txn, current));
    ASSERT_EQ(0, put(2 * GROUPSZ + 1));
    ASSERT_EQ(0, scan_check(txn, current));
    ASSERT_EQ(0, commit());
    ASSERT_EQ(0, scan_check(NULL, committed));
}

/* Cursors must follow the changes of their transaction, no matter what happens to other ones. */
MTF_DEFINE_UTEST_PREPOST(txn_cursor_test, open_cursors, kvs_pre, kvs_post)
{
    struct hse_kvs_cursor *cursorv[4];
    int posv[4];

    ASSERT_EQ(0, begin());
    for (int i = 0; i < KEYC; i += 2)
        ASSERT_EQ(0, put(i));
    ASSERT_EQ(0, commit());

    ASSERT_EQ(0, begin());
    ASSERT_EQ(0, put(1));

    for (int i = 0; i < 4; i++) {
        posv[i] = -1;
        ASSERT_EQ(0, cursor_create(txn, ALL, i % 2, &cursorv[i]));
        ASSERT_EQ(0, cursor_check(cursorv[i], current, ALL, i % 2, 5, &posv[i]));
    }

    /* The ends of the other ones must not matter. */
    ASSERT_EQ(0, hse_kvs_cursor_destroy(cursorv[0]));
    ASSERT_EQ(0, hse_kvs_cursor_destroy(cursorv[3]));

    /* These are in the part that both of the remaining ones have yet to read. */
    ASSERT_EQ(0, put(KEYC / 2 - 1));
    ASSERT_EQ(0, put(KEYC / 2 + 1));
    ASSERT_EQ(0, del(KEYC / 2));

    ASSERT_EQ(0, cursor_check(cursorv[1], current, ALL, true, KEYC + 1, &posv[1]));
    ASSERT_EQ(0, cursor_check(cursorv[2], current, ALL, false, 3, &posv[2]));
    ASSERT_EQ(0, hse_kvs_cursor_destroy(cursorv[1]));

    ASSERT_EQ(0, put(KEYC / 2 + 3));
    ASSERT_EQ(0, cursor_check(cursorv[2], current, ALL, false, KEYC + 1, &posv[2]));
    ASSERT_EQ(0, hse_kvs_cursor_destroy(cursorv[2]));

    ASSERT_EQ(0, scan_check(txn, current));
    ASSERT_EQ(0, commit());
    ASSERT_EQ(0, scan_check(NULL, committed));
}

/* A cursor that outlives its transaction falls back to the view with which that began, and must
 * have nothing to do with the next transaction that uses the same handle.
 */
MTF_DEFINE_UTEST_PREPOST(txn_cursor_test, next_transaction, kvs_pre, kvs_post)
{
    for (int i = 0; i < 12; i++) {
        struct hse_kvs_cursor *cursor;
        uint32_t view[KEYC];
        int pos = -1;

        ASSERT_EQ(0, begin());
        for (int j = i % 2; j < KEYC; j += 2)
            ASSERT_EQ(0, put(j));
        ASSERT_EQ(0, commit());

        memcpy(view, committed, sizeof(view));

        ASSERT_EQ(0, begin());
        ASSERT_EQ(0, put(KEYC - 1));
        ASSERT_EQ(0, cursor_create(txn, ALL, false, &cursor));

        /* The cursor may or may not have been used, and may or may not get to see the time
         * between the transactions.
         */
        if (i % 3)
            ASSERT_EQ(0, cursor_check(cursor, current, ALL, false, 3, &pos));
        ASSERT_EQ(0, i % 2 ? commit() : hse_kvdb_txn_abort(kvdb, txn));
        if (i % 3 == 2)
            ASSERT_EQ(0, cursor_check(cursor, view, ALL, false, 2, &pos));

        ASSERT_EQ(0, begin());
        for (int j = KEYC / 2; j < KEYC; j++)
            ASSERT_EQ(0, j % 3 ? put(j) : del(j));

        /* Reach what the open transaction has changed, or only after its commit. */
        ASSERT_EQ(0, cursor_check(cursor, view, ALL, false, i < 6 ? KEYC + 1 : 5, &pos));
        ASSERT_EQ(0, scan_check(txn, current));
        ASSERT_EQ(0, commit());
        ASSERT_EQ(0, cursor_check(cursor, view, ALL, false, KEYC + 1, &pos));

        ASSERT_EQ(0, hse_kvs_cursor_destroy(cursor));
        ASSERT_EQ(0, scan_check(NULL, committed));
    }
}

/* The transaction may be gone when its cursor is destroyed. */
MTF_DEFINE_UTEST_PREPOST(txn_cursor_test, free_before_destroy, kvs_pre, kvs_post)
{
    struct hse_kvs_cursor *cursorv[2];

    ASSERT_EQ(0, begin());
    ASSERT_EQ(0, put(0));
    for (int i = 0; i < 2; i++) {
        ASSERT_EQ(0, cursor_create(txn, ALL, false, &cursorv[i]));
        ASSERT_EQ(0, cursor_check(cursorv[i], current, ALL, false, KEYC, NULL));
    }

    ASSERT_EQ(0, hse_kvs_cursor_destroy(cursorv[0]));
    hse_kvdb_txn_free(kvdb, txn);
    txn = NULL;
    ASSERT_EQ(0, hse_kvs_cursor_destroy(cursorv[1]));

    ASSERT_EQ(0, scan_check(NULL, committed));
}

MTF_END_UTEST_COLLECTION(txn_cursor_test)
