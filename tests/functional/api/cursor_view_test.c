/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2026 The HSE authors
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <hse/experimental.h>
#include <hse/hse.h>

#include <hse/util/base.h>

#include <hse/test/fixtures/kvdb.h>
#include <hse/test/fixtures/kvs.h>
#include <hse/test/mtf/framework.h>

/* A cursor returns what there was when it was created, or when its transaction began,
 * wherever later changes have taken the data in the meantime.
 */

#define GROUPC  4
#define GROUPSZ 8
#define KEYC    (GROUPC * GROUPSZ)
#define PFXLEN  4
#define ROUNDS  5
#define ALL     -1

/* What to do with the later changes */
enum { NOTHING, INGEST, COMPACT, WAYS };

static struct hse_kvdb *kvdb;
static struct hse_kvs *kvs;
static struct hse_kvdb_txn *reader, *writer;
static unsigned int seed;

/* The value of each key, by round.  0 means that the key does not exist. */
static uint32_t valv[ROUNDS + 1][KEYC];

static int
setup(const bool txns, const bool maint)
{
    /* The changes get into kvsets by hse_kvdb_sync(), because there is no WAL. */
    const char *kvdb_paramv[] = { "durability.enabled=false" };
    const char *cparamv[] = { "prefix.length=4" };
    const char *rparamv[] = {
        txns ? "transactions.enabled=true" : "transactions.enabled=false",
        maint ? "cn_maint_disable=false" : "cn_maint_disable=true",
    };
    hse_err_t err;

    memset(valv, 0, sizeof(valv));
    seed = 1;
    reader = writer = NULL;

    err = fxt_kvdb_setup(mtf_kvdb_home, NELEM(kvdb_paramv), kvdb_paramv, 0, NULL, &kvdb);
    if (!err)
        err = fxt_kvs_setup(kvdb, "kvs", NELEM(rparamv), rparamv, 1, cparamv, &kvs);
    if (err)
        return hse_err_to_errno(err);

    if (txns) {
        reader = hse_kvdb_txn_alloc(kvdb);
        writer = hse_kvdb_txn_alloc(kvdb);
        if (!reader || !writer)
            return ENOMEM;
    }

    return 0;
}

static int
txn_pre(struct mtf_test_info *info)
{
    return setup(true, true);
}

static int
plain_pre(struct mtf_test_info *info)
{
    return setup(false, true);
}

static int
nomaint_pre(struct mtf_test_info *info)
{
    return setup(false, false);
}

static int
test_post(struct mtf_test_info *info)
{
    if (reader)
        hse_kvdb_txn_free(kvdb, reader);
    if (writer)
        hse_kvdb_txn_free(kvdb, writer);

    return hse_err_to_errno(fxt_kvdb_teardown(mtf_kvdb_home, kvdb));
}

static size_t
key_make(char *key, int i)
{
    return sprintf(key, "%04d.%04d", i / GROUPSZ, i % GROUPSZ);
}

/* Returns false if there is no end to it, too. */
static bool
compact(void)
{
    struct hse_kvdb_compact_status status;

    if (hse_kvdb_compact(kvdb, HSE_KVDB_COMPACT_FULL))
        return false;

    for (int i = 0; i < 20000; i++) {
        usleep(1000);
        if (hse_kvdb_compact_status_get(kvdb, &status))
            return false;
        if (!status.kvcs_active)
            return true;
    }

    fprintf(stderr, "the compaction doesn't end\n");

    return false;
}

/* Put, delete and leave alone keys, then do something with these changes. */
static bool
change(const int round, const int way)
{
    if (writer && hse_kvdb_txn_begin(kvdb, writer))
        return false;

    memcpy(valv[round], valv[round - 1], sizeof(valv[round]));

    for (int i = 0; i < KEYC; i++) {
        const int what = rand_r(&seed) % 4;
        uint32_t val = round * 1000 + i;
        hse_err_t err = 0;
        char key[32];
        size_t klen;

        klen = key_make(key, i);

        if (round == 1 || what < 2) {
            valv[round][i] = val;
            err = hse_kvs_put(kvs, 0, writer, key, klen, &val, sizeof(val));
        } else if (what == 2) {
            valv[round][i] = 0;
            err = hse_kvs_delete(kvs, 0, writer, key, klen);
        }

        if (err)
            return false;
    }

    if (writer && hse_kvdb_txn_commit(kvdb, writer))
        return false;

    if (way != NOTHING && hse_kvdb_sync(kvdb, 0))
        return false;

    return way != COMPACT || compact();
}

