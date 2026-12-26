/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2026 The HSE authors
 */

#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <sys/stat.h>

#include <hse/hse.h>

#include <hse/error/merr.h>
#include <hse/ikvdb/c0_kvset.h>
#include <hse/ikvdb/c0sk.h>
#include <hse/ikvdb/cn.h>
#include <hse/ikvdb/ikvdb.h>
#include <hse/ikvdb/kvs.h>
#include <hse/ikvdb/limits.h>
#include <hse/util/base.h>

#include <hse/test/mtf/framework.h>

#include "cn/cn_tree_internal.h"
#include "cn/kvset.h"
#include "kvdb/kvdb_kvs.h"

/* More than one KVDB in the same process, one after the other */

#define KEYC 50

#define FILLC  50
#define FILLSZ (1ul << 20)

struct db {
    char home[PATH_MAX + 16];
    struct hse_kvdb *kvdb;
    struct hse_kvs *kvs;
    uint32_t valv[KEYC]; /* what each key should contain */
};

static struct db dbv[2];
static uint32_t gen;

static hse_err_t
db_open(struct db *db)
{
    const char *kvdb_paramv[] = { "c0_ingest_width=8" };
    /* db_crash() cannot copy the files while a compaction changes them. */
    const char *kvs_paramv[] = { "cn_maint_disable=true" };
    hse_err_t err;

    err = hse_kvdb_open(db->home, NELEM(kvdb_paramv), kvdb_paramv, &db->kvdb);
    if (err)
        return err;

    return hse_kvdb_kvs_open(db->kvdb, "kvs", NELEM(kvs_paramv), kvs_paramv, &db->kvs);
}

static hse_err_t
db_create(struct db *db, const char *name)
{
    hse_err_t err;

    memset(db, 0, sizeof(*db));

    snprintf(db->home, sizeof(db->home), "%s/%s", mtf_kvdb_home, name);
    if (mkdir(db->home, 0700))
        return merr(errno);

    err = hse_kvdb_create(db->home, 0, NULL);
    if (err)
        return err;

    err = hse_kvdb_open(db->home, 0, NULL, &db->kvdb);
    if (err)
        return err;

    err = hse_kvdb_kvs_create(db->kvdb, "kvs", 0, NULL);
    if (err)
        return err;

    err = hse_kvdb_close(db->kvdb);

    return err ?: db_open(db);
}

static hse_err_t
db_destroy(struct db *db)
{
    hse_err_t err;

    err = hse_kvdb_close(db->kvdb);
    if (err)
        return err;

    err = hse_kvdb_drop(db->home);
    if (!err && rmdir(db->home))
        err = merr(errno);

    return err;
}

/* Close the KVDB, and put back the state that a crash would have left before. */
static hse_err_t
db_crash(struct db *db)
{
    char cmd[4 * PATH_MAX];
    hse_err_t err;

    snprintf(
        cmd, sizeof(cmd), "cp -R --sparse=always '%s' '%s.crash' && rm -f '%s.crash/kvdb.pid'",
        db->home, db->home, db->home);
    if (system(cmd))
        return merr(EIO);

    err = hse_kvdb_close(db->kvdb);
    if (err)
        return err;
    db->kvdb = NULL;

    snprintf(cmd, sizeof(cmd), "rm -rf '%s' && mv '%s.crash' '%s'", db->home, db->home, db->home);

    return system(cmd) ? merr(EIO) : 0;
}

/* Write some of the keys, and optionally wait until they have moved from c0 to cN. */
static hse_err_t
db_write(struct db *db, int nth, bool flush)
{
    struct c0sk *c0sk;

    for (uint32_t i = 0; i < KEYC; i += nth) {
        hse_err_t err;

        err = hse_kvs_put(db->kvs, 0, NULL, &i, sizeof(i), &gen, sizeof(gen));
        if (err)
            return err;

        db->valv[i] = gen++;
    }

    if (!flush)
        return hse_kvdb_sync(db->kvdb, 0);

    ikvdb_get_c0sk((struct ikvdb *)db->kvdb, &c0sk);

    return c0sk_sync(c0sk, HSE_KVDB_SYNC_REFWAIT);
}

/* Write so much that the replay has to provide a larger c0kvms. */
static hse_err_t
db_fill(struct db *db)
{
    hse_err_t err = 0;
    char *buf;

    buf = malloc(FILLSZ);
    if (!buf)
        return merr(ENOMEM);

    memset(buf, 1, FILLSZ);
    for (uint64_t i = 0; i < FILLC && !err; i++)
        err = hse_kvs_put(db->kvs, 0, NULL, &i, sizeof(i), buf, FILLSZ);

    free(buf);

    return err ?: hse_kvdb_sync(db->kvdb, 0);
}

