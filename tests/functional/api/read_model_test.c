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

#include <hse/experimental.h>
#include <hse/hse.h>

#include <hse/error/merr.h>
#include <hse/ikvdb/cn.h>
#include <hse/ikvdb/kvs.h>
#include <hse/util/base.h>
#include <hse/util/rmlock.h>

#include <hse/test/fixtures/kvdb.h>
#include <hse/test/fixtures/kvs.h>
#include <hse/test/mtf/framework.h>

#include "cn/cn_tree_compact.h"
#include "cn/cn_tree_internal.h"
#include "cn/csched_sp3_work.h"
#include "kvdb/kvdb_kvs.h"

/* Compares all ways of reading with a model.  Meanwhile transactions put, delete and prefix delete
 * keys, and what they have changed moves from c0 to lc, to the root node and to the leaf nodes.
 * Transactions and cursors stay open for a while, thus they must see old versions.  In some of the
 * tests the leaf nodes split and join.
 */

#define GROUPC  6
#define GROUPSZ 10 /* the first key of a group is just the prefix */
#define KEYC    (GROUPC * GROUPSZ + 1)
#define PFXLEN  4
#define TXNC    5
#define CURSORC 6
#define STEPS   4000

struct txn {
    struct hse_kvdb_txn *handle;
    bool active;
    unsigned int serial;   /* changes with each transaction */
    int epoch;             /* state when it began */
    bool pdelv[GROUPC];    /* takes effect as if it were the first change of the transaction */
    int64_t changev[KEYC]; /* -1: unchanged, 0: deleted */
};

struct cursor {
    struct hse_kvs_cursor *handle;
    struct txn *txn;
    unsigned int serial;
    int epoch;
    const char *filter;
    bool reverse;
    bool eof;
    int next; /* first key that may be returned next */
};

static struct hse_kvdb *kvdb;
static struct hse_kvs *kvs;
static struct txn txnv[TXNC];
static struct cursor cursorv[CURSORC];

/* The committed values after each commit.  0 means that the key does not exist. */
static uint32_t statev[STEPS + 1][KEYC];
static int epoch;
static uint32_t gen;
static unsigned int seed;
static const char *op;

/* The keys in their order, including one that is shorter than the prefix. */
static char keyv[KEYC][1024];

/* The tree, if its nodes are to split and join */
static struct cn_tree *tree;
static atomic_int splits, joins;

static int
rnd(const int n)
{
    return rand_r(&seed) % n;
}

static int
group_of(const int key)
{
    return key ? (key - 1) / GROUPSZ : -1;
}

static int
setup(const char *c0_debug, const bool nodes)
{
    /* The changes get into kvsets by hse_kvdb_sync(), because there is no WAL.  If there are to be
     * many nodes, then the root node spills as soon as it has a kvset, and a leaf node is compacted
     * as soon as it has two.
     */
    const char *kvdb_paramv[] = {
        "durability.enabled=false",   c0_debug,
        "csched_full_compact=true",   "csched_rspill_params=536871169",
        "csched_leaf_len_params=520",
    };
    const char *cparamv[] = { "prefix.length=4" };
    const char *rparamv[] = { "transactions.enabled=true" };
    hse_err_t err;

    memset(txnv, 0, sizeof(txnv));
    memset(cursorv, 0, sizeof(cursorv));
    memset(statev, 0, sizeof(statev));
    epoch = gen = 0;

    strcpy(keyv[0], "00");
    for (int i = 1; i < KEYC; i++)
        sprintf(keyv[i], (i - 1) % GROUPSZ ? "%04d.%d" : "%04d", group_of(i), (i - 1) % GROUPSZ);

    /* A node is split between two pages with keys, thus let there be few keys in a page. */
    for (int i = 1; i < KEYC && nodes; i++) {
        if ((i - 1) % GROUPSZ)
            memset(keyv[i] + strlen(keyv[i]), 'x', 1000);
    }

    err =
        fxt_kvdb_setup(mtf_kvdb_home, nodes ? NELEM(kvdb_paramv) : 2, kvdb_paramv, 0, NULL, &kvdb);
    if (!err)
        err = fxt_kvs_setup(kvdb, "kvs", NELEM(rparamv), rparamv, 1, cparamv, &kvs);
    if (err)
        return hse_err_to_errno(err);

    tree = nodes ? cn_get_tree(kvs_cn(((struct kvdb_kvs *)kvs)->kk_ikvs)) : NULL;
    splits = joins = 0;

    for (int i = 0; i < TXNC; i++) {
        txnv[i].handle = hse_kvdb_txn_alloc(kvdb);
        if (!txnv[i].handle)
            return ENOMEM;
    }

    return 0;
}