/* Read count keys of the round, or all that are left. */
static bool
read_check(
    struct hse_kvs_cursor *cursor,
    const int round,
    const int group,
    const bool reverse,
    int *next,
    int count)
{
    const int first = group == ALL ? 0 : group * GROUPSZ;
    const int last = group == ALL ? KEYC - 1 : first + GROUPSZ - 1;

    for (int *i = next; count-- > 0;) {
        const void *key, *val;
        size_t klen, vlen;
        char want[32];
        bool eof;

        while (*i >= first && *i <= last && !valv[round][*i])
            *i += reverse ? -1 : 1;

        if (hse_kvs_cursor_read(cursor, 0, &key, &klen, &val, &vlen, &eof))
            return false;

        if (eof != (*i < first || *i > last)) {
            fprintf(stderr, "round %d group %d: eof %d instead of key %d\n", round, group, eof, *i);
            return false;
        }

        if (eof)
            return true;

        if (klen != key_make(want, *i) || memcmp(key, want, klen) || vlen != sizeof(uint32_t) ||
            memcmp(val, &valv[round][*i], vlen))
        {
            fprintf(stderr, "round %d group %d: not key %d\n", round, group, *i);
            return false;
        }

        *i += reverse ? -1 : 1;
    }

    return true;
}

static struct hse_kvs_cursor *
cursor_create(const int group, const bool reverse, int *next)
{
    struct hse_kvs_cursor *cursor;
    char prefix[32];

    key_make(prefix, group == ALL ? 0 : group * GROUPSZ);

    if (group == ALL)
        *next = reverse ? KEYC - 1 : 0;
    else
        *next = group * GROUPSZ + (reverse ? GROUPSZ - 1 : 0);

    if (hse_kvs_cursor_create(
            kvs, reverse ? HSE_CURSOR_CREATE_REV : 0, reader, group == ALL ? NULL : prefix,
            group == ALL ? 0 : PFXLEN, &cursor))
        return NULL;

    return cursor;
}

MTF_BEGIN_UTEST_COLLECTION(cursor_view_test);

/* A transaction begins, then all changes, then it scans. */
MTF_DEFINE_UTEST_PREPOST(cursor_view_test, transaction, txn_pre, test_post)
{
    hse_err_t err;

    for (int way = NOTHING; way < WAYS; way++) {
        memset(valv, 0, sizeof(valv));
        ASSERT_TRUE(change(1, way));
        ASSERT_TRUE(change(2, way));

        err = hse_kvdb_txn_begin(kvdb, reader);
        ASSERT_EQ(0, err);

        for (int round = 3; round <= ROUNDS; round++) {
            ASSERT_TRUE(change(round, way));

            for (int group = ALL; group < GROUPC; group++) {
                for (int reverse = 0; reverse < 2; reverse++) {
                    struct hse_kvs_cursor *cursor;
                    int next;

                    cursor = cursor_create(group, reverse, &next);
                    ASSERT_NE(NULL, cursor);
                    ASSERT_TRUE(read_check(cursor, 2, group, reverse, &next, KEYC + 1));

                    err = hse_kvs_cursor_destroy(cursor);
                    ASSERT_EQ(0, err);
                }
            }

            for (int i = 0; i < KEYC; i++) {
                char key[32];
                uint32_t val;
                size_t klen, vlen;
                bool found;

                klen = key_make(key, i);
                err = hse_kvs_get(kvs, 0, reader, key, klen, &found, &val, sizeof(val), &vlen);
                ASSERT_EQ(0, err);
                ASSERT_EQ(valv[2][i] != 0, found);
                if (found)
                    ASSERT_EQ(valv[2][i], val);
            }
        }

        err = hse_kvdb_txn_abort(kvdb, reader);
        ASSERT_EQ(0, err);
    }
}

/* A cursor without a transaction reads a part, then there are changes, then it goes on. */
MTF_DEFINE_UTEST_PREPOST(cursor_view_test, no_transaction, plain_pre, test_post)
{
    for (int way = NOTHING; way < WAYS; way++) {
        for (int group = ALL; group < GROUPC; group++) {
            for (int reverse = 0; reverse < 2; reverse++) {
                for (int count = 0; count < 4; count += 3) {
                    struct hse_kvs_cursor *cursor;
                    hse_err_t err;
                    int next;

                    memset(valv, 0, sizeof(valv));
                    ASSERT_TRUE(change(1, way));
                    ASSERT_TRUE(change(2, way));

                    cursor = cursor_create(group, reverse, &next);
                    ASSERT_NE(NULL, cursor);
                    ASSERT_TRUE(read_check(cursor, 2, group, reverse, &next, count));

                    for (int round = 3; round <= ROUNDS; round++)
                        ASSERT_TRUE(change(round, way));

                    ASSERT_TRUE(read_check(cursor, 2, group, reverse, &next, KEYC + 1));

                    /* From the beginning, once more */
                    next = group == ALL ? 0 : group * GROUPSZ;
                    if (!reverse) {
                        char key[32];

                        err = hse_kvs_cursor_seek(cursor, 0, key, key_make(key, next), NULL, NULL);
                        ASSERT_EQ(0, err);
                        ASSERT_TRUE(read_check(cursor, 2, group, reverse, &next, KEYC + 1));
                    }

                    err = hse_kvs_cursor_destroy(cursor);
                    ASSERT_EQ(0, err);
                }
            }
        }
    }
}

