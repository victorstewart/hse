/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2026 The HSE authors
 */

#include <errno.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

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
#include "cn/kvset.h"
#include "cn/route.h"
#include "kvdb/kvdb_kvs.h"

/* Cursors over a tree with more than one leaf node */

#define KEYC 200
#define KLEN 1000 /* A page has space for a few such keys, and nodes are split between pages. */
#define VLEN 8192

static struct hse_kvdb *kvdb;
static struct hse_kvs *kvs;
static struct cn_tree *tree;
static __thread bool slow;

/* A cursor calls these to find its next node.  The linker redirects the calls to the wrappers. */

struct route_node *
__real_route_map_lookup(struct route_map *map, const void *key, uint keylen);

struct route_node *
__wrap_route_map_lookup(struct route_map *map, const void *key, uint keylen);

struct route_node *
__wrap_route_map_lookup(struct route_map *map, const void *key, uint keylen)
{
    if (slow)
        usleep(200 * 1000);

    return __real_route_map_lookup(map, key, keylen);
}

struct route_node *
__real_route_map_lookupGT(struct route_map *map, const void *key, uint keylen);

struct route_node *
__wrap_route_map_lookupGT(struct route_map *map, const void *key, uint keylen);

struct route_node *
__wrap_route_map_lookupGT(struct route_map *map, const void *key, uint keylen)
{
    if (slow)
        usleep(200 * 1000);

    return __real_route_map_lookupGT(map, key, keylen);
}

/* Out of memory after a number of iterators */
static __thread int iters_left = -1;

merr_t
__real_kvset_iter_create(
    struct kvset *kvset,
    struct workqueue_struct *io_workq,
    struct workqueue_struct *vra_wq,
    struct perfc_set *pc,
    enum kvset_iter_flags flags,
    struct kv_iterator **kv_iter);

merr_t
__wrap_kvset_iter_create(
    struct kvset *kvset,
    struct workqueue_struct *io_workq,
    struct workqueue_struct *vra_wq,
    struct perfc_set *pc,
    enum kvset_iter_flags flags,
    struct kv_iterator **kv_iter);

merr_t
__wrap_kvset_iter_create(
    struct kvset *kvset,
    struct workqueue_struct *io_workq,
    struct workqueue_struct *vra_wq,
    struct perfc_set *pc,
    enum kvset_iter_flags flags,
    struct kv_iterator **kv_iter)
{
    if (iters_left == 0)
        return merr(ENOMEM);
    if (iters_left > 0)
        iters_left--;

    return __real_kvset_iter_create(kvset, io_workq, vra_wq, pc, flags, kv_iter);
}

/* Stop before the next split, so that a cursor can be created that reads what is split. */
static atomic_bool split_stop, split_waits, split_damage;
static atomic_uint failed_splits;

merr_t
__real_cn_split(struct cn_compaction_work *w);

merr_t
__wrap_cn_split(struct cn_compaction_work *w);

merr_t
__wrap_cn_split(struct cn_compaction_work *w)
{
    if (split_damage) {
        atomic_fetch_add(&failed_splits, 1);
        return merr(EBADMSG);
    }

    if (split_stop) {
        split_waits = true;
        while (split_stop)
            usleep(1000);
        split_waits = false;
    }

    return __real_cn_split(w);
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

    if (cn_ns_keys_uniq(&tn->tn_ns) < 8)
        tn->tn_split_size = SIZE_MAX;

    return __real_sp3_work(spn, wtype, thresh, debug, wp);
}

static int
setup(const size_t paramc, const char * const *paramv)
{
    /* The changes get into kvsets by hse_kvdb_sync(), because there is no WAL.  The root node
     * spills as soon as it has a kvset, a leaf node is compacted as soon as it has two.
     */
    const char *kvdb_paramv[] = {
        "durability.enabled=false",
        "csched_full_compact=true",
        "csched_rspill_params=536871169",
        "csched_leaf_len_params=520",
    };
    hse_err_t err;

    slow = false;
    iters_left = -1;
    split_stop = split_waits = split_damage = false;
    failed_splits = 0;

    err = fxt_kvdb_setup(mtf_kvdb_home, NELEM(kvdb_paramv), kvdb_paramv, 0, NULL, &kvdb);
    if (!err)
        err = fxt_kvs_setup(kvdb, "kvs", 0, NULL, paramc, paramv, &kvs);
    if (err)
        return hse_err_to_errno(err);

    tree = cn_get_tree(kvs_cn(((struct kvdb_kvs *)kvs)->kk_ikvs));

    return 0;
}

