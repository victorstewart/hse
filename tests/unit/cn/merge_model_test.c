/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2026 The HSE authors
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <hse/ikvdb/kvs_rparams.h>
#include <hse/ikvdb/kvset_builder.h>
#include <hse/ikvdb/limits.h>
#include <hse/ikvdb/tuple.h>

#include <hse/test/mock/api.h>
#include <hse/test/mock/mock_kvset_builder.h>
#include <hse/test/mtf/framework.h>

#include "cn/cn_tree.h"
#include "cn/cn_tree_compact.h"
#include "cn/kcompact.h"
#include "cn/kv_iterator.h"
#include "cn/kvcompact.h"
#include "cn/kvset.h"
#include "cn/spill.h"

/* Merges random kvsets by spill, k-compaction and kv-compaction.  Whoever may still read afterwards
 * must see in the outputs exactly what the inputs contained.
 */

#define ITERATIONS 40000
#define PFXLEN     3
#define KEYC       12
#define KVSETC     4 /* kvsets to merge */
#define SEQC       12
#define NODEC      3

/* In their order.  Some keys equal a prefix, some are shorter than a prefix. */
static const char * const keyv[KEYC] = { "a",   "a_1",   "a_1.1", "a_1.2", "a_1.3", "a_1.4",
                                         "a_2", "a_2.1", "a_2.2", "a_2.3", "b",     "b_1.1" };

enum { TOMB = -1, NONE = 0 }; /* anything else is a value */

struct version {
    uint64_t seq;
    int32_t val;
};

struct versions {
    struct version v[2 * SEQC]; /* newest first */
    uint c;
};

struct kvset {
    struct versions key[KEYC];
    struct versions pt[KEYC]; /* indexed by the key that equals the prefix */
};

struct iter {
    struct kv_iterator kvi;
    const struct kvset *ks;
    uint64_t dgen;
    int pos; /* there are two per key: its ptomb and itself */
};

static struct kvset inv[KVSETC], older, *out, outv[NODEC];
static int32_t valuev[KVSETC * SEQC * KEYC + 1];
static struct versions add_key, add_pt;
static const char *problem;
static unsigned int seed;

static int
rnd(const int n)
{
    return rand_r(&seed) % n;
}

static int
key_index(const char *key, const size_t klen)
{
    for (int i = 0; i < KEYC; i++) {
        if (strlen(keyv[i]) == klen && !memcmp(key, keyv[i], klen))
            return i;
    }

    return -1;
}

static bool
is_prefix(const int pfx, const int key)
{
    return strlen(keyv[pfx]) == PFXLEN && !strncmp(keyv[pfx], keyv[key], PFXLEN);
}

/* Find the newest version in a view */
static struct version
newest(const struct versions *vv, const uint64_t view, struct version best)
{
    for (uint i = 0; i < vv->c; i++) {
        if (vv->v[i].seq <= view && vv->v[i].seq > best.seq)
            return vv->v[i];
    }

    return best;
}

/* Read a key from some kvsets */
static int32_t
get(const struct kvset * const *ksv, const int ksc, const int key, const uint64_t view)
{
    struct version val = { 0, NONE }, pt = { 0, NONE };

    for (int i = 0; i < ksc; i++) {
        val = newest(&ksv[i]->key[key], view, val);

        for (int pfx = 0; pfx < KEYC; pfx++) {
            if (is_prefix(pfx, key))
                pt = newest(&ksv[i]->pt[pfx], view, pt);
        }
    }

    /* The prefix deletes of a transaction precede its puts. */
    return val.val == TOMB || val.seq < pt.seq ? NONE : val.val;
}

static void
add(struct versions *vv, const uint64_t seq, const int32_t val)
{
    memmove(vv->v + 1, vv->v, vv->c * sizeof(vv->v[0]));
    vv->v[0].seq = seq;
    vv->v[0].val = val;
    vv->c++;
}

