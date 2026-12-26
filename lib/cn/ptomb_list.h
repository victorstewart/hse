/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2026 The HSE authors
 */

#ifndef HSE_CN_PTOMB_LIST_H
#define HSE_CN_PTOMB_LIST_H

#include <stdbool.h>
#include <stdint.h>

#include <hse/error/merr.h>
#include <hse/util/bin_heap.h>

#include "kv_iterator.h"

struct cn_compaction_work;
struct kvset_builder;

/**
 * struct ptomb_version - a version of a prefix tombstone
 * @pv_seq:  sequence number
 * @pv_dgen: dgen of the kvset it comes from
 */
struct ptomb_version {
    uint64_t pv_seq;
    uint64_t pv_dgen;
};

/**
 * struct ptomb_list - all versions of a prefix tombstone, newest first
 * @pl_verv: vector of versions
 * @pl_verc: number of versions
 * @pl_max:  size of the vector
 *
 * A list that is zeroed out is empty.
 */
struct ptomb_list {
    struct ptomb_version *pl_verv;
    uint pl_verc;
    uint pl_max;
};

/**
 * ptomb_list_add() - add a version, unless the list already has one with this seqno
 */
merr_t
ptomb_list_add(struct ptomb_list *list, uint64_t seq, uint64_t dgen);

/**
 * ptomb_list_merge() - merge the versions of the ptomb on top of a compaction's bin heap
 * @list: list, gets the versions
 * @w:    compaction work
 * @bldr: builder of the new kvset, gets the versions that are still needed
 * @bh:   bin heap with a struct cn_kv_item from each kvset, ordered by cn_kv_item_compare()
 * @item: (in/out) item on top of the bin heap, must be a ptomb
 * @more: (out) whether there is an item left
 * @seq:  (out) older values can be dropped if the horizon permits it for them, too
 *
 * Takes the ptomb of all kvsets off the bin heap.
 *
 * The versions of a key get older from kvset to kvset, but it is not so with ptombs.  When a node is
 * split, then both of the new nodes get all of its ptombs.  A later version of a ptomb only goes to
 * the node that has keys with this prefix, though.  If the nodes are joined then the kvsets of the
 * other one, with nothing but old versions, may come first.
 */
merr_t
ptomb_list_merge(
    struct ptomb_list *list,
    struct cn_compaction_work *w,
    struct kvset_builder *bldr,
    struct bin_heap *bh,
    struct cn_kv_item **item,
    bool *more,
    uint64_t *seq);

/**
 * ptomb_list_free() - free the memory of a list, which is empty then
 */
void
ptomb_list_free(struct ptomb_list *list);

/**
 * cn_kv_item_compare() - order of the bin heap when kvsets are merged
 *
 * All ptombs come before the key that equals their prefix.  Otherwise the bin heap returns equal keys
 * in the order of its element sources, which is from the newest to the oldest kvset.
 */
int
cn_kv_item_compare(const void *a, const void *b);

#endif