static int
test_pre(struct mtf_test_info *info)
{
    return setup(0, NULL);
}

static int
test_pre_prefix(struct mtf_test_info *info)
{
    const char *paramv[] = { "prefix.length=3" };

    return setup(NELEM(paramv), paramv);
}

static int
test_post(struct mtf_test_info *info)
{
    return hse_err_to_errno(fxt_kvdb_teardown(mtf_kvdb_home, kvdb));
}

/* Let the leaf nodes split as soon as they are larger than size, return their count. */
static int
leaves_split(const size_t size)
{
    struct cn_tree_node *tn;
    int count = 0;
    void *lock;

    rmlock_rlock(&tree->ct_lock, &lock);
    cn_tree_foreach_leaf(tn, tree) {
        tn->tn_split_size = size;
        tn->tn_split_ns = 0;
        count++;
    }
    rmlock_runlock(lock);

    return count;
}

static void
key_make(char *key, const int i)
{
    memset(key, 'x', KLEN);
    key[sprintf(key, "%05d", i)] = '.';
}

static void
val_make(char *val, const int round, const int i)
{
    memset(val, 'a' + (round + i) % 26, VLEN);
    val[sprintf(val, "%d/%d", round, i)] = '.';
}

static bool
put_all(const int round)
{
    static char val[VLEN];
    char key[KLEN];

    for (int i = 0; i < KEYC; i++) {
        key_make(key, i);
        val_make(val, round, i);
        if (hse_kvs_put(kvs, 0, NULL, key, sizeof(key), val, sizeof(val)))
            return false;
    }

    return !hse_kvdb_sync(kvdb, 0);
}

/* Wait until all is in the leaf nodes, with one kvset for each. */
static bool
compacted(void)
{
    for (int i = 0; i < 20000; i++) {
        struct cn_tree_node *tn;
        bool done = true;
        void *lock;

        rmlock_rlock(&tree->ct_lock, &lock);
        cn_tree_foreach_node(tn, tree)
            done = done && cn_ns_kvsets(&tn->tn_ns) <= (cn_node_isroot(tn) ? 0 : 1);
        rmlock_runlock(lock);

        if (done)
            return true;

        usleep(1000);
    }

    return false;
}

static bool
read_check(struct hse_kvs_cursor *cursor, const int round, const int i)
{
    static char want[VLEN];
    const void *key, *val;
    size_t klen, vlen;
    char kbuf[KLEN];
    bool eof;

    if (hse_kvs_cursor_read(cursor, 0, &key, &klen, &val, &vlen, &eof))
        return false;

    if (i < 0 || i >= KEYC || eof)
        return eof && (i < 0 || i >= KEYC);

    key_make(kbuf, i);
    val_make(want, round, i);
    if (klen != KLEN || memcmp(key, kbuf, klen) || vlen != VLEN || memcmp(val, want, vlen)) {
        fprintf(
            stderr, "key %d: %.8s, value %.8s instead of %.8s\n", i, (const char *)key,
            (const char *)val, want);
        return false;
    }

    return true;
}

/* Put all keys until there are at least four leaf nodes. */
static bool
fill(int *round)
{
    int leaves = 0;

    *round = 0;

    while (leaves < 4 && *round < 100) {
        if (!put_all(++*round))
            return false;

        leaves = leaves_split(256 * 1024);
        if (!compacted())
            return false;
    }

    printf("%d leaf nodes after %d rounds\n", leaves, *round);

    return leaves >= 4;
}

/* The kvsets of a new node take over mblocks of the node that was split.  They are compacted while
 * a cursor still reads the old kvset, whose mblocks have to stay.
 */