/* A transaction changes something and creates a cursor, then the transaction ends, then all changes.
 * From then on the cursor shows what there was before the transaction.
 */
MTF_DEFINE_UTEST_PREPOST(cursor_view_test, ended_transaction, txn_pre, test_post)
{
    for (int way = NOTHING; way < WAYS; way++) {
        for (int commit = 0; commit < 2; commit++) {
            for (int reverse = 0; reverse < 2; reverse++) {
                struct hse_kvs_cursor *cursor;
                const void *key, *val;
                size_t klen, vlen;
                hse_err_t err;
                int next;
                bool eof;

                memset(valv, 0, sizeof(valv));
                ASSERT_TRUE(change(1, way));
                ASSERT_TRUE(change(2, way));

                err = hse_kvdb_txn_begin(kvdb, reader);
                ASSERT_EQ(0, err);
                for (int i = 0; i < KEYC; i++) {
                    char kbuf[32];

                    err = hse_kvs_put(kvs, 0, reader, kbuf, key_make(kbuf, i), "changed", 7);
                    ASSERT_EQ(0, err);
                }

                cursor = cursor_create(ALL, reverse, &next);
                ASSERT_NE(NULL, cursor);
                for (int i = 0; i < 3; i++) {
                    err = hse_kvs_cursor_read(cursor, 0, &key, &klen, &val, &vlen, &eof);
                    ASSERT_EQ(0, err);
                    ASSERT_FALSE(eof);
                    ASSERT_EQ(7, vlen);
                    next += reverse ? -1 : 1;
                }

                err = commit ? hse_kvdb_txn_commit(kvdb, reader) : hse_kvdb_txn_abort(kvdb, reader);
                ASSERT_EQ(0, err);

                for (int round = 3; round <= ROUNDS; round++)
                    ASSERT_TRUE(change(round, way));

                ASSERT_TRUE(read_check(cursor, 2, ALL, reverse, &next, KEYC + 1));

                err = hse_kvs_cursor_destroy(cursor);
                ASSERT_EQ(0, err);
            }
        }
    }
}

/* The last key that a cursor has returned is deleted and put again. */
MTF_DEFINE_UTEST_PREPOST(cursor_view_test, never_back, plain_pre, test_post)
{
    for (int reverse = 0; reverse < 2; reverse++) {
        const char * const first = reverse ? "0002" : "0001",
                           * const last = reverse ? "0001" : "0002";
        struct hse_kvs_cursor *cursor;
        const void *key, *val;
        size_t klen, vlen;
        hse_err_t err;
        bool eof;

        err = hse_kvs_put(kvs, 0, NULL, first, 4, "", 0);
        ASSERT_EQ(0, err);
        err = hse_kvs_put(kvs, 0, NULL, last, 4, "", 0);
        ASSERT_EQ(0, err);

        err =
            hse_kvs_cursor_create(kvs, reverse ? HSE_CURSOR_CREATE_REV : 0, NULL, NULL, 0, &cursor);
        ASSERT_EQ(0, err);

        for (int i = 0; i < 2; i++) {
            err = hse_kvs_cursor_read(cursor, 0, &key, &klen, &val, &vlen, &eof);
            ASSERT_EQ(0, err);
            ASSERT_FALSE(eof);
            ASSERT_EQ(4, klen);
            ASSERT_EQ(0, memcmp(key, i ? last : first, 4));
        }

        for (int i = 0; i < 4; i++) {
            if (i % 2)
                err = hse_kvs_put(kvs, 0, NULL, last, 4, "", 0);
            else
                err = hse_kvs_delete(kvs, 0, NULL, last, 4);
            ASSERT_EQ(0, err);

            err = hse_kvs_cursor_update_view(cursor, 0);
            ASSERT_EQ(0, err);
            err = hse_kvs_cursor_read(cursor, 0, &key, &klen, &val, &vlen, &eof);
            ASSERT_EQ(0, err);
            ASSERT_TRUE(eof);
        }

        err = hse_kvs_cursor_destroy(cursor);
        ASSERT_EQ(0, err);
    }
}

/* As long as an old view is open, a compaction can't drop what was deleted.  That is no reason to
 * try it again and again.  Once the view is closed the space gets free.
 */