static int
test_pre(struct mtf_test_info *info)
{
    return setup("c0_debug=0", false);
}

/* Keep what has yet to be ingested in c0 until the next synchronous hse_kvdb_sync(). */
static int
accumulate_pre(struct mtf_test_info *info)
{
    return setup("c0_debug=16", false);
}

static int
nodes_pre(struct mtf_test_info *info)
{
    return setup("c0_debug=0", true);
}

static int
accumulate_nodes_pre(struct mtf_test_info *info)
{
    return setup("c0_debug=16", true);
}

static int
test_post(struct mtf_test_info *info)
{
    for (int i = 0; i < CURSORC; i++) {
        if (cursorv[i].handle)
            hse_kvs_cursor_destroy(cursorv[i].handle);
    }

    for (int i = 0; i < TXNC; i++)
        hse_kvdb_txn_free(kvdb, txnv[i].handle);

    return hse_err_to_errno(fxt_kvdb_teardown(mtf_kvdb_home, kvdb));
}

merr_t
__real_sp3_work(
    struct sp3_node *spn,
    enum sp3_work_type wtype,
    struct sp3_thresholds *thresh,
    uint debug,
    struct cn_compaction_work **wp);

merr_t
__wrap_sp3_work(
    struct sp3_node *spn,
    enum sp3_work_type wtype,
    struct sp3_thresholds *thresh,
    uint debug,
    struct cn_compaction_work **wp);

/* In real life nobody splits a node that has so few keys.  It wouldn't work if the largest one were the
 * split key, because the other node gets the larger ones.
 */
merr_t
__wrap_sp3_work(
    struct sp3_node *spn,
    enum sp3_work_type wtype,
    struct sp3_thresholds *thresh,
    uint debug,
    struct cn_compaction_work **wp)
{
    struct cn_tree_node * const tn = spn2tn(spn);

    const struct cn_compaction_work *w;
    merr_t err;

    if (cn_ns_keys_uniq(&tn->tn_ns) < 8)
        tn->tn_split_size = SIZE_MAX;

    err = __real_sp3_work(spn, wtype, thresh, debug, wp);

    w = *wp;
    if (!err && w && w->cw_action == CN_ACTION_SPLIT)
        splits++;
    if (!err && w && w->cw_action == CN_ACTION_JOIN)
        joins++;

    return err;
}

/* Let the leaf nodes split if they are larger than size.  Two nodes that are much smaller join. */
static void
nodes_resize(const size_t size)
{
    struct cn_tree_node *tn;
    void *lock;

    rmlock_rlock(&tree->ct_lock, &lock);
    cn_tree_foreach_leaf(tn, tree) {
        tn->tn_split_size = size;
        tn->tn_split_ns = 0;
    }
    rmlock_runlock(lock);
}

/* What a transaction sees, or a cursor that has been created in it */
static uint32_t
value(const struct txn *txn, const unsigned int serial, const int view, const int key)
{
    if (txn && txn->active && txn->serial == serial) {
        if (txn->changev[key] >= 0)
            return txn->changev[key];

        if (key && txn->pdelv[group_of(key)])
            return 0;
    }

    return statev[view][key];
}

static bool
txn_begin(struct txn *txn)
{
    txn->active = true;
    txn->serial++;
    txn->epoch = epoch;
    memset(txn->pdelv, 0, sizeof(txn->pdelv));
    for (int i = 0; i < KEYC; i++)
        txn->changev[i] = -1;

    return !hse_kvdb_txn_begin(kvdb, txn->handle);
}