/* Add some transactions, that is changes with the same number. */
static uint64_t
kvset_fill(struct kvset *ks, uint64_t seq, const int seqc, int32_t *val)
{
    memset(ks, 0, sizeof(*ks));

    for (int i = 0; i < seqc; i++) {
        seq++;

        /* There are no empty kvsets. */
        if (i == 0)
            add(&ks->key[rnd(KEYC)], seq++, ++*val);

        for (int key = 0; key < KEYC; key++) {
            const int what = rnd(16);

            if (what < 3)
                add(&ks->key[key], seq, ++*val);
            else if (what < 5)
                add(&ks->key[key], seq, TOMB);
            else if (what < 7 && strlen(keyv[key]) == PFXLEN)
                add(&ks->pt[key], seq, TOMB);
        }
    }

    return seq;
}

/* A change may get into two kvsets, if it is of the last transaction in the older one. */
static void
duplicate(struct versions *vv, const struct versions *older, const uint64_t last)
{
    if (older->c > 0 && older->v[0].seq == last && rnd(2))
        vv->v[vv->c++] = older->v[0];
}

/* When a node is split, both nodes get all of its ptombs.  Once they have been joined again, a newer
 * kvset may contain old versions of a ptomb that an older one has, too, but not the versions between
 * them.
 */
static void
add_strays(struct versions *vv, const struct versions *older)
{
    for (uint i = 0; i < older->c; i++) {
        uint pos = 0;

        while (pos < vv->c && vv->v[pos].seq > older->v[i].seq)
            pos++;

        if ((pos < vv->c && vv->v[pos].seq == older->v[i].seq) || vv->c == NELEM(vv->v) || rnd(2))
            continue;

        memmove(vv->v + pos + 1, vv->v + pos, (vv->c - pos) * sizeof(vv->v[0]));
        vv->v[pos] = older->v[i];
        vv->c++;
    }
}

/* Does one of the kvsets contain all of the versions? */
static bool
contained(const struct versions *vv, const int key, const bool is_ptomb, const int ksc)
{
    for (uint i = 0; i < vv->c; i++) {
        bool found = false;

        for (int k = 0; k < ksc && !found; k++) {
            const struct versions * const in = is_ptomb ? &inv[k].pt[key] : &inv[k].key[key];

            for (uint j = 0; j < in->c && !found; j++)
                found = in->v[j].seq == vv->v[i].seq && in->v[j].val == vv->v[i].val;
        }

        if (!found)
            return false;
    }

    return true;
}

/* Nobody needs more than the newest one of the versions that aren't newer than the horizon.  If it is
 * a tombstone then not even this one is needed, provided that there are no older kvsets.
 */
static bool
minimal(const struct versions *vv, const uint64_t horizon, const bool drop_tombs)
{
    const struct version * const last = vv->v + vv->c - 1;

    if (vv->c > 1 && last[-1].seq <= horizon)
        return false;

    return !vv->c || last->seq > horizon || last->val != TOMB || !drop_tombs;
}

static bool
iter_next(struct element_source *es, void **element)
{
    struct kv_iterator * const kvi = kvset_cursor_es_h2r(es);
    struct iter * const iter = container_of(kvi, struct iter, kvi);
    struct cn_kv_item * const item = &kvi->kvi_kv;

    for (; iter->pos < 2 * KEYC; iter->pos++) {
        const int key = iter->pos / 2;
        const bool is_ptomb = iter->pos % 2 == 0;
        const struct versions * const vv = is_ptomb ? &iter->ks->pt[key] : &iter->ks->key[key];

        if (vv->c > 0) {
            memset(&item->kobj, 0, sizeof(item->kobj));
            item->kobj.ko_sfx = keyv[key];
            item->kobj.ko_sfx_len = strlen(keyv[key]);
            memset(&item->vctx, 0, sizeof(item->vctx));
            item->vctx.kmd = vv;
            item->vctx.dgen = iter->dgen;
            item->vctx.is_ptomb = is_ptomb;
            item->src = es;
            *element = item;
            iter->pos++;
            return true;
        }
    }

    kvi->kvi_eof = true;
    *element = NULL;

    return false;
}

