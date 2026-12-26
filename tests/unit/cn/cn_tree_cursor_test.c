/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2022 Micron Technology, Inc.
 */

#include <stdint.h>

#include <hse/ikvdb/cn.h>
#include <hse/ikvdb/omf_kmd.h>
#include <hse/util/base.h>
#include <hse/util/keycmp.h>

#include <hse/test/mtf/framework.h>

#include "cn/cn_cursor.h"
#include "cn/cn_tree_cursor.h"
#include "cn/cn_tree_internal.h"
#include "cn/kvset.h"
#include "cn/route.h"

struct cn_kv_item;

struct cn_tree tree;
struct kv_iterator dummy_kviter;

bool
cn_lcur_read(struct element_source *es, void **element);

/* The only kvset, whose iterator fails when it shall read a certain key */
static struct {
    struct kv_iterator iter;
    bool enabled;
    int key;
    int fail_key;
} failing;

void *
_cn_get_tree(const struct cn *cn)
{
    return &tree;
}

merr_t
cn_tree_kvset_refs(struct cn_tree_node *node, struct cn_level_cursor *lcur)
{
    return 0;
}

struct kv {
    struct cn_level_cursor lcur; /* cn_tree_cursor_read() looks for the level around the item */
    char kdata[32];
    uint klen;
    enum kmd_vtype vtype;
    uint64_t seqno;
    struct kv *next;
    struct kv *prev;
} *head, *curr;

void
kv_start()
{
    head = curr = NULL;
}

void
kv_add(struct kv *kv, const char *keystr, uint64_t seqno, enum kmd_vtype vtype)
{
    snprintf(kv->kdata, sizeof(kv->kdata), "%s", keystr);
    kv->klen = strlen(keystr);
    kv->vtype = vtype;
    kv->seqno = seqno;
    kv->lcur.cnlc_level = 0;
    kv->next = NULL;

    if (!curr) {
        head = curr = kv;
        kv->prev = NULL;
        return;
    }

    curr->next = kv;
    kv->prev = curr;
    curr = kv;
}

void
kv_end()
{
    curr = head;
}

bool
_bin_heap_pop(struct bin_heap *bh, void **item)
{
    if (!curr)
        return false; /* eof */

    key2kobj(&curr->lcur.cnlc_item.kobj, curr->kdata, curr->klen);
    curr->lcur.cnlc_item.vctx.kmd = curr;
    curr->lcur.cnlc_item.vctx.next = 0;
    curr->lcur.cnlc_item.vctx.nvals = 1;
    curr->lcur.cnlc_item.src = &dummy_kviter.kvi_es;

    *item = &curr->lcur.cnlc_item;
    curr = curr->next;

    return true;
}

bool
_bin_heap_peek(struct bin_heap *bh, void **item)
{
    if (!curr)
        return false; /* eof */

    memset(&curr->lcur.cnlc_item, 0x00, sizeof(curr->lcur.cnlc_item));
    key2kobj(&curr->lcur.cnlc_item.kobj, curr->kdata, curr->klen);
    curr->lcur.cnlc_item.vctx.kmd = curr;
    curr->lcur.cnlc_item.vctx.next = 0;
    curr->lcur.cnlc_item.vctx.nvals = 1;
    curr->lcur.cnlc_item.src = &dummy_kviter.kvi_es;
    curr->lcur.cnlc_item.vctx.is_ptomb = (curr->vtype == VTYPE_PTOMB);

    *item = &curr->lcur.cnlc_item;
    return true;
}

bool
_kvset_iter_next_vref(
    struct kv_iterator *handle,
    struct kvset_iter_vctx *vc,
    uint64_t *seq,
    enum kmd_vtype *vtype,
    uint *vbidx,
    uint *vboff,
    const void **vdata,
    uint *vlen,
    uint *complen)
{
    struct kv *kv = (void *)vc->kmd;

    if (vc->next >= vc->nvals)
        return false;

    *seq = kv->seqno;
    *vtype = kv->vtype;

    ++vc->next;

    return true;
}

