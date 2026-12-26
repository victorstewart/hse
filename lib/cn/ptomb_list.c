/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2026 The HSE authors
 */

#include <stdlib.h>
#include <string.h>

#include <hse/ikvdb/kvset_builder.h>
#include <hse/ikvdb/tuple.h>
#include <hse/util/assert.h>
#include <hse/util/event_counter.h>
#include <hse/util/key_util.h>

#include "cn_metrics.h"
#include "cn_tree_compact.h"
#include "kvset.h"
#include "ptomb_list.h"

merr_t
ptomb_list_add(struct ptomb_list *list, const uint64_t seq, const uint64_t dgen)
{
    uint i;

    if (list->pl_verc == list->pl_max) {
        const uint max = list->pl_max ? list->pl_max * 2 : 16;
        void *mem;

        mem = realloc(list->pl_verv, max * sizeof(*list->pl_verv));
        if (ev(!mem))
            return merr(ENOMEM);

        list->pl_verv = mem;
        list->pl_max = max;
    }

    /* It usually is the oldest one so far. */
    for (i = list->pl_verc; i > 0 && list->pl_verv[i - 1].pv_seq <= seq; i--) {
        if (list->pl_verv[i - 1].pv_seq == seq)
            return 0;
    }

    memmove(list->pl_verv + i + 1, list->pl_verv + i, (list->pl_verc - i) * sizeof(*list->pl_verv));
    list->pl_verv[i].pv_seq = seq;
    list->pl_verv[i].pv_dgen = dgen;
    list->pl_verc++;

    return 0;
}

merr_t
ptomb_list_merge(
    struct ptomb_list *list,
    struct cn_compaction_work *w,
    struct kvset_builder *bldr,
    struct bin_heap *bh,
    struct cn_kv_item **item,
    bool *more,
    uint64_t *seq)
{
    struct cn_merge_stats * const stats = &w->cw_stats;
    const struct key_obj kobj = (*item)->kobj;
    bool added = false;
    merr_t err;

    assert((*item)->vctx.is_ptomb);
    assert(!w->cw_pfx_len || w->cw_pfx_len == key_obj_len(&kobj));

    list->pl_verc = 0;
    *seq = 0;

    do {
        struct kv_iterator * const iter = kvset_cursor_es_h2r((*item)->src);
        uint vbidx, vboff, vlen, complen;
        enum kmd_vtype vtype;
        const void *vdata;
        uint64_t vseq;

        while (kvset_iter_next_vref(
            iter, &(*item)->vctx, &vseq, &vtype, &vbidx, &vboff, &vdata, &vlen, &complen))
        {
            err = ptomb_list_add(list, vseq, (*item)->vctx.dgen);
            if (err)
                return err;
        }

        /* The item is part of the iterator, thus get the next one only after pop(). */
        bin_heap_pop(bh, NULL);
        if (ev(iter->kvi_err))
            return iter->kvi_err;

        *more = bin_heap_peek(bh, (void **)item);
        if (*more) {
            stats->ms_keys_in++;
            stats->ms_key_bytes_in += key_obj_len(&(*item)->kobj);
        }
    } while (*more && (*item)->vctx.is_ptomb && key_obj_cmp(&(*item)->kobj, &kobj) == 0);

    /* Nobody needs more than the newest one of the versions that aren't newer than the horizon.  Not
     * even this one is needed if there are no older kvsets.
     */
    for (uint i = 0; i < list->pl_verc && !*seq; i++) {
        const uint64_t vseq = list->pl_verv[i].pv_seq;

        if (vseq <= w->cw_horizon) {
            *seq = vseq;
            if (w->cw_drop_tombs)
                break;
        }

        err = kvset_builder_add_val(bldr, &kobj, HSE_CORE_TOMB_PFX, 0, vseq, 0);
        if (ev(err))
            return err;

        added = true;
    }

    if (added) {
        err = kvset_builder_add_key(bldr, &kobj);
        if (ev(err))
            return err;

        stats->ms_keys_out++;
        stats->ms_key_bytes_out += key_obj_len(&kobj);
    }

    return 0;
}

void
ptomb_list_free(struct ptomb_list *list)
{
    free(list->pl_verv);
    memset(list, 0, sizeof(*list));
}

int
cn_kv_item_compare(const void *a, const void *b)
{
    const struct cn_kv_item *item_a = a;
    const struct cn_kv_item *item_b = b;
    int rc;

    rc = key_obj_cmp(&item_a->kobj, &item_b->kobj);

    return rc ? rc : item_b->vctx.is_ptomb - item_a->vctx.is_ptomb;
}