/* Returns the number of kvsets that cN has for the KVS. */
static unsigned int
kvsets(struct db *db)
{
    struct cn_tree *tree = cn_get_tree(kvs_cn(((struct kvdb_kvs *)db->kvs)->kk_ikvs));
    struct cn_tree_node *node;
    unsigned int c = 0;
    void *lock;

    rmlock_rlock(&tree->ct_lock, &lock);
    cn_tree_foreach_node(node, tree) {
        struct kvset_list_entry *le;

        list_for_each_entry(le, &node->tn_kvset_list, le_link)
            c++;
    }
    rmlock_runlock(lock);

    return c;
}

/* Returns the number of keys with a wrong value. */
static int
db_check(struct db *db)
{
    int bad = 0;

    for (uint32_t i = 0; i < KEYC; i++) {
        uint32_t val = 0;
        hse_err_t err;
        bool found;
        size_t len;

        err = hse_kvs_get(db->kvs, 0, NULL, &i, sizeof(i), &found, &val, sizeof(val), &len);
        if (err || !found || len != sizeof(val) || val != db->valv[i]) {
            log_err(
                "%s: key %u: err %d found %d value %u instead of %u", db->home, i,
                hse_err_to_errno(err), found, val, db->valv[i]);
            bad++;
        }
    }

    return bad;
}

static hse_err_t
db_close(struct db *db)
{
    struct hse_kvdb *kvdb = db->kvdb;

    db->kvdb = NULL;

    return hse_kvdb_close(kvdb);
}

MTF_BEGIN_UTEST_COLLECTION(multi_kvdb_test)

/* The generations of a KVDB order its data, on the media as well as in the WAL.  They continue
 * where that KVDB left off, no matter how far another one got.
 */
MTF_DEFINE_UTEST(multi_kvdb_test, generations)
{
    /* The default depends on the memory of the machine. */
    c0kvs_reinit(0, HSE_C0_CHEAP_SZ_MIN);

    /* First without crashes, then with nothing but crashes, and finally with both of them */
    for (int mode = 0; mode < 3; mode++) {
        const bool crash = mode == 1;

        gen = 1;

        for (int i = 0; i < 2; i++) {
            ASSERT_EQ(0, hse_err_to_errno(db_create(dbv + i, i ? "b" : "a")));
            ASSERT_EQ(0, hse_err_to_errno(db_write(dbv + i, 1, false)));
            /* Then there is no generation on the media, and a large c0kvms to replay. */
            if (crash)
                ASSERT_EQ(0, hse_err_to_errno(db_fill(dbv + i)));
            ASSERT_EQ(0, hse_err_to_errno(crash ? db_crash(dbv + i) : db_close(dbv + i)));
        }

        /* The first one gets ahead by many generations, then the second one catches up. */
        for (int i = 0; i < 6; i++) {
            struct db *db = dbv + (i % 2);

            ASSERT_EQ(0, hse_err_to_errno(db_open(db)));
            ASSERT_EQ(0, db_check(db));

            for (int j = 0; j < (i % 2 ? 1 + 3 * i : 7); j++) {
                ASSERT_EQ(0, hse_err_to_errno(db_write(db, 1 + j % 4, true)));
                ASSERT_EQ(0, db_check(db));
            }

            /* This has to win over all that came before, also after the next replay. */
            ASSERT_EQ(0, hse_err_to_errno(db_write(db, 2 + i % 2, false)));
            ASSERT_EQ(0, db_check(db));

            ASSERT_EQ(
                0, hse_err_to_errno(crash || (mode && i / 2 == 1) ? db_crash(db) : db_close(db)));
        }

        for (int i = 0; i < 2; i++) {
            ASSERT_EQ(0, hse_err_to_errno(db_open(dbv + i)));
            ASSERT_EQ(0, db_check(dbv + i));
            ASSERT_EQ(0, hse_err_to_errno(db_destroy(dbv + i)));
        }
    }
}

/* Ingests that contain nothing but aborted transactions leave no trace, neither on the media nor
 * in the WAL.  Their generations are missing when a replay continues with the next one.
 */