MTF_DEFINE_UTEST_PREPOST(cursor_view_test, garbage, plain_pre, test_post)
{
    static char val[4096];

    for (int with_cursor = 0; with_cursor < 2; with_cursor++) {
        struct hse_kvdb_txn * const txn = hse_kvdb_txn_alloc(kvdb);
        struct hse_mclass_info before, after;
        struct hse_kvs_cursor *cursor = NULL;
        hse_err_t err;
        char key[32];

        ASSERT_NE(NULL, txn);

        for (int i = 0; i < 2000; i++) {
            err = hse_kvs_put(kvs, 0, NULL, key, key_make(key, i), val, sizeof(val));
            ASSERT_EQ(0, err);
        }
        err = hse_kvdb_sync(kvdb, 0);
        ASSERT_EQ(0, err);
        ASSERT_TRUE(compact());

        if (with_cursor)
            err = hse_kvs_cursor_create(kvs, 0, NULL, NULL, 0, &cursor);
        else
            err = hse_kvdb_txn_begin(kvdb, txn);
        ASSERT_EQ(0, err);

        for (int i = 0; i < 2000; i++) {
            err = hse_kvs_delete(kvs, 0, NULL, key, key_make(key, i));
            ASSERT_EQ(0, err);
        }
        err = hse_kvdb_sync(kvdb, 0);
        ASSERT_EQ(0, err);
        ASSERT_TRUE(compact());

        err = hse_kvdb_mclass_info_get(kvdb, HSE_MCLASS_CAPACITY, &before);
        ASSERT_EQ(0, err);
        ASSERT_GT(before.mi_used_bytes, 2000 * sizeof(val));

        if (with_cursor)
            err = hse_kvs_cursor_destroy(cursor);
        else
            err = hse_kvdb_txn_abort(kvdb, txn);
        ASSERT_EQ(0, err);

        /* Nobody asks for this compaction. */
        for (int i = 0; i < 300; i++) {
            err = hse_kvdb_mclass_info_get(kvdb, HSE_MCLASS_CAPACITY, &after);
            ASSERT_EQ(0, err);
            if (after.mi_used_bytes + 2000 * sizeof(val) <= before.mi_used_bytes)
                break;
            usleep(100 * 1000);
        }
        printf("used %lu, then %lu\n", (ulong)before.mi_used_bytes, (ulong)after.mi_used_bytes);
        ASSERT_LE(after.mi_used_bytes + 2000 * sizeof(val), before.mi_used_bytes);

        hse_kvdb_txn_free(kvdb, txn);
    }
}

/* A key that is as long as the prefix, put after a prefix delete */
MTF_DEFINE_UTEST_PREPOST(cursor_view_test, key_is_prefix, nomaint_pre, test_post)
{
    for (int before = 0; before < 2; before++) {
        for (int separate = 0; separate < 2; separate++) {
            hse_err_t err;

            if (before) {
                err = hse_kvs_put(kvs, 0, NULL, "0001", 4, "old", 3);
                ASSERT_EQ(0, err);
                err = hse_kvdb_sync(kvdb, 0);
                ASSERT_EQ(0, err);
            }

            err = hse_kvs_prefix_delete(kvs, 0, NULL, "0001", 4);
            ASSERT_EQ(0, err);

            if (separate) {
                err = hse_kvdb_sync(kvdb, 0);
                ASSERT_EQ(0, err);
            }

            err = hse_kvs_put(kvs, 0, NULL, "0001", 4, "new", 3);
            ASSERT_EQ(0, err);
            err = hse_kvs_put(kvs, 0, NULL, "0001.1", 6, "new", 3);
            ASSERT_EQ(0, err);

            for (int sync = 0; sync < 2; sync++) {
                size_t vlen;
                bool found;
                char val[3];

                err = hse_kvs_get(kvs, 0, NULL, "0001", 4, &found, val, sizeof(val), &vlen);
                ASSERT_EQ(0, err);
                ASSERT_TRUE(found);

                for (int reverse = 0; reverse < 2; reverse++) {
                    struct hse_kvs_cursor *cursor;
                    const void *key, *cval;
                    size_t klen, cvlen;
                    int count = 0;
                    bool eof;

                    err = hse_kvs_cursor_create(
                        kvs, reverse ? HSE_CURSOR_CREATE_REV : 0, NULL, "0001", 4, &cursor);
                    ASSERT_EQ(0, err);

                    while (1) {
                        err = hse_kvs_cursor_read(cursor, 0, &key, &klen, &cval, &cvlen, &eof);
                        ASSERT_EQ(0, err);
                        if (eof)
                            break;
                        ASSERT_EQ(3, cvlen);
                        ASSERT_EQ(0, memcmp(cval, "new", 3));
                        count++;
                    }
                    ASSERT_EQ(2, count);

                    err = hse_kvs_cursor_destroy(cursor);
                    ASSERT_EQ(0, err);
                }

                err = hse_kvdb_sync(kvdb, 0);
                ASSERT_EQ(0, err);
            }
        }
    }
}

MTF_END_UTEST_COLLECTION(cursor_view_test)
