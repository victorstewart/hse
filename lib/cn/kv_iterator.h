/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2015 Micron Technology, Inc.
 */

#ifndef HSE_CN_KV_ITERATOR_H
#define HSE_CN_KV_ITERATOR_H

#include <stdbool.h>

#include <hse/error/merr.h>
#include <hse/ikvdb/tuple.h>
#include <hse/util/bin_heap.h>

/*
 *  The struct kv_iterator_ops definition specifies a generic interface for
 *  iterators over key/value collections, whether they are in c0 or in
 *  cN. There will be at least two different implementation of this interface,
 *  one for c0 and the other for cN.
 */

struct kv_iterator;
struct kvs_mblk_desc;

#define kvset_cursor_es_h2r(handle) container_of(handle, struct kv_iterator, kvi_es)

struct kv_iterator_ops {
    void (*kvi_release)(struct kv_iterator *kvi);
};

/* Context for iterating over values associated with a key.
 * "vctx" is short for "value context".
 *
 * @md is NULL if @kmd is in a buffer whose data has been checked, else it is the mblock
 * that has @kmd, and @kmd_end is the end of the metadata in it.
 */
struct kvset_iter_vctx {
    const void *kmd;
    const void *kmd_end;
    const struct kvs_mblk_desc *md;
    uint64_t dgen;
    size_t off;
    uint nvals;
    uint next;
    bool is_ptomb;
};

struct cn_kv_item {
    struct key_obj kobj;
    struct kvset_iter_vctx vctx;
    struct element_source *src;
};

struct kv_iterator {
    struct kv_iterator_ops *kvi_ops;
    struct kvs_rparams *kvi_rparams;
    bool kvi_eof;
    merr_t kvi_err; /* why kvi_es ended, 0 if there are no more keys */
    struct element_source kvi_es;
    struct cn_kv_item kvi_kv;
};

static inline void
kv_iterator_release(struct kv_iterator **kvi)
{
    if (*kvi) {
        if ((*kvi)->kvi_ops->kvi_release)
            (*kvi)->kvi_ops->kvi_release(*kvi);
        *kvi = NULL;
    }
}

/* An iterator that fails ends like one that has no more keys.  Whoever merges iterators must thus
 * ask for errors after each step that may advance them.  Otherwise the keys that could not be read
 * would silently be missing.
 */
static inline merr_t
kv_iterator_errors(struct kv_iterator **iterv, uint iterc)
{
    for (uint i = 0; i < iterc; i++) {
        if (iterv[i]->kvi_err)
            return iterv[i]->kvi_err;
    }

    return 0;
}

#endif