merr_t
_kvset_iter_val_get(
    struct kv_iterator *handle,
    struct kvset_iter_vctx *vc,
    enum kmd_vtype vtype,
    uint vbidx,
    uint vboff,
    const void **vdata,
    uint *vlen,
    uint *complen)
{
    struct kv *kv = (void *)vc->kmd;

    switch (vtype) {
    case VTYPE_IVAL:
    case VTYPE_UCVAL:
    case VTYPE_CVAL:
        *vdata = kv->kdata;
        *vlen = kv->klen;
        break;
    case VTYPE_TOMB:
        *vlen = 0;
        *vdata = HSE_CORE_TOMB_REG;
        break;
    case VTYPE_PTOMB:
        *vlen = 0;
        *vdata = HSE_CORE_TOMB_PFX;
        break;
    case VTYPE_ZVAL:
        *vdata = 0;
        *vlen = 0;
        break;
    }

    return 0;
}

#define FAILING_KEYC 6

static bool
failing_next(struct element_source *es, void **element)
{
    static struct kv kvv[FAILING_KEYC];
    struct cn_kv_item *item = &failing.iter.kvi_kv;
    struct kv *kv = &kvv[failing.key];

    if (failing.key == failing.fail_key) {
        failing.iter.kvi_err = merr(EIO);
        return false;
    }
    if (failing.key == NELEM(kvv))
        return false;

    snprintf(kv->kdata, sizeof(kv->kdata), "key%02d", failing.key++);
    kv->klen = strlen(kv->kdata);
    kv->vtype = VTYPE_UCVAL;
    kv->seqno = 1;

    memset(item, 0, sizeof(*item));
    key2kobj(&item->kobj, kv->kdata, kv->klen);
    item->vctx.kmd = kv;
    item->vctx.nvals = 1;
    item->src = es;
    *element = item;

    return true;
}

static int
failing_cmp(const void *a, const void *b)
{
    return key_obj_cmp(&((struct cn_kv_item *)a)->kobj, &((struct cn_kv_item *)b)->kobj);
}

/* This is a mock */
merr_t
cn_lcur_init(struct cn_level_cursor *lcur)
{
    if (failing.enabled) {
        lcur->cnlc_es = es_make(cn_lcur_read, 0, 0);
        lcur->cnlc_esrcv[0] = &failing.iter.kvi_es;
        lcur->cnlc_iterc = lcur->cnlc_level;
        return lcur->cnlc_iterc ? bin_heap_create(1, failing_cmp, &lcur->cnlc_bh) : 0;
    }

    /* Set number of iterators to some non-zero value so the code doesn't skip seek.
     */
    lcur->cnlc_iterc = 1;
    return 0;
}

/* This is a mock */
merr_t
cn_lcur_seek(struct cn_level_cursor *lcur, const void *key, uint32_t len)
{
    if (failing.enabled)
        return bin_heap_prepare(lcur->cnlc_bh, lcur->cnlc_iterc, lcur->cnlc_esrcv);

    curr = head;
    while (curr) {
        int rc = keycmp(curr->kdata, curr->klen, key, len);

        if (rc >= 0)
            return 0;

        curr = curr->next;
    }

    return 0;
}

int
pre_test(struct mtf_test_info *lcl_ti)
{
    mapi_inject(mapi_idx_rmlock_rlock, 0);
    mapi_inject(mapi_idx_rmlock_runlock, 0);

    mapi_inject(mapi_idx_kvset_get_ref, 0);
    mapi_inject(mapi_idx_kvset_put_ref, 0);
    mapi_inject(mapi_idx_kvset_get_dgen, 0);

    mapi_inject(mapi_idx_cn_get_maint_wq, 0);

    MOCK_SET(cn, _cn_get_tree);

    mapi_inject(mapi_idx_kvset_iter_create, 0);
    mapi_inject(mapi_idx_kvset_iter_release, 0);
    mapi_inject(mapi_idx_kvset_iter_seek, 0);
    mapi_inject(mapi_idx_kvset_iter_es_get, 0);
    mapi_inject(mapi_idx_kvset_iter_kvset_get, 0);

    MOCK_SET(kvset, _kvset_iter_next_vref);
    MOCK_SET(kvset, _kvset_iter_val_get);

    mapi_inject(mapi_idx_bin_heap_create, 0);
    mapi_inject(mapi_idx_bin_heap_destroy, 0);
    mapi_inject(mapi_idx_bin_heap_prepare, 0);

    MOCK_SET(bin_heap, _bin_heap_peek);
    MOCK_SET(bin_heap, _bin_heap_pop);

    return 0;
}