static bool
txn_end(struct txn *txn, const bool commit)
{
    if (commit) {
        for (int i = 0; i < KEYC; i++) {
            uint32_t val = statev[epoch][i];

            if (i && txn->pdelv[group_of(i)])
                val = 0;
            if (txn->changev[i] >= 0)
                val = txn->changev[i];

            statev[epoch + 1][i] = val;
        }
        epoch++;
    }

    txn->active = false;

    return !(commit ? hse_kvdb_txn_commit : hse_kvdb_txn_abort)(kvdb, txn->handle);
}

static bool
txn_change(struct txn *txn)
{
    const int key = rnd(KEYC), what = rnd(10);
    const char * const k = keyv[key];
    const size_t klen = strlen(k);
    hse_err_t err;

    if (what < 6) {
        uint32_t val = ++gen;

        err = hse_kvs_put(kvs, 0, txn->handle, k, klen, &val, sizeof(val));
        if (!err)
            txn->changev[key] = val;
    } else if (what < 8 || !key) {
        err = hse_kvs_delete(kvs, 0, txn->handle, k, klen);
        if (!err)
            txn->changev[key] = 0;
    } else {
        err = hse_kvs_prefix_delete(kvs, 0, txn->handle, k, PFXLEN);
        if (!err)
            txn->pdelv[group_of(key)] = true;
    }

    /* This is a conflict with another transaction. */
    if (hse_err_to_errno(err) == ECANCELED)
        return txn_end(txn, false);

    return !err;
}

/* Describe a mismatch */
static void
mismatch(const struct txn *txn, const unsigned int serial, const int view, const int key)
{
    const bool active = txn && txn->active && txn->serial == serial;

    fprintf(
        stderr, "  %.6s: view %d of %d, in a transaction %d, value in the view %u, now %u",
        keyv[key], view, epoch, active, statev[view][key], statev[epoch][key]);
    if (active)
        fprintf(
            stderr, ", changed to %ld, prefix deleted %d", (long)txn->changev[key],
            key && txn->pdelv[group_of(key)]);
    fprintf(stderr, "\n");
}

static bool
lookups_check(struct txn *txn)
{
    struct hse_kvs_multi_get_entry entryv[KEYC];
    const int view = txn ? txn->epoch : epoch;
    const unsigned int serial = txn ? txn->serial : 0;
    struct hse_kvdb_txn *handle = txn ? txn->handle : NULL;
    uint64_t bufv[4 * KEYC];

    for (int i = 0; i < KEYC; i++) {
        const uint32_t want = value(txn, serial, view, i);
        uint32_t val = 0;
        size_t vlen;
        bool found;

        if (hse_kvs_get(kvs, 0, handle, keyv[i], strlen(keyv[i]), &found, &val, sizeof(val), &vlen))
            return false;

        if (found != !!want || (found && val != want)) {
            fprintf(stderr, "get %.6s: found %d, %u instead of %u\n", keyv[i], found, val, want);
            mismatch(txn, serial, view, i);
            return false;
        }

        entryv[i].entry_key = keyv[i];
        entryv[i].entry_key_len = strlen(keyv[i]);
    }

    if (hse_kvs_multi_get(kvs, 0, handle, entryv, KEYC, bufv, sizeof(bufv)))
        return false;

    for (int i = 0; i < KEYC; i++) {
        const uint32_t want = value(txn, serial, view, i);

        if (entryv[i].entry_found != !!want ||
            (want && (!entryv[i].entry_val || memcmp(entryv[i].entry_val, &want, sizeof(want)))))
        {
            fprintf(stderr, "multi get %.6s: not %u\n", keyv[i], want);
            mismatch(txn, serial, view, i);
            return false;
        }
    }

    for (int group = 0; group < GROUPC; group++) {
        enum hse_kvs_pfx_probe_cnt probe;
        int count = 0, key = 0;
        char kbuf[HSE_KVS_KEY_LEN_MAX];
        uint32_t val;
        size_t klen, vlen;

        for (int i = 1; i < KEYC; i++) {
            if (group_of(i) == group && value(txn, serial, view, i)) {
                count++;
                key = i;
            }
        }

        if (hse_kvs_prefix_probe(
                kvs, 0, handle, keyv[group * GROUPSZ + 1], PFXLEN, &probe, kbuf, sizeof(kbuf),
                &klen, &val, sizeof(val), &vlen))
            return false;

        if (probe !=
                (count == 0       ? HSE_KVS_PFX_FOUND_ZERO
                     : count == 1 ? HSE_KVS_PFX_FOUND_ONE
                                  : HSE_KVS_PFX_FOUND_MUL) ||
            (count == 1 &&
             (klen != strlen(keyv[key]) || memcmp(kbuf, keyv[key], klen) ||
              val != value(txn, serial, view, key))))
        {
            fprintf(stderr, "prefix probe %04d: %d instead of %d keys\n", group, probe, count);
            for (int i = 1 + group * GROUPSZ; i < 1 + (group + 1) * GROUPSZ; i++)
                mismatch(txn, serial, view, i);
            return false;
        }
    }

    return true;
}