static bool
_kvset_iter_next_vref(
    struct kv_iterator *kvi,
    struct kvset_iter_vctx *vc,
    uint64_t *seq,
    enum kmd_vtype *vtype,
    uint *vbidx,
    uint *vboff,
    const void **vdata,
    uint *vlen,
    uint *complen)
{
    const struct versions * const vv = vc->kmd;
    const struct version *v = vv->v + vc->next;

    if (vc->next >= vv->c)
        return false;

    vc->next++;
    *seq = v->seq;
    *vbidx = *vboff = *complen = 0;
    *vdata = NULL;
    *vlen = 0;

    if (vc->is_ptomb) {
        *vtype = VTYPE_PTOMB;
    } else if (v->val == TOMB) {
        *vtype = VTYPE_TOMB;
    } else {
        *vtype = VTYPE_IVAL;
        *vdata = valuev + v->val;
        *vlen = sizeof(valuev[0]);
    }

    return true;
}

static merr_t
_kvset_iter_val_get(
    struct kv_iterator *kvi,
    struct kvset_iter_vctx *vc,
    enum kmd_vtype vtype,
    uint vbidx,
    uint vboff,
    const void **vdata,
    uint *vlen,
    uint *complen)
{
    if (vtype == VTYPE_PTOMB)
        *vdata = HSE_CORE_TOMB_PFX;
    else if (vtype == VTYPE_TOMB)
        *vdata = HSE_CORE_TOMB_REG;

    return 0;
}

static void
builder_add(const bool is_ptomb, const uint64_t seq, const int32_t val)
{
    struct versions * const vv = is_ptomb ? &add_pt : &add_key;

    if (vv->c > 0 && vv->v[vv->c - 1].seq <= seq)
        problem = "versions are out of order";

    if (vv->c == NELEM(vv->v)) {
        problem = "too many versions";
        return;
    }

    vv->v[vv->c].seq = seq;
    vv->v[vv->c].val = val;
    vv->c++;
}

static merr_t
_kvset_builder_add_val(
    struct kvset_builder *self,
    const struct key_obj *kobj,
    const void *vdata,
    uint vlen,
    uint64_t seq,
    uint complen)
{
    if (HSE_CORE_IS_TOMB(vdata))
        builder_add(HSE_CORE_IS_PTOMB(vdata), seq, TOMB);
    else
        builder_add(false, seq, *(const int32_t *)vdata);

    return 0;
}

static merr_t
_kvset_builder_add_nonval(struct kvset_builder *self, uint64_t seq, enum kmd_vtype vtype)
{
    builder_add(vtype == VTYPE_PTOMB, seq, TOMB);

    return 0;
}

static merr_t
_kvset_builder_add_key(struct kvset_builder *self, const struct key_obj *kobj)
{
    char buf[16];
    uint klen;
    int key;

    key_obj_copy(buf, sizeof(buf), &klen, kobj);
    key = key_index(buf, klen);
    if (key < 0) {
        problem = "unknown key";
        return 0;
    }

    for (int i = key; i < KEYC; i++) {
        if (out->key[i].c || (out->pt[i].c && i > key) || (out->pt[i].c && add_pt.c))
            problem = "keys are out of order";
    }

    out->key[key] = add_key;
    if (add_pt.c > 0)
        out->pt[key] = add_pt;

    memset(&add_key, 0, sizeof(add_key));
    memset(&add_pt, 0, sizeof(add_pt));

    return 0;
}

static int
test_pre(struct mtf_test_info *info)
{
    for (int i = 0; i < NELEM(valuev); i++)
        valuev[i] = i;

    mock_kvset_builder_set();

    mapi_inject_unset(mapi_idx_kvset_builder_add_key);
    mapi_inject_unset(mapi_idx_kvset_builder_add_val);
    mapi_inject_unset(mapi_idx_kvset_builder_add_nonval);
    MOCK_SET(kvset_builder, _kvset_builder_add_key);
    MOCK_SET(kvset_builder, _kvset_builder_add_val);
    MOCK_SET(kvset_builder, _kvset_builder_add_nonval);
    MOCK_SET(kvset, _kvset_iter_next_vref);
    MOCK_SET(kvset, _kvset_iter_val_get);

    mapi_inject_ptr(mapi_idx_cn_tree_get_cn, NULL);
    mapi_inject(mapi_idx_kvset_builder_set_merge_stats, 0);
    mapi_inject(mapi_idx_cndb_kvsetid_mint, 1);
    mapi_inject(mapi_idx_cn_tree_get_cndb, 0);

    return 0;
}