int
post_test(struct mtf_test_info *lcl_ti)
{
    mapi_inject_clear();
    MOCK_UNSET(cn, _cn_get_tree);
    return 0;
}

int
cmp(const char *expstr, struct kvs_cursor_element *elem)
{
    struct key_obj ko;

    key2kobj(&ko, expstr, strlen(expstr));
    return key_obj_cmp(&elem->kce_kobj, &ko);
}

MTF_BEGIN_UTEST_COLLECTION(cn_tree_cursor_test)

MTF_DEFINE_UTEST_PREPOST(cn_tree_cursor_test, empty, pre_test, post_test)
{
    merr_t err;
    struct cn_cursor cur = {};
    struct cn_tree_node tn;
    struct route_node *rnode;
    const char ekey = 'z';
    struct kvs_cursor_element elem;
    bool eof = false;
    const char *key = "key01";

    tree.ct_route_map = route_map_create(CN_FANOUT_MAX);
    ASSERT_NE(NULL, tree.ct_route_map);

    rnode = route_map_insert(tree.ct_route_map, &tn, &ekey, sizeof(ekey));
    ASSERT_NE(NULL, rnode);

    err = cn_tree_cursor_create(&cur);
    ASSERT_EQ(0, err);

    err = cn_tree_cursor_seek(&cur, key, strlen(key), NULL);
    ASSERT_EQ(0, err);

    err = cn_tree_cursor_read(&cur, &elem, &eof);
    ASSERT_EQ(0, err);
    ASSERT_TRUE(eof);

    cn_tree_cursor_destroy(&cur);

    route_map_delete(tree.ct_route_map, rnode);

    route_map_destroy(tree.ct_route_map);
}

MTF_DEFINE_UTEST_PREPOST(cn_tree_cursor_test, basic, pre_test, post_test)
{
    merr_t err;
    struct cn_cursor cur = {
        .cncur_seqno = 10,
    };
    struct cn_tree_node tn;
    struct route_node *rnode;
    const char ekey = 'z';
    struct kvs_cursor_element elem;
    bool eof = false;
    const char *seek = "key";

    struct kv kv[2];

    tree.ct_route_map = route_map_create(CN_FANOUT_MAX);
    ASSERT_NE(NULL, tree.ct_route_map);

    rnode = route_map_insert(tree.ct_route_map, &tn, &ekey, sizeof(ekey));
    ASSERT_NE(NULL, rnode);

    kv_start();
    kv_add(&kv[0], "key01", 1, VTYPE_UCVAL);
    kv_add(&kv[1], "key02", 1, VTYPE_UCVAL);
    kv_end();

    err = cn_tree_cursor_create(&cur);
    ASSERT_EQ(0, err);

    err = cn_tree_cursor_seek(&cur, seek, strlen(seek), NULL);
    ASSERT_EQ(0, err);

    err = cn_tree_cursor_read(&cur, &elem, &eof);
    ASSERT_EQ(0, err);
    ASSERT_EQ(0, cmp(kv[0].kdata, &elem));
    ASSERT_EQ(0, keycmp(elem.kce_vt.vt_data, elem.kce_vt.vt_xlen, kv[0].kdata, kv[0].klen));
    ASSERT_FALSE(eof);

    err = cn_tree_cursor_read(&cur, &elem, &eof);
    ASSERT_EQ(0, err);
    ASSERT_EQ(0, cmp(kv[1].kdata, &elem));
    ASSERT_EQ(0, keycmp(elem.kce_vt.vt_data, elem.kce_vt.vt_xlen, kv[1].kdata, kv[1].klen));
    ASSERT_FALSE(eof);

    err = cn_tree_cursor_read(&cur, &elem, &eof);
    ASSERT_EQ(0, err);
    ASSERT_TRUE(eof);

    seek = "key02";
    err = cn_tree_cursor_seek(&cur, seek, strlen(seek), NULL);
    ASSERT_EQ(0, err);

    err = cn_tree_cursor_read(&cur, &elem, &eof);
    ASSERT_EQ(0, err);
    ASSERT_EQ(0, cmp(kv[1].kdata, &elem));
    ASSERT_EQ(0, keycmp(elem.kce_vt.vt_data, elem.kce_vt.vt_xlen, kv[1].kdata, kv[1].klen));
    ASSERT_FALSE(eof);

    err = cn_tree_cursor_read(&cur, &elem, &eof);
    ASSERT_EQ(0, err);
    ASSERT_TRUE(eof);

    cn_tree_cursor_destroy(&cur);

    route_map_delete(tree.ct_route_map, rnode);
    route_map_destroy(tree.ct_route_map);
}