static int
split_under_cursor(struct mtf_test_info *lcl_ti, const bool reverse)
{
    const size_t enough = 7 * KEYC * VLEN / 4; /* no more splits, but the nodes don't join either */
    struct hse_kvs_cursor *cursor;
    hse_err_t err;
    int round = 1;

    ASSERT_EQ_RET(1, leaves_split(KEYC * VLEN / 2), 1);

    split_stop = true;
    ASSERT_TRUE_RET(put_all(round), 1);
    for (int i = 0; i < 20000 && !split_waits; i++) {
        /* The scheduler looks at a node when it has changed.  It sets the size itself when it
         * learns about a new tree, which may be only now.
         */
        if (i % 1000 == 999) {
            leaves_split(KEYC * VLEN / 2);
            ASSERT_EQ_RET(0, hse_kvs_delete(kvs, 0, NULL, "none", 4), 1);
            ASSERT_EQ_RET(0, hse_kvdb_sync(kvdb, 0), 1);
        }
        usleep(1000);
    }
    ASSERT_TRUE_RET(split_waits, 1);

    err = hse_kvs_cursor_create(kvs, reverse ? HSE_CURSOR_CREATE_REV : 0, NULL, NULL, 0, &cursor);
    ASSERT_EQ_RET(0, err, 1);
    ASSERT_TRUE_RET(read_check(cursor, round, reverse ? KEYC - 1 : 0), 1);

    leaves_split(enough);
    split_stop = false;
    for (int i = 0; i < 20000 && leaves_split(enough) == 1; i++)
        usleep(1000);
    ASSERT_EQ_RET(2, leaves_split(enough), 1);

    /* Replace all kvsets of the new nodes. */
    for (int i = 0; i < 2; i++) {
        ASSERT_TRUE_RET(put_all(++round), 1);
        ASSERT_TRUE_RET(compacted(), 1);
    }
    usleep(500 * 1000); /* The old mblocks are deleted in the background. */

    for (int i = 1; i <= KEYC; i++)
        ASSERT_TRUE_RET(read_check(cursor, 1, reverse ? KEYC - 1 - i : i), 1);

    err = hse_kvs_cursor_destroy(cursor);
    ASSERT_EQ_RET(0, err, 1);

    return 0;
}

MTF_BEGIN_UTEST_COLLECTION(node_test);

/* While a cursor reads in a node, a compaction replaces all of the node's kvsets.  Then only the
 * cursor keeps the old ones, until it goes on to the next node.
 */
MTF_DEFINE_UTEST_PREPOST(node_test, cursor_leaves_node, test_pre, test_post)
{
    int round;

    ASSERT_TRUE(fill(&round));

    for (int reverse = 0; reverse < 2; reverse++) {
        struct hse_kvs_cursor *cursor;
        const int view = round;
        hse_err_t err;

        err =
            hse_kvs_cursor_create(kvs, reverse ? HSE_CURSOR_CREATE_REV : 0, NULL, NULL, 0, &cursor);
        ASSERT_EQ(0, err);

        for (int i = 0; i <= KEYC; i++) {
            const int key = reverse ? KEYC - 1 - i : i;

            /* The kvsets of the node that the cursor is in are no longer in the tree. */
            if (i % (KEYC / 8) == 1) {
                ASSERT_TRUE(put_all(++round));
                ASSERT_TRUE(compacted());
            }

            slow = true;
            ASSERT_TRUE(read_check(cursor, view, key));
            slow = false;
        }

        err = hse_kvs_cursor_destroy(cursor);
        ASSERT_EQ(0, err);
    }
}

/* Inject a damaged key at the split boundary. The leaf remains readable,
 * and a new ingest must not immediately put the failed split back to work.
 */
MTF_DEFINE_UTEST_PREPOST(node_test, damaged_split, test_pre, test_post)
{
    bool paused = false;

    split_damage = true;
    ASSERT_EQ(1, leaves_split(KEYC * VLEN / 2));
    ASSERT_TRUE(put_all(1));
    for (int i = 0; i < 20000 && !paused; i++) {
        struct cn_tree_node *tn;
        void *lock;

        rmlock_rlock(&tree->ct_lock, &lock);
        cn_tree_foreach_leaf(tn, tree)
            paused |= tn->tn_damage_until_ns != 0;
        rmlock_runlock(lock);
        if (!failed_splits && i % 1000 == 999) {
            leaves_split(KEYC * VLEN / 2);
            ASSERT_EQ(0, hse_kvs_delete(kvs, 0, NULL, "none", 4));
            ASSERT_EQ(0, hse_kvdb_sync(kvdb, 0));
        }
        usleep(1000);
    }
    ASSERT_TRUE(paused);
    for (int round = 1; round <= 2; round++) {
        struct hse_kvs_cursor *cursor;

        if (round == 2)
            ASSERT_TRUE(put_all(round));
        ASSERT_EQ(0, hse_kvs_cursor_create(kvs, 0, NULL, NULL, 0, &cursor));
        for (int i = 0; i <= KEYC; i++)
            ASSERT_TRUE(read_check(cursor, round, i));
        ASSERT_EQ(0, hse_kvs_cursor_destroy(cursor));
    }
    ASSERT_EQ(1, atomic_load(&failed_splits));
}