static void
kvset_print(const char *name, const struct kvset *ks)
{
    fprintf(stderr, "%s:\n", name);

    for (int i = 0; i < 2 * KEYC; i++) {
        const struct versions * const vv = i % 2 ? &ks->key[i / 2] : &ks->pt[i / 2];

        if (vv->c > 0) {
            fprintf(stderr, "    %s%s", keyv[i / 2], i % 2 ? "" : "*");
            for (uint j = 0; j < vv->c; j++)
                fprintf(stderr, " %lu:%d", (ulong)vv->v[j].seq, vv->v[j].val);
            fprintf(stderr, "\n");
        }
    }
}

static bool
run(const enum cn_action action, const unsigned int first_seed)
{
    struct kvs_rparams rp = kvs_rparams_defaults();
    struct cn_tree_node *output_nodev[1] = { NULL };
    struct kvset_mblocks mblocks = { 0 };
    struct cn_compaction_work w = { 0 };
    struct kv_iterator *kviv[KVSETC];
    struct iter iterv[KVSETC];
    const struct kvset *beforev[KVSETC + 1], *afterv[KVSETC + 2];
    uint64_t kvsetid, seq = 0;
    int kvsetc, nodec = 1, edgev[NODEC] = { KEYC - 1 }, hasv[NODEC] = { 0 };
    atomic_int cancel = 0;
    int32_t val = 0;
    bool with_older;
    merr_t err = 0;

    seed = first_seed;
    problem = NULL;
    memset(outv, 0, sizeof(outv));

    /* What the node to which the output belongs already contains.  If that is nothing then
     * tombstones may be dropped, though a spill doesn't.
     */
    with_older = action == CN_ACTION_SPILL || rnd(2);
    seq = kvset_fill(&older, seq, with_older ? rnd(3) : 0, &val);

    /* Newest first */
    kvsetc = 1 + rnd(KVSETC);
    for (int i = kvsetc - 1; i >= 0; i--) {
        const uint64_t last = seq;

        seq = kvset_fill(&inv[i], seq, 1 + rnd(3), &val);
        for (int key = 0; key < KEYC && i < kvsetc - 1; key++) {
            duplicate(&inv[i].key[key], &inv[i + 1].key[key], last);
#ifdef NDEBUG
            /* That isn't supposed to happen, but must do no harm. */
            duplicate(&inv[i].pt[key], &inv[i + 1].pt[key], last);
#endif
        }

        memset(&iterv[i], 0, sizeof(iterv[i]));
        iterv[i].ks = &inv[i];
        iterv[i].dgen = 10 + kvsetc - i;
        iterv[i].kvi.kvi_es = es_make(iter_next, NULL, NULL);
        kviv[i] = &iterv[i].kvi;
        beforev[i] = &inv[i];
    }
    beforev[kvsetc] = &older;

    if (action != CN_ACTION_SPILL && rnd(2)) {
        for (int i = 0; i < kvsetc - 1; i++) {
            for (int key = 0; key < KEYC; key++)
                add_strays(&inv[i].pt[key], &inv[i + 1 + rnd(kvsetc - 1 - i)].pt[key]);
        }
    }

    w.cw_action = action;
    w.cw_rp = &rp;
    w.cw_pfx_len = PFXLEN;
    w.cw_horizon = rnd(seq + 2);
    w.cw_kvset_cnt = kvsetc;
    w.cw_inputv = kviv;
    w.cw_cancel_request = &cancel;
    w.cw_drop_tombs = !with_older;
    w.cw_outv = &mblocks;
    w.cw_output_nodev = output_nodev;
    w.cw_kvsetidv = &kvsetid;

    if (action == CN_ACTION_SPILL) {
        struct spillctx *sctx;
        int edge = -1;

        /* An earlier attempt may have got to some node with less kvsets. */
        const int attempt = rnd(2) ? rnd(NODEC) : -1, attempt_kvsetc = 1 + rnd(kvsetc);

        nodec = NODEC;
        for (int i = 0; i < NODEC; i++) {
            const int left = KEYC - 1 - edge - (NODEC - 1 - i);

            edge += i == NODEC - 1 ? left : 1 + rnd(left);
            edgev[i] = edge;
            hasv[i] = i <= attempt ? attempt_kvsetc : 0;
        }

        err = cn_spill_create(&w, &sctx);
        for (int i = 0; i < NODEC && !err; i++) {
            struct subspill ss;

            out = &outv[i];
            err = cn_subspill(
                &ss, sctx, NULL, hasv[i] ? 10 + hasv[i] : 0,
                i == NODEC - 1 ? "zzz" : keyv[edgev[i]],
                i == NODEC - 1 ? 3 : strlen(keyv[edgev[i]]));

            /* Otherwise the output would be thrown away. */
            for (int key = 0; key < KEYC && !ss.ss_added; key++) {
                if (out->key[key].c || out->pt[key].c)
                    problem = "ss_added is false";
            }
        }
        cn_spill_destroy(sctx);
    } else {
        out = &outv[0];
        err = action == CN_ACTION_COMPACT_K ? cn_kcompact(&w) : cn_kvcompact(&w);
    }

    if (err)
        problem = "failed";

    if (add_key.c || add_pt.c)
        problem = "values without a key";

    for (int key = 0, node = 0; key < KEYC && !problem; key++) {
        int afterc = 0;

        if (key > edgev[node])
            node++;

        /* The nodes contain disjoint ranges of keys, and get only what they don't have. */
        for (int i = 0; i < nodec; i++) {
            if (i != node && outv[i].key[key].c)
                problem = "key is in the wrong node";

            if (!contained(&outv[i].key[key], key, false, kvsetc - hasv[i]) ||
                !contained(&outv[i].pt[key], key, true, kvsetc - hasv[i]))
                problem = "version is from nowhere, or the node has it already";

            if (!minimal(&outv[i].key[key], w.cw_horizon, w.cw_drop_tombs) ||
                !minimal(&outv[i].pt[key], w.cw_horizon, w.cw_drop_tombs))
                problem = "output contains garbage";
        }

        afterv[afterc++] = &outv[node];
        for (int i = kvsetc - hasv[node]; i < kvsetc; i++)
            afterv[afterc++] = &inv[i];
        afterv[afterc++] = &older;

        /* Nobody has a view before the horizon. */
        for (uint64_t view = w.cw_horizon; view <= seq + 1; view++) {
            const int32_t before = get(beforev, kvsetc + 1, key, view);
            const int32_t after = get(afterv, afterc, key, view);

            if (before != after) {
                fprintf(
                    stderr, "%s in view %lu: %d instead of %d\n", keyv[key], (ulong)view, after,
                    before);
                problem = "wrong value";
                break;
            }
        }
    }

    if (problem) {
        fprintf(
            stderr, "seed %u: %s, horizon %lu, drop tombstones %d\n", first_seed, problem,
            (ulong)w.cw_horizon, w.cw_drop_tombs);
        for (int i = 0; i < kvsetc; i++)
            kvset_print("input", &inv[i]);
        kvset_print("older", &older);
        for (int i = 0; i < nodec; i++) {
            fprintf(stderr, "up to %s, has the oldest %d inputs: ", keyv[edgev[i]], hasv[i]);
            kvset_print("output", &outv[i]);
        }
    }

    return !problem;
}

MTF_BEGIN_UTEST_COLLECTION(merge_model_test);

MTF_DEFINE_UTEST_PRE(merge_model_test, spill, test_pre)
{
    for (unsigned int i = 1; i <= ITERATIONS; i++)
        ASSERT_TRUE(run(CN_ACTION_SPILL, i));
}

MTF_DEFINE_UTEST_PRE(merge_model_test, kcompact, test_pre)
{
    for (unsigned int i = 1; i <= ITERATIONS; i++)
        ASSERT_TRUE(run(CN_ACTION_COMPACT_K, i));
}

MTF_DEFINE_UTEST_PRE(merge_model_test, kvcompact, test_pre)
{
    for (unsigned int i = 1; i <= ITERATIONS; i++)
        ASSERT_TRUE(run(CN_ACTION_COMPACT_KV, i));
}

MTF_END_UTEST_COLLECTION(merge_model_test)