MTF_DEFINE_UTEST_PREPOST(cn_tree_cursor_test, dups, pre_test, post_test)
{
    merr_t err;
    struct cn_cursor cur = {
        .cncur_seqno = 10,
    };
    struct cn_tree_node tn;
    struct route_node *rnode;
    const char ekey = 'z';
    struct kvs_cursor_element elem;
    bool eof = false;
    const char *seek = "key02";

    struct kv kv[4];

    kv_start();
    kv_add(&kv[0], "key01", 2, VTYPE_UCVAL);
    kv_add(&kv[1], "key01", 1, VTYPE_UCVAL);
    kv_add(&kv[2], "key02", 2, VTYPE_TOMB);
    kv_add(&kv[3], "key02", 1, VTYPE_UCVAL);
    kv_end();

    tree.ct_route_map = route_map_create(CN_FANOUT_MAX);
    ASSERT_NE(NULL, tree.ct_route_map);

    rnode = route_map_insert(tree.ct_route_map, &tn, &ekey, sizeof(ekey));
    ASSERT_NE(NULL, rnode);

    err = cn_tree_cursor_create(&cur);
    ASSERT_EQ(0, err);

    err = cn_tree_cursor_read(&cur, &elem, &eof);
    ASSERT_EQ(0, err);
    ASSERT_EQ(0, cmp(kv[0].kdata, &elem));
    ASSERT_EQ(0, keycmp(elem.kce_vt.vt_data, elem.kce_vt.vt_xlen, kv[0].kdata, kv[0].klen));
    ASSERT_FALSE(eof);

    err = cn_tree_cursor_read(&cur, &elem, &eof);
    ASSERT_EQ(0, err);
    ASSERT_EQ(0, cmp(kv[2].kdata, &elem));
    ASSERT_TRUE(HSE_CORE_IS_TOMB(elem.kce_vt.vt_data));
    ASSERT_FALSE(eof);

    err = cn_tree_cursor_read(&cur, &elem, &eof);
    ASSERT_EQ(0, err);
    ASSERT_TRUE(eof);

    err = cn_tree_cursor_seek(&cur, seek, strlen(seek), NULL);
    ASSERT_EQ(0, err);

    err = cn_tree_cursor_read(&cur, &elem, &eof);
    ASSERT_EQ(0, err);
    ASSERT_EQ(0, cmp(kv[2].kdata, &elem));
    ASSERT_TRUE(HSE_CORE_IS_TOMB(elem.kce_vt.vt_data));
    ASSERT_FALSE(eof);

    err = cn_tree_cursor_read(&cur, &elem, &eof);
    ASSERT_EQ(0, err);
    ASSERT_TRUE(eof);

    cn_tree_cursor_destroy(&cur);

    route_map_delete(tree.ct_route_map, rnode);
    route_map_destroy(tree.ct_route_map);
}