static bool
cursor_create(struct cursor *cur, struct txn *txn)
{
    /* Including filters that are shorter and longer than the prefix */
    static const char * const filterv[] = { "", "", "", "000", "0000", "0001", "0002.", "0003.4" };

    cur->txn = txn;
    cur->serial = txn ? txn->serial : 0;
    cur->epoch = txn ? txn->epoch : epoch;
    cur->filter = filterv[rnd(NELEM(filterv))];
    cur->reverse = rnd(2);
    cur->eof = false;
    cur->next = cur->reverse ? KEYC - 1 : 0;

    return !hse_kvs_cursor_create(
        kvs, cur->reverse ? HSE_CURSOR_CREATE_REV : 0, txn ? txn->handle : NULL,
        cur->filter[0] ? cur->filter : NULL, strlen(cur->filter), &cur->handle);
}

static bool
cursor_destroy(struct cursor *cur)
{
    struct hse_kvs_cursor *handle = cur->handle;

    cur->handle = NULL;

    return !hse_kvs_cursor_destroy(handle);
}

static bool
cursor_seek(struct cursor *cur)
{
    int key;

    do {
        key = rnd(KEYC);
    } while (strncmp(keyv[key], cur->filter, strlen(cur->filter)));

    cur->eof = false;
    cur->next = key;

    return !hse_kvs_cursor_seek(cur->handle, 0, keyv[key], strlen(keyv[key]), NULL, NULL);
}

/* Read count keys, or until the end. */
static bool
cursor_check(struct cursor *cur, int count)
{
    const int step = cur->reverse ? -1 : 1;

    while (count-- > 0) {
        const void *key, *val;
        size_t klen, vlen;
        uint32_t want = 0;
        int i;
        bool eof;

        for (i = cur->next; i >= 0 && i < KEYC; i += step) {
            if (strncmp(keyv[i], cur->filter, strlen(cur->filter)) == 0)
                want = value(cur->txn, cur->serial, cur->epoch, i);
            if (want)
                break;
        }

        if (hse_kvs_cursor_read(cur->handle, 0, &key, &klen, &val, &vlen, &eof))
            return false;

        /* If there are more keys after an update of a cursor at EOF, or when the changes of its
         * transaction have disappeared, then it isn't defined from which key on it returns them.
         * But it never goes back.
         */
        if (cur->eof && want) {
            if (eof)
                break;

            while (i >= 0 && i < KEYC && (klen != strlen(keyv[i]) || memcmp(key, keyv[i], klen)))
                i += step;

            want = i >= 0 && i < KEYC ? value(cur->txn, cur->serial, cur->epoch, i) : 0;
        }

        if (eof != !want ||
            (want &&
             (klen != strlen(keyv[i]) || memcmp(key, keyv[i], klen) || vlen != sizeof(want) ||
              memcmp(val, &want, vlen))))
        {
            fprintf(
                stderr, "cursor on \"%s\", reverse %d, epoch %d of %d: ", cur->filter, cur->reverse,
                cur->epoch, epoch);
            if (eof)
                fprintf(stderr, "eof");
            else
                fprintf(
                    stderr, "%.*s %u", klen < 6 ? (int)klen : 6, (const char *)key,
                    *(const uint32_t *)val);
            fprintf(stderr, " instead of %.6s %u\n", want ? keyv[i] : "eof", want);
            for (i = 0; i < KEYC; i++)
                mismatch(cur->txn, cur->serial, cur->epoch, i);
            return false;
        }

        cur->eof = eof;
        if (eof)
            break;

        cur->next = i + step;
    }

    return true;
}