MTF_DEFINE_UTEST(multi_kvdb_test, missing_generations)
{
    const char *paramv[] = { "transactions.enabled=true" };
    struct db *db = dbv;

    c0kvs_reinit(0, HSE_C0_CHEAP_SZ_MIN);
    gen = 1;

    ASSERT_EQ(0, hse_err_to_errno(db_create(db, "a")));
    ASSERT_EQ(0, hse_err_to_errno(db_write(db, 1, true)));

    for (int i = 0; i < 3; i++) {
        struct hse_kvdb_txn *txn;
        struct hse_kvs *kvs;
        struct c0sk *c0sk;

        if (!i)
            ASSERT_EQ(0, hse_err_to_errno(hse_kvdb_kvs_create(db->kvdb, "txn", 0, NULL)));
        ASSERT_EQ(0, hse_err_to_errno(hse_kvdb_kvs_open(db->kvdb, "txn", 1, paramv, &kvs)));

        txn = hse_kvdb_txn_alloc(db->kvdb);
        ASSERT_NE(NULL, txn);
        ikvdb_get_c0sk((struct ikvdb *)db->kvdb, &c0sk);

        for (int j = 0; j < 5; j++) {
            ASSERT_EQ(0, hse_err_to_errno(hse_kvdb_txn_begin(db->kvdb, txn)));
            ASSERT_EQ(0, hse_err_to_errno(hse_kvs_put(kvs, 0, txn, "k", 1, "v", 1)));
            ASSERT_EQ(0, hse_err_to_errno(hse_kvdb_txn_abort(db->kvdb, txn)));
            ASSERT_EQ(0, hse_err_to_errno(c0sk_sync(c0sk, HSE_KVDB_SYNC_REFWAIT)));
        }
        hse_kvdb_txn_free(db->kvdb, txn);

        ASSERT_EQ(0, hse_err_to_errno(db_write(db, 2, false)));
        ASSERT_EQ(0, hse_err_to_errno(db_crash(db)));
        ASSERT_EQ(0, hse_err_to_errno(db_open(db)));
        ASSERT_EQ(0, db_check(db));

        /* This must wait until the data has arrived in cN. */
        for (int j = 0; j < 3; j++) {
            const unsigned int before = kvsets(db);

            ASSERT_EQ(0, hse_err_to_errno(db_write(db, 1 + j, true)));
            ASSERT_EQ(before + 1, kvsets(db));
            ASSERT_EQ(0, db_check(db));
        }
    }

    ASSERT_EQ(0, hse_err_to_errno(db_destroy(db)));
}

/* Closing a KVDB aborts the transactions that are still open.  That adds records to the WAL when
 * c0 is gone.  Neither they nor their generation must have an effect after the next open.
 */
MTF_DEFINE_UTEST(multi_kvdb_test, close_with_open_txns)
{
    const char *paramv[] = { "transactions.enabled=true" };
    struct db *db = dbv;
    uint64_t last = 0;

    c0kvs_reinit(0, HSE_C0_CHEAP_SZ_MIN);
    gen = 1;

    ASSERT_EQ(0, hse_err_to_errno(db_create(db, "a")));
    ASSERT_EQ(0, hse_err_to_errno(hse_kvdb_kvs_create(db->kvdb, "txn", 0, NULL)));

    for (int i = 0; i < 4; i++) {
        struct hse_kvdb_txn *txnv[20];
        struct hse_kvs *kvs;
        struct c0sk *c0sk;
        uint64_t now;

        ASSERT_EQ(0, hse_err_to_errno(hse_kvdb_kvs_open(db->kvdb, "txn", 1, paramv, &kvs)));

        /* A few more each time, not some number that was found in freed memory */
        ikvdb_get_c0sk((struct ikvdb *)db->kvdb, &c0sk);
        now = c0sk_gen_current(c0sk);
        ASSERT_GE(now, last);
        ASSERT_LE(now, last + 20);
        last = now;

        for (int j = 0; j < NELEM(txnv); j++) {
            char key[16], buf[16];
            hse_err_t err;
            bool found;
            size_t len;

            snprintf(key, sizeof(key), "key%d", j);
            txnv[j] = hse_kvdb_txn_alloc(db->kvdb);
            ASSERT_NE(NULL, txnv[j]);
            ASSERT_EQ(0, hse_err_to_errno(hse_kvdb_txn_begin(db->kvdb, txnv[j])));

            err = hse_kvs_get(kvs, 0, txnv[j], key, strlen(key), &found, buf, sizeof(buf), &len);
            ASSERT_EQ(0, hse_err_to_errno(err));
            ASSERT_FALSE(found);

            err = hse_kvs_put(kvs, 0, txnv[j], key, strlen(key), "v", 1);
            ASSERT_EQ(0, hse_err_to_errno(err));
        }

        ASSERT_EQ(0, hse_err_to_errno(db_write(db, 1 + i, i % 2)));
        ASSERT_EQ(0, hse_err_to_errno(db_close(db)));
        ASSERT_EQ(0, hse_err_to_errno(db_open(db)));
        ASSERT_EQ(0, db_check(db));
    }

    ASSERT_EQ(0, hse_err_to_errno(db_destroy(db)));
}

MTF_END_UTEST_COLLECTION(multi_kvdb_test)