MTF_DEFINE_UTEST_PREPOST(node_test, split_under_cursor_forward, test_pre, test_post)
{
    ASSERT_EQ(0, split_under_cursor(lcl_ti, false));
}

MTF_DEFINE_UTEST_PREPOST(node_test, split_under_cursor_reverse, test_pre, test_post)
{
    ASSERT_EQ(0, split_under_cursor(lcl_ti, true));
}

/* A cursor that can't enter the next node fails.  It must not pretend that there are no more keys. */
MTF_DEFINE_UTEST_PREPOST(node_test, cursor_error, test_pre, test_post)
{
    int round, failed = 0;

    ASSERT_TRUE(fill(&round));

    for (int nodes = 0; nodes <= leaves_split(256 * 1024); nodes++) {
        struct hse_kvs_cursor *cursor;
        hse_err_t err;
        int count = 0;

        err = hse_kvs_cursor_create(kvs, 0, NULL, NULL, 0, &cursor);
        ASSERT_EQ(0, err);

        while (1) {
            const void *key, *val;
            size_t klen, vlen;
            bool eof;

            err = hse_kvs_cursor_read(cursor, 0, &key, &klen, &val, &vlen, &eof);
            if (err || eof)
                break;

            /* Now it is in the first node. */
            if (count++ == 0)
                iters_left = nodes;
        }

        printf("%d more nodes: %d keys, error %d\n", nodes, count, hse_err_to_errno(err));
        if (err) {
            ASSERT_EQ(ENOMEM, hse_err_to_errno(err));
            ASSERT_LT(count, KEYC);
            failed++;

            /* It stays that way. */
            iters_left = -1;
            err = hse_kvs_cursor_seek(cursor, 0, "", 0, NULL, NULL);
            ASSERT_EQ(ENOMEM, hse_err_to_errno(err));
        } else {
            ASSERT_EQ(KEYC, count);
        }

        iters_left = -1;
        err = hse_kvs_cursor_destroy(cursor);
        ASSERT_EQ(0, err);
    }

    ASSERT_GE(failed, 3);
}

/* The keys of a deleted prefix are in more than one node, and the prefix tombstone has to get to all of
 * them.  Its kvset must not be moved to one of them as if it had just this one key.
 */
MTF_DEFINE_UTEST_PREPOST(node_test, prefix_in_two_nodes, test_pre_prefix, test_post)
{
    const void *key, *val;
    size_t klen, vlen;
    int round;
    bool eof;

    ASSERT_TRUE(fill(&round));

    /* Keys 0 to 99, then 100 to 199 */
    for (int left = KEYC - 100; left >= 0; left -= 100) {
        struct hse_kvs_cursor *cursor;
        hse_err_t err;

        ASSERT_EQ(0, hse_kvs_prefix_delete(kvs, 0, NULL, left ? "000" : "001", 3));
        ASSERT_EQ(0, hse_kvdb_sync(kvdb, 0));
        ASSERT_TRUE(compacted());

        for (int i = 0; i < KEYC; i++) {
            char kbuf[KLEN];
            bool found;

            key_make(kbuf, i);
            err = hse_kvs_get(kvs, 0, NULL, kbuf, sizeof(kbuf), &found, NULL, 0, &vlen);
            ASSERT_EQ(0, err);
            ASSERT_EQ(i >= KEYC - left, found);
        }

        err = hse_kvs_cursor_create(kvs, 0, NULL, NULL, 0, &cursor);
        ASSERT_EQ(0, err);
        for (int i = KEYC - left; i < KEYC; i++)
            ASSERT_TRUE(read_check(cursor, round, i));
        err = hse_kvs_cursor_read(cursor, 0, &key, &klen, &val, &vlen, &eof);
        ASSERT_EQ(0, err);
        ASSERT_TRUE(eof);
        ASSERT_EQ(0, hse_kvs_cursor_destroy(cursor));
    }
}

MTF_END_UTEST_COLLECTION(node_test)