static bool
step(void)
{
    const int what = rnd(100);

    if (what < 60) {
        struct txn * const txn = txnv + rnd(TXNC);

        if (!txn->active) {
            op = "begin";
            return txn_begin(txn);
        }

        if (rnd(8)) {
            op = "change";
            /* The first transactions only read, thus they can take long. */
            return txn == txnv || txn_change(txn);
        }

        if (txn == txnv && rnd(4))
            return true;

        op = "end";
        return txn_end(txn, rnd(4));
    }

    if (what < 72) {
        struct txn * const txn = txnv + rnd(TXNC);
        struct cursor cur;

        op = "lookups";
        if (!lookups_check(txn->active ? txn : NULL))
            return false;

        op = "scan";
        return cursor_create(&cur, txn->active ? txn : NULL) && cursor_check(&cur, KEYC + 1) &&
            cursor_destroy(&cur);
    }

    if (what < 92) {
        struct cursor * const cur = cursorv + rnd(CURSORC);

        if (!cur->handle) {
            struct txn * const txn = txnv + rnd(TXNC);

            op = "cursor create";
            return cursor_create(cur, txn->active ? txn : NULL);
        }

        switch (rnd(8)) {
        case 0:
            op = "cursor destroy";
            return cursor_check(cur, KEYC + 1) && cursor_destroy(cur);
        case 1:
            op = "cursor seek";
            return cursor_seek(cur) && cursor_check(cur, 1 + rnd(3));
        case 2:
            if (cur->txn)
                return true;
            op = "cursor update";
            cur->epoch = epoch;
            return !hse_kvs_cursor_update_view(cur->handle, 0) && cursor_check(cur, 1);
        default:
            op = "cursor read";
            return cursor_check(cur, 1 + rnd(3));
        }
    }

    if (tree && rnd(8) == 0)
        nodes_resize(rnd(2) ? 68 * 1024 : 1024 * 1024);

    if (what < 96) {
        op = "sync";
        return !hse_kvdb_sync(kvdb, HSE_KVDB_SYNC_ASYNC);
    }

    if (what < 99) {
        op = "sync";
        return !hse_kvdb_sync(kvdb, 0);
    }

    op = "compact";
    return !hse_kvdb_compact(kvdb, HSE_KVDB_COMPACT_FULL);
}

static bool
run(const unsigned int first_seed)
{
    seed = first_seed;

    for (int i = 0; i < STEPS; i++) {
        if (!step()) {
            fprintf(stderr, "seed %u, step %d: %s\n", first_seed, i, op);
            return false;
        }
    }

    return true;
}

MTF_BEGIN_UTEST_COLLECTION(read_model_test);

MTF_DEFINE_UTEST_PREPOST(read_model_test, seed1, test_pre, test_post)
{
    ASSERT_TRUE(run(1));
}

MTF_DEFINE_UTEST_PREPOST(read_model_test, seed2, test_pre, test_post)
{
    ASSERT_TRUE(run(2));
}

MTF_DEFINE_UTEST_PREPOST(read_model_test, accumulate1, accumulate_pre, test_post)
{
    ASSERT_TRUE(run(3));
}

MTF_DEFINE_UTEST_PREPOST(read_model_test, accumulate2, accumulate_pre, test_post)
{
    ASSERT_TRUE(run(4));
}

MTF_DEFINE_UTEST_PREPOST(read_model_test, nodes1, nodes_pre, test_post)
{
    ASSERT_TRUE(run(5));
    printf("%d splits, %d joins\n", splits, joins);
    ASSERT_GT(splits, 0);
    ASSERT_GT(joins, 0);
}

MTF_DEFINE_UTEST_PREPOST(read_model_test, nodes2, accumulate_nodes_pre, test_post)
{
    ASSERT_TRUE(run(6));
    printf("%d splits, %d joins\n", splits, joins);
    ASSERT_GT(splits, 0);
    ASSERT_GT(joins, 0);
}

MTF_END_UTEST_COLLECTION(read_model_test)