MTF_DEFINE_UTEST_PREPOST(cn_tree_cursor_test, with_ptomb, pre_test, post_test)
{
    merr_t err;
    const char *pfxstr = "a";
    struct cn_cursor cur = {
        .cncur_seqno = 10,
        .cncur_tree_pfxlen = 2,
        .cncur_pfx = pfxstr,
        .cncur_pfxlen = strlen(pfxstr),
    };
    struct cn_tree_node tn;
    struct route_node *rnode;
    const char ekey = 'z';
    struct kvs_cursor_element elem;
    bool eof = false;

    /* memory for the kv tuples */
    struct kv kv[10];

    /* Ptombs are not passed up the stack, but they will affect future keys.
     */

    kv_start();
    kv_add(&kv[0], "ab", 4, VTYPE_UCVAL); /* Seen */
    kv_add(
        &kv[1], "ab", 4,
        VTYPE_PTOMB); /* Hidden: Not passed up the stack, only affects future keys */
    kv_add(&kv[2], "ab", 1, VTYPE_PTOMB);    /* Hidden: dup pt, first pt takes precendence */
    kv_add(&kv[3], "ab01", 3, VTYPE_UCVAL);  /* Hidden */
    kv_add(&kv[4], "ab02", 5, VTYPE_UCVAL);  /* Seen:   seqno larger than ptomb seqno */
    kv_add(&kv[5], "ab03", 11, VTYPE_UCVAL); /* Hidden: seqno larger than cursor seqno */
    kv_add(&kv[6], "ab03", 3, VTYPE_UCVAL);  /* Hidden */
    kv_add(&kv[7], "ab04", 4, VTYPE_UCVAL);  /* Seen:   pt should NOT hide key */
    kv_add(&kv[8], "ac01", 4, VTYPE_UCVAL);  /* Seen:   Does not match ptomb's pfx */
    kv_add(&kv[9], "bb01", 4, VTYPE_UCVAL);  /* Hidden: Does not match cursor pfx */
    kv_end();

    tree.ct_route_map = route_map_create(CN_FANOUT_MAX);
    ASSERT_NE(NULL, tree.ct_route_map);

    rnode = route_map_insert(tree.ct_route_map, &tn, &ekey, sizeof(ekey));
    ASSERT_NE(NULL, rnode);

    err = cn_tree_cursor_create(&cur);
    ASSERT_EQ(0, err);

    err = cn_tree_cursor_read(&cur, &elem, &eof);
    ASSERT_EQ(0, err);
    ASSERT_EQ(0, cmp("ab", &elem));
    ASSERT_FALSE(eof);

    err = cn_tree_cursor_read(&cur, &elem, &eof);
    ASSERT_EQ(0, err);
    ASSERT_EQ(0, cmp("ab02", &elem));
    ASSERT_FALSE(eof);

    err = cn_tree_cursor_read(&cur, &elem, &eof);
    ASSERT_EQ(0, err);
    ASSERT_EQ(0, cmp("ab04", &elem));
    ASSERT_FALSE(eof);

    err = cn_tree_cursor_read(&cur, &elem, &eof);
    ASSERT_EQ(0, err);
    ASSERT_EQ(0, cmp("ac01", &elem));
    ASSERT_FALSE(eof);

    err = cn_tree_cursor_read(&cur, &elem, &eof);
    ASSERT_EQ(0, err);
    ASSERT_TRUE(eof);

    cn_tree_cursor_destroy(&cur);

    route_map_delete(tree.ct_route_map, rnode);
    route_map_destroy(tree.ct_route_map);
}

/* If two nodes have been joined then the first version of a ptomb isn't always the newest one. */
MTF_DEFINE_UTEST_PREPOST(cn_tree_cursor_test, older_ptomb_first, pre_test, post_test)
{
    struct cn_cursor cur = {
        .cncur_seqno = 10,
        .cncur_tree_pfxlen = 2,
        .cncur_pfx = "a",
        .cncur_pfxlen = 1,
    };
    struct kvs_cursor_element elem;
    struct route_node *rnode;
    struct cn_tree_node tn;
    const char ekey = 'z';
    bool eof = false;
    struct kv kv[7];
    merr_t err;

    kv_start();
    kv_add(&kv[0], "ab", 2, VTYPE_PTOMB);
    kv_add(&kv[1], "ab", 6, VTYPE_PTOMB);
    kv_add(&kv[2], "ab", 11, VTYPE_PTOMB); /* not in the cursor's view */
    kv_add(&kv[3], "ab", 4, VTYPE_PTOMB);
    kv_add(&kv[4], "ab01", 5, VTYPE_UCVAL); /* older than the newest ptomb */
    kv_add(&kv[5], "ab02", 7, VTYPE_UCVAL);
    kv_add(&kv[6], "ac01", 1, VTYPE_UCVAL); /* another prefix */
    kv_end();

    tree.ct_route_map = route_map_create(CN_FANOUT_MAX);
    ASSERT_NE(NULL, tree.ct_route_map);

    rnode = route_map_insert(tree.ct_route_map, &tn, &ekey, sizeof(ekey));
    ASSERT_NE(NULL, rnode);

    err = cn_tree_cursor_create(&cur);
    ASSERT_EQ(0, err);

    err = cn_tree_cursor_read(&cur, &elem, &eof);
    ASSERT_EQ(0, err);
    ASSERT_FALSE(eof);
    ASSERT_EQ(0, cmp("ab02", &elem));

    err = cn_tree_cursor_read(&cur, &elem, &eof);
    ASSERT_EQ(0, err);
    ASSERT_FALSE(eof);
    ASSERT_EQ(0, cmp("ac01", &elem));

    err = cn_tree_cursor_read(&cur, &elem, &eof);
    ASSERT_EQ(0, err);
    ASSERT_TRUE(eof);

    cn_tree_cursor_destroy(&cur);

    route_map_delete(tree.ct_route_map, rnode);
    route_map_destroy(tree.ct_route_map);
}

/* A kvset that ends with an error must not look like one that ends. */
MTF_DEFINE_UTEST_PREPOST(cn_tree_cursor_test, read_error, pre_test, post_test)
{
    const char ekey = 'z';
    struct cn_tree_node tn;
    struct route_node *rnode;

    /* This one needs the real heaps. */
    mapi_inject_unset(mapi_idx_bin_heap_create);
    mapi_inject_unset(mapi_idx_bin_heap_destroy);
    mapi_inject_unset(mapi_idx_bin_heap_prepare);
    MOCK_UNSET(bin_heap, _bin_heap_peek);
    MOCK_UNSET(bin_heap, _bin_heap_pop);

    tree.ct_route_map = route_map_create(CN_FANOUT_MAX);
    ASSERT_NE(NULL, tree.ct_route_map);
    rnode = route_map_insert(tree.ct_route_map, &tn, &ekey, sizeof(ekey));
    ASSERT_NE(NULL, rnode);

    /* The last round is without an error. */
    for (int fail_key = 1; fail_key <= FAILING_KEYC + 1; fail_key++) {
        const bool fails = fail_key <= FAILING_KEYC;
        struct cn_cursor cur = { .cncur_seqno = 10 };
        struct kvs_cursor_element elem;
        bool eof = false;
        merr_t err;
        int keyc;

        memset(&failing, 0, sizeof(failing));
        failing.iter.kvi_es = es_make(failing_next, NULL, NULL);
        failing.enabled = true;
        failing.fail_key = fails ? fail_key : -1;

        ASSERT_EQ(0, cn_tree_cursor_create(&cur));
        ASSERT_EQ(0, cn_tree_cursor_seek(&cur, "key", 3, NULL));

        for (keyc = 0;; keyc++) {
            char expect[32];

            err = cn_tree_cursor_read(&cur, &elem, &eof);
            if (err || eof)
                break;

            snprintf(expect, sizeof(expect), "key%02d", keyc);
            ASSERT_EQ(0, cmp(expect, &elem));
        }
        ASSERT_EQ(fails ? EIO : 0, merr_errno(err));
        ASSERT_EQ(!fails, eof);
        if (fails)
            ASSERT_LE(keyc, fail_key);
        else
            ASSERT_EQ(FAILING_KEYC, keyc);

        /* It does not go away either. */
        if (fails)
            ASSERT_EQ(EIO, merr_errno(cn_tree_cursor_read(&cur, &elem, &eof)));

        cn_tree_cursor_destroy(&cur);
    }
    failing.enabled = false;

    route_map_delete(tree.ct_route_map, rnode);
    route_map_destroy(tree.ct_route_map);
}

MTF_END_UTEST_COLLECTION(cn_tree_cursor_test)
