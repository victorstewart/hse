/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2015 Micron Technology, Inc.
 */

#include <stdint.h>
#include <stdlib.h>

#include <sys/mman.h>

#include <hse/limits.h>

#include <hse/ikvdb/omf_kmd.h>
#include <hse/ikvdb/tuple.h>
#include <hse/util/alloc.h>
#include <hse/util/atomic.h>
#include <hse/util/compiler.h>
#include <hse/util/event_counter.h>
#include <hse/util/keycmp.h>
#include <hse/util/page.h>
#include <hse/util/platform.h>
#include <hse/util/slab.h>

#include "kblock_reader.h"
#include "kvs_mblk_desc.h"
#include "kvset.h"
#include "omf.h"
#include "wbt_internal.h"

#define MTF_MOCK_IMPL_wbt_reader
#include "wbt_reader.h"

/*
 * This file should contain no wbt omf specific code.
 */

static struct kmem_cache *wbti_cache HSE_READ_MOSTLY;

void
wbt_read_kmd_vref(
    const void *kmd,
    struct vgmap *vgmap,
    size_t *off,
    uint64_t *seq,
    struct kvs_vtuple_ref *vref)
{
    enum kmd_vtype vtype;
    uint vbidx = 0;
    uint vboff = 0;
    uint vlen = 0;
    uint complen = 0;
    const void *vdata = 0;

    kmd_type_seq(kmd, off, &vtype, seq);

    switch (vtype) {
    case VTYPE_UCVAL:
        kmd_val(kmd, off, &vbidx, &vboff, &vlen);
        /* assert no truncation */
        assert(vbidx <= UINT16_MAX);
        assert(vboff <= UINT32_MAX);
        assert(vlen <= UINT32_MAX);
        vref->vb.vr_index = vbidx;
        vref->vb.vr_off = vboff;
        vref->vb.vr_len = vlen;
        vref->vb.vr_complen = 0;
        break;
    case VTYPE_CVAL:
        kmd_cval(kmd, off, &vbidx, &vboff, &vlen, &complen);
        /* assert no truncation */
        assert(vbidx <= UINT16_MAX);
        assert(vboff <= UINT32_MAX);
        assert(vlen <= UINT32_MAX);
        assert(complen <= UINT32_MAX);
        vref->vb.vr_index = vbidx;
        vref->vb.vr_off = vboff;
        vref->vb.vr_len = vlen;
        vref->vb.vr_complen = complen;
        break;
    case VTYPE_IVAL:
        kmd_ival(kmd, off, &vdata, &vlen);
        /* assert no truncation */
        assert(vlen <= UINT32_MAX);
        vref->vi.vr_data = vdata;
        vref->vi.vr_len = vlen;
        break;
    case VTYPE_ZVAL:
    case VTYPE_TOMB:
    case VTYPE_PTOMB:
        break;
    }

    if ((vtype == VTYPE_UCVAL || vtype == VTYPE_CVAL) && vgmap) {
        merr_t err;

        err = vgmap_vbidx_src2out(vgmap, vref->vb.vr_index, &vref->vb.vr_index);
        if (err)
            abort();
    }

    vref->vr_type = vtype;
}

static HSE_ALWAYS_INLINE const struct wbt_node_hdr_omf *
wbtr_node_addr(const struct kvs_mblk_desc *md, const struct wbt_desc *wbd, uint32_t node_num)
{
    assert(node_num < wbd->wbd_n_pages);

    return md->map_base + (wbd->wbd_first_page + node_num) * PAGE_SIZE;
}

/* Get a node, and check that its data is good.
 */
static HSE_ALWAYS_INLINE merr_t
wbtr_node_get(
    const struct kvs_mblk_desc *md,
    const struct wbt_desc *wbd,
    uint32_t node_num,
    const struct wbt_node_hdr_omf **node)
{
    *node = wbtr_node_addr(md, wbd, node_num);

    return mblk_check(md, *node, PAGE_SIZE);
}

static HSE_ALWAYS_INLINE const void *
wbtr_kmd_base(const struct kvs_mblk_desc *md, const struct wbt_desc *wbd)
{
    return md->map_base + PAGE_SIZE * (wbd->wbd_first_page + wbd->wbd_root + 1);
}

const void *
wbtr_kmd_end(const struct kvs_mblk_desc *md, const struct wbt_desc *wbd)
{
    return wbtr_kmd_base(md, wbd) + PAGE_SIZE * wbd->wbd_kmd_pgc;
}

/* The iterator has no more keys after an error.
 */
static bool
wbti_fail(struct wbti *self, merr_t err)
{
    self->err = err;
    self->node_idx = NODE_EOF;

    return false;
}

static bool
wbti_get_page(struct wbti *self, uint32_t node_idx)
{
    const struct wbt_node_hdr_omf *node;
    merr_t err;

    assert(node_idx != self->node_idx || self->node == NULL);

    err = wbtr_node_get(self->md, self->wbd, node_idx, &node);
    if (ev(err))
        return wbti_fail(self, err);

    assert(omf_wbn_magic(node) == WBT_LFE_NODE_MAGIC);

    self->node = node;
    self->lfe_idx = -1;
    self->node_idx = node_idx;

    return true;
}

/* Return the child of internal node @node that leads to the given key.
 */
static HSE_ALWAYS_INLINE int
wbt_ine_child(const struct wbt_node_hdr_omf *node, const void *kt_data, uint kt_len)
{
    const struct wbt_ine_omf *ine;
    const void *node_pfx, *kdata;
    uint node_pfx_len, klen, cmplen;
    int first, last, j, cmp;

    first = 0;
    last = omf_wbn_num_keys(node) - 1;

    wbt_node_pfx(node, &node_pfx, &node_pfx_len);

    /* Check if key's prefix lies within this node's range.
     * If the prefix doesn't match, redirect to
     *  1. first's child if key's pfx is smaller than the node's
     *  2. last's child if key's pfx is larger than the node's
     */
    cmplen = min_t(uint, node_pfx_len, kt_len);
    cmp = keycmp(kt_data, cmplen, node_pfx, cmplen);
    if (cmp) {
        if (cmp > 0)
            first = last + 1; /* go right */

        goto navigate;
    }

    /* prefetch first node in binary search */
    __builtin_prefetch(wbt_ine(node, (first + last) / 2));

    /* binary search over key suffixes in node to find
     * the child edge to follow
     */
    while (first <= last) {
        j = (first + last) / 2;
        ine = wbt_ine(node, j);
        wbt_ine_key(node, ine, &kdata, &klen);

        cmp = keycmp(kt_data + cmplen, kt_len - cmplen, kdata, klen);
        if (cmp < 0)
            last = j - 1; /* kt_data < kdata */
        else if (cmp > 0)
            first = j + 1; /* kt_data > kdata */
        else {
            first = j; /* kt_data == kdata */
            break;
        }
    }

navigate:
    /* follow edge indicated by 'first' */
    assert(first <= omf_wbn_num_keys(node));

    return omf_ine_left_child(wbt_ine(node, first));
}

/* Find the leaf node for the given key, and check it.
 */
static merr_t
wbtr_seek_page(
    const struct kvs_mblk_desc *md,
    const struct wbt_desc *wbd,
    const void *kt_data,
    uint kt_len,
    int *leaf)
{
    const struct wbt_node_hdr_omf *node;
    int node_num;
    merr_t err;

    /* search from root */
    node_num = wbd->wbd_root;

    /* prefetch root node header */
    __builtin_prefetch(wbtr_node_addr(md, wbd, node_num));

    err = wbtr_node_get(md, wbd, node_num, &node);
    if (ev(err))
        return err;

    while (omf_wbn_magic(node) == WBT_INE_NODE_MAGIC) {
        const int child = wbt_ine_child(node, kt_data, kt_len);

        assert(child < node_num);
        node_num = child;

        __builtin_prefetch(wbtr_node_addr(md, wbd, node_num));

        err = wbtr_node_get(md, wbd, node_num, &node);
        if (ev(err))
            return err;
    }

    *leaf = node_num;

    return 0;
}

/*
 * Actions after prefix compare:
 *
 * Definitions.
 * sfx_search:  Whether or not to perform a binary search over the key suffixes
 *              in the node.
 * position:    Where to position the iterator at the end of this call.
 * node_pfx_len: length of the node's lcp.
 * klen:        key length
 * cmp:         Whether key is less than (-1), greater than (+1) or equal (0)
 *              to the node prefix. Comparing the first n bytes, where n is
 *              min(klen, node_pfx_len).
 * start:       Beginning of the node.
 * first:       Wherever 'first' points after a suffix search.
 *
 * case 1: this is a cursor create (positioning prefix).
 *
 * case 1.1: klen < node_pfx_len
 *             +-----+------------+----------+
 *             | cmp | sfx_search | position |
 *             +-----+------------+----------+
 *             |  0  |    No      |  start   |
 *             | -1  |    No      |  EOF     |
 *             | +1  |    No      |  EOF     |
 *             +-----+------------+----------+
 *
 * case 1.2: klen >= node_pfx_len
 *             +-----+------------+----------+
 *             | cmp | sfx_search | position |
 *             +-----+------------+----------+
 *             |  0  |   Yes      |  first-1 |
 *             | -1  |    No      |  EOF     |
 *             | +1  |    No      |  EOF     |
 *             +-----+------------+----------+
 *
 * case 2: this is a cursor seek.
 *
 * case 2.1: klen < node_pfx_len
 *             +-----+------------+----------+
 *             | cmp | sfx_search | position |
 *             +-----+------------+----------+
 *             |  0  |    No      |  start   |
 *             | -1  |    No      |  start   |
 *             | +1  |    No      |  EOF     |
 *             +-----+------------+----------+
 *
 * case 2.2: klen >= node_pfx_len
 *             +-----+------------+----------+
 *             | cmp | sfx_search | position |
 *             +-----+------------+----------+
 *             |  0  |   Yes      |  first-1 |
 *             | -1  |    No      |  start   |
 *             | +1  |    No      |  EOF     |
 *             +-----+------------+----------+
 */
static bool
wbti_seek_fwd(struct wbti *self, struct kvs_ktuple *kt)
{
    const struct wbt_node_hdr_omf *node;
    int j, cmp, node_num;
    int first, last, lfe_eof;
    const void *kdata, *kt_data;
    uint klen, kt_len, cmplen;
    const struct wbt_lfe_omf *lfe;
    merr_t err;

    bool create = kt->kt_len < 0;
    bool sfx_search;

    const void *node_pfx;
    uint node_pfx_len;

    if (self->node_idx == NODE_EOF)
        return false;

    kt_data = kt->kt_data;
    kt_len = abs(kt->kt_len);

    err = wbtr_seek_page(self->md, self->wbd, kt_data, kt_len, &node_num);
    if (ev(err))
        return wbti_fail(self, err);

    if (!wbti_get_page(self, node_num))
        return false;

    node = self->node;

    /* at leaf */
    assert(omf_wbn_magic(node) == WBT_LFE_NODE_MAGIC);

    /* binary search over keys in node */
    first = 0;
    last = lfe_eof = omf_wbn_num_keys(node) - 1;

    wbt_node_pfx(node, &node_pfx, &node_pfx_len);

    cmplen = min_t(size_t, node_pfx_len, kt_len);
    cmp = keycmp(kt->kt_data, cmplen, node_pfx, cmplen);

    if (kt_len < node_pfx_len) {
        sfx_search = false;
        if (create)
            self->lfe_idx = cmp ? lfe_eof : first - 1;
        else
            self->lfe_idx = cmp > 0 ? lfe_eof : first - 1;
    } else {
        sfx_search = !cmp;
        self->lfe_idx = lfe_eof;
        if (!create && cmp < 0)
            self->lfe_idx = first - 1;

        kt_data += node_pfx_len;
        kt_len -= node_pfx_len;
    }

    if (!sfx_search)
        goto skip_search;

    /* prefetch first node in binary search */
    __builtin_prefetch(wbt_lfe(node, (first + last) / 2));

    while (first <= last) {
        j = (first + last) / 2;
        lfe = wbt_lfe(node, j);
        wbt_lfe_key(node, lfe, &kdata, &klen);

        cmp = keycmp(kt_data, kt_len, kdata, klen);
        if (cmp < 0) {
            last = j - 1;
        } else if (cmp > 0) {
            first = j + 1;
        } else {
            /* Found key */
            self->lfe_idx = j - 1;
            return true;
        }
    }

    /* We didn't find an exact match, follow edge indicated by 'first'.
     * If this is a cursor seek then position the cursor to the next key.
     */
    if (!create)
        self->lfe_idx = first - 1;

skip_search:

    if (!create)
        return true; /* cursor seek */

    /* It wasn't a seek, must be a cursor create.  Compare with
     * the prefix of the best match to determine if found.
     */
    lfe = wbt_lfe(node, first);
    wbt_lfe_key(node, lfe, &kdata, &klen);

    if (sfx_search) {
        cmp = keycmp_prefix(kt_data, kt_len, kdata, klen);
        if (!cmp)
            self->lfe_idx = first - 1; /* found pfx key */
    }

    return !cmp;
}

/*
 * Actions after prefix compare:
 *
 * This is very similar to forward seek, with a few changes:
 *    - Swap '-1' and '+1' in cmp
 *    - Replace 'first-1' with 'last+1'
 *    - 'start' is now the end of the node (start of a reverse iteration)
 *
 * Definitions.
 * sfx_search:  Whether or not to perform a binary search over the key suffixes
 *              in the node.
 * position:    Where to position the iterator at the end of this call.
 * node_pfx_len: length of the node's lcp.
 * klen:        key length
 * cmp:         Whether key is less than (-1), greater than (+1) or equal (0)
 *              to the node prefix. Comparing the first n bytes, where n is
 *              min(klen, node_pfx_len).
 * start:       Beginning of the node.
 * last:        Wherever 'last' points after a suffix search.
 *
 * case 1: this is a cursor create (positioning prefix).
 *
 * case 1.1: klen < node_pfx_len
 *             +-----+------------+----------+
 *             | cmp | sfx_search | position |
 *             +-----+------------+----------+
 *             |  0  |    No      |  start   |
 *             | -1  |    No      |  EOF     |
 *             | +1  |    No      |  EOF     |
 *             +-----+------------+----------+
 *
 * case 1.2: klen >= node_pfx_len
 *             +-----+------------+----------+
 *             | cmp | sfx_search | position |
 *             +-----+------------+----------+
 *             |  0  |   Yes      |  last+1  |
 *             | -1  |    No      |  EOF     |
 *             | +1  |    No      |  EOF     |
 *             +-----+------------+----------+
 *
 * case 2: this is a cursor seek.
 *
 * case 2.1: klen < node_pfx_len
 *             +-----+------------+----------+
 *             | cmp | sfx_search | position |
 *             +-----+------------+----------+
 *             |  0  |    No      |  start   |
 *             | -1  |    No      |  EOF     |
 *             | +1  |    No      |  start   |
 *             +-----+------------+----------+
 *
 * case 2.2: klen >= node_pfx_len
 *             +-----+------------+----------+
 *             | cmp | sfx_search | position |
 *             +-----+------------+----------+
 *             |  0  |   Yes      |  last+1  |
 *             | -1  |    No      |  EOF     |
 *             | +1  |    No      |  start   |
 *             +-----+------------+----------+
 *
 *
 * A special case during cursor create:
 *
 * Even for reverse cursor seeks, wbtr_seek_page() is used to arrive at a leaf
 * node. The way wbtree nodes are laid out (rightmost key tracks child, not the
 * leftmost) combined with the search key format (padded with 0xff) means that
 * it's possible that under certain situations this function will lead us to a
 * node that is one higher than the correct target node and we'll need to check
 * the previous node.
 *
 * Consider two leaf nodes lnode N and N+1:
 *
 *  lnode N          lnode N+1
 * -----+-----+    +-----+-----
 *  ... | ab9 |    | ad3 | ...
 * -----+-----+    +-----+-----
 *
 * Say we're creating a cursor over prefix 'ab'. Since the prefix is padded
 * with 0xff for the full length, wbtr_seek_page() will have positioned
 * node_num at lnode N+1. But there's no key with prefix 'ab' in this node. In
 * this case, compare prefix 'ab' with the last key of the previous node
 * (lnode N).
 */
static bool
wbti_seek_rev(struct wbti *self, struct kvs_ktuple *kt)
{
    const struct wbt_node_hdr_omf *node;
    int cmp, node_num;
    int first, last, lfe_eof;
    const void *kdata, *kt_data;
    uint klen, kt_len, cmplen;
    const struct wbt_lfe_omf *lfe;
    merr_t err;
    bool create = kt->kt_len < 0;
    bool sfx_search;
    const void *node_pfx;
    uint node_pfx_len;

    int dbg_nrepeat HSE_MAYBE_UNUSED;

    if (self->node_idx == NODE_EOF)
        return false;

    /* Exploit the fact that kt->kt_data is padded with 0xff if this is a
     * cursor create.
     */
    err = wbtr_seek_page(
        self->md, self->wbd, kt->kt_data, create ? HSE_KVS_KEY_LEN_MAX : abs(kt->kt_len),
        &node_num);
    if (ev(err))
        return wbti_fail(self, err);

    dbg_nrepeat = 0;

repeat:
    kt_data = kt->kt_data;
    kt_len = create ? HSE_KVS_KEY_LEN_MAX : abs(kt->kt_len);

    if (!wbti_get_page(self, node_num))
        return false;

    node = self->node;

    /* at leaf */
    assert(omf_wbn_magic(node) == WBT_LFE_NODE_MAGIC);

    /* binary search over keys in node */
    lfe_eof = first = 0;
    last = omf_wbn_num_keys(node) - 1;

    wbt_node_pfx(node, &node_pfx, &node_pfx_len);
    cmplen = min_t(size_t, node_pfx_len, abs(kt->kt_len));
    cmp = keycmp(kt->kt_data, cmplen, node_pfx, cmplen);

    if (abs(kt->kt_len) < node_pfx_len) {
        sfx_search = false;

        /* If the key is a prefix of the node's prefix, then it is smaller than all keys of the
         * node.
         */
        if (create)
            self->lfe_idx = cmp ? lfe_eof : last + 1;
        else
            self->lfe_idx = cmp <= 0 ? lfe_eof : last + 1;
    } else {
        sfx_search = !cmp;
        self->lfe_idx = lfe_eof;

        if (create)
            self->lfe_idx = cmp ? lfe_eof : last + 1;
        else
            self->lfe_idx = cmp < 0 ? lfe_eof : last + 1;

        kt_data += node_pfx_len;
        kt_len -= node_pfx_len;
    }

    /* Check previous node if necessary. */
    if (HSE_UNLIKELY(create && cmp < 0 && node_num > 0)) {
        node_num--;
        dbg_nrepeat++;
        goto repeat;
    }

    if (!sfx_search)
        goto skip_search;

    /* prefetch first node in binary search */
    __builtin_prefetch(wbt_lfe(node, (first + last) / 2));

    while (first <= last) {
        int j = (first + last) / 2;

        lfe = wbt_lfe(node, j);
        wbt_lfe_key(node, lfe, &kdata, &klen);

        cmp = keycmp(kt_data, kt_len, kdata, klen);
        if (cmp < 0) {
            last = j - 1;
        } else if (cmp > 0) {
            first = j + 1;
        } else {
            /* Found key */
            self->lfe_idx = j + 1;
            return true;
        }
    }

    /* Check previous node if cursor prefix is smaller than the current
     * node.
     */
    if (HSE_UNLIKELY(create && !first && node_num > 0)) {
        node_num--;
        dbg_nrepeat++;
        goto repeat;
    }

skip_search:

    /* We didn't find an exact match, follow edge indicated by 'last'.
     * If this is a cursor seek then position the cursor to the next key.
     */
    if (!create) {
        /* Need to retreat: next iteration should find this. This
         * works even if lfe_idx is 0 before the decrement because
         * wbti_next() increments/decrements lfe_idx right off the bat.
         */
        if (sfx_search)
            self->lfe_idx = last + 1;

        return true; /* cursor seek */
    }

    /* It wasn't a seek, must be a cursor create.  Compare with
     * the prefix of the best match to determine if found.
     */

    lfe = wbt_lfe(node, last);
    wbt_lfe_key(node, lfe, &kdata, &klen);

    if (sfx_search) {
        kt_data = kt->kt_data + node_pfx_len;
        kt_len = abs(kt->kt_len) - node_pfx_len;

        cmp = keycmp_prefix(kt_data, kt_len, kdata, klen);
        if (!cmp)
            self->lfe_idx = last + 1; /* found pfx key */
    }

    return !cmp;
}

bool
wbti_seek(struct wbti *self, struct kvs_ktuple *seek)
{
    if (HSE_UNLIKELY(!self->wbd->wbd_n_pages))
        return false;

    return self->reverse ? wbti_seek_rev(self, seek) : wbti_seek_fwd(self, seek);
}

static void
wbti_node_prev(struct wbti *self)
{
    if (self->node_idx == 0) {
        self->node_idx = NODE_EOF;
        return;
    }

    if (wbti_get_page(self, self->node_idx - 1))
        self->lfe_idx = omf_wbn_num_keys(self->node) - 1;
}

static void
wbti_node_advance(struct wbti *self)
{
    uint32_t max_idx = self->wbd->wbd_leaf + self->wbd->wbd_leaf_cnt;

    if (self->node_idx + 1 < max_idx) {
        if (!wbti_get_page(self, self->node_idx + 1))
            return;

        if (self->node_idx + 2 < max_idx)
            __builtin_prefetch(self->node + PAGE_SIZE);
    } else {
        self->node_idx = NODE_EOF;
    }
    self->lfe_idx = 0;
}

static bool
wbti_next_fwd(struct wbti *self, const void **kdata, uint *klen, const void **kmd)
{
    const struct wbt_lfe_omf *lfe;
    size_t off;
    merr_t err;

    uint64_t seq HSE_MAYBE_UNUSED;
    uint cnt HSE_MAYBE_UNUSED;

    if (self->node_idx == NODE_EOF)
        return false;

    /* Advance the iterator, stepping to the next node if necessary */
    self->lfe_idx++;
    if (self->lfe_idx == omf_wbn_num_keys(self->node)) {
        wbti_node_advance(self);
        if (self->node_idx == NODE_EOF)
            return false;
    }

    /* Reference the correct leaf node entry */
    assert(self->node != NULL);
    assert(self->lfe_idx < omf_wbn_num_keys(self->node));
    lfe = wbt_lfe(self->node, self->lfe_idx);

    /* Set outputs */
    wbt_lfe_key(self->node, lfe, kdata, klen);
    __builtin_prefetch(*kdata);
    off = wbt_lfe_kmd(self->node, lfe);
    assert(off < self->wbd->wbd_kmd_pgc * PAGE_SIZE);
    *kmd = self->kmd + off;

    err = wbtr_kmd_check(self->md, *kmd, self->kmd_end, 0);
    if (ev(err))
        return wbti_fail(self, err);

    return true;
}

static bool
wbti_next_rev(struct wbti *self, const void **kdata, uint *klen, const void **kmd)
{
    const struct wbt_lfe_omf *lfe;
    size_t off;
    merr_t err;

    uint64_t seq HSE_MAYBE_UNUSED;
    uint cnt HSE_MAYBE_UNUSED;

    if (self->node_idx == NODE_EOF)
        return false;

    /* Decrement entry idx, stepping to the previous node if necessary */
    self->lfe_idx--;
    if (self->lfe_idx == (uint)-1) {
        wbti_node_prev(self);
        if (self->node_idx == NODE_EOF)
            return false;
    }

    /* Reference the correct leaf node entry */
    assert(self->node != NULL);
    assert(self->lfe_idx < omf_wbn_num_keys(self->node));
    lfe = wbt_lfe(self->node, self->lfe_idx);

    /* Set outputs */
    wbt_lfe_key(self->node, lfe, kdata, klen);
    off = wbt_lfe_kmd(self->node, lfe);
    assert(off < self->wbd->wbd_kmd_pgc * PAGE_SIZE);
    *kmd = self->kmd + off;

    err = wbtr_kmd_check(self->md, *kmd, self->kmd_end, 0);
    if (ev(err))
        return wbti_fail(self, err);

    return true;
}

bool
wbti_next(struct wbti *self, const void **kdata, uint *klen, const void **kmd)
{
    return self->reverse ? wbti_next_rev(self, kdata, klen, kmd)
                         : wbti_next_fwd(self, kdata, klen, kmd);
}

merr_t
wbti_error(const struct wbti *self)
{
    return self->err;
}

merr_t
wbti_reset(
    struct wbti *self,
    const struct kvs_mblk_desc *md,
    struct wbt_desc *desc,
    struct kvs_ktuple *seek,
    bool reverse,
    bool cache)
{
    /* self is not zeroed out so be sure to initialize all fields.
     */
    self->wbd = desc;
    self->md = md;
    self->node = NULL;
    self->kmd = wbtr_kmd_base(md, desc);
    self->kmd_end = wbtr_kmd_end(md, desc);
    self->err = 0;

    self->node_idx = 0;
    self->lfe_idx = 0;
    self->reverse = reverse;

    if (seek) {
        if (!wbti_seek(self, seek))
            self->node_idx = NODE_EOF;
    } else if (wbti_get_page(self, reverse ? desc->wbd_leaf_cnt - 1 : 0)) {
        if (reverse) {
            self->lfe_idx = omf_wbn_num_keys(self->node);
            self->node_idx = desc->wbd_leaf + desc->wbd_leaf_cnt - 1;
        }
    }

    return self->err;
}

/* Return the entry for the given key in leaf node @node, NULL if there is none.
 */
static HSE_ALWAYS_INLINE const struct wbt_lfe_omf *
wbt_lfe_find(const struct wbt_node_hdr_omf *node, const void *kt_data, uint kt_len)
{
    const void *node_pfx, *kdata;
    uint node_pfx_len, klen;
    int first, last;

    assert(omf_wbn_magic(node) == WBT_LFE_NODE_MAGIC);

    /* binary search over keys in node */
    first = 0;
    last = omf_wbn_num_keys(node) - 1;

    wbt_node_pfx(node, &node_pfx, &node_pfx_len);

    if (kt_len < node_pfx_len)
        return NULL;

    if (keycmp(kt_data, node_pfx_len, node_pfx, node_pfx_len))
        return NULL; /* prefix didn't match; key not found */

    /* prefetch first node in binary search */
    __builtin_prefetch(wbt_lfe(node, (first + last) / 2));

    kt_data += node_pfx_len;
    kt_len -= node_pfx_len;

    while (first <= last) {
        const int j = (first + last) / 2;
        const struct wbt_lfe_omf *lfe = wbt_lfe(node, j);
        int cmp;

        wbt_lfe_key(node, lfe, &kdata, &klen); /* sfx */

        cmp = keycmp(kt_data, kt_len, kdata, klen);
        if (cmp < 0)
            last = j - 1;
        else if (cmp > 0)
            first = j + 1;
        else
            return lfe;
    }

    return NULL;
}

/* Return the offset in the mblock of the metadata of leaf entry @lfe.
 */
static HSE_ALWAYS_INLINE size_t
wbt_lfe_kmd_off(
    const struct wbt_desc *wbd,
    const struct wbt_node_hdr_omf *node,
    const struct wbt_lfe_omf *lfe)
{
    const size_t off = wbt_lfe_kmd(node, lfe);

    assert(off < wbd->wbd_kmd_pgc * PAGE_SIZE);

    return PAGE_SIZE * (wbd->wbd_first_page + wbd->wbd_root + 1) + off;
}

/* Find the newest value at or below view @seq in the metadata at @kmd.
 */
static HSE_ALWAYS_INLINE merr_t
wbt_kmd_find(
    const struct kvs_mblk_desc *md,
    const struct wbt_desc *wbd,
    const void *kmd,
    uint64_t seq,
    enum key_lookup_res *lookup_res,
    struct vgmap *vgmap,
    struct kvs_vtuple_ref *vref)
{
    const void *kmd_end = wbtr_kmd_end(md, wbd);
    size_t off = 0;
    uint64_t vseq;
    uint nvals;
    merr_t err;

    err = wbtr_kmd_check(md, kmd, kmd_end, 0);
    if (ev(err))
        return err;

    nvals = kmd_count(kmd, &off);
    assert(nvals > 0);

    while (nvals--) {
        err = wbtr_kmd_check(md, kmd, kmd_end, off);
        if (ev(err))
            return err;

        wbt_read_kmd_vref(kmd, vgmap, &off, &vseq, vref);
        if (seq >= vseq) {
            vref->vr_seq = vseq;
            if (vref->vr_type == VTYPE_TOMB)
                *lookup_res = FOUND_TMB;
            else if (vref->vr_type == VTYPE_PTOMB)
                *lookup_res = FOUND_PTMB;
            else
                *lookup_res = FOUND_VAL;

            return 0;
        }
    }

    *lookup_res = NOT_FOUND;

    return 0;
}

merr_t
wbtr_read_vref(
    const struct kvs_mblk_desc *md,
    const struct wbt_desc *wbd,
    const struct kvs_ktuple *kt,
    uint64_t seq,
    enum key_lookup_res *lookup_res,
    struct vgmap *vgmap,
    struct kvs_vtuple_ref *vref)
{
    const struct wbt_node_hdr_omf *node;
    const struct wbt_lfe_omf *lfe;
    int node_num;
    merr_t err;

    assert(kt->kt_len > 0);

    /* Not finding the key is *not* an error. */
    *lookup_res = NOT_FOUND;

    if (HSE_UNLIKELY(!wbd->wbd_n_pages))
        return 0;

    err = wbtr_seek_page(md, wbd, kt->kt_data, kt->kt_len, &node_num);
    if (ev(err))
        return err;

    node = wbtr_node_addr(md, wbd, node_num);

    lfe = wbt_lfe_find(node, kt->kt_data, kt->kt_len);
    if (!lfe)
        return 0;

    return wbt_kmd_find(
        md, wbd, md->map_base + wbt_lfe_kmd_off(wbd, node, lfe), seq, lookup_res, vgmap, vref);
}

bool
wbtr_step(
    const struct kvs_mblk_desc *md,
    const struct wbt_desc *wbd,
    const struct kvs_ktuple *kt,
    uint32_t *node_num,
    size_t *kmd_off)
{
    const struct wbt_node_hdr_omf *node;
    const struct wbt_lfe_omf *lfe;

    *kmd_off = 0;

    if (ev(wbtr_node_get(md, wbd, *node_num, &node)))
        return false;

    if (omf_wbn_magic(node) == WBT_INE_NODE_MAGIC) {
        *node_num = wbt_ine_child(node, kt->kt_data, kt->kt_len);
        return true;
    }

    lfe = wbt_lfe_find(node, kt->kt_data, kt->kt_len);
    if (!lfe)
        return false;

    *kmd_off = wbt_lfe_kmd_off(wbd, node, lfe);
    return true;
}

void
wbti_prefix(struct wbti *self, const void **pfx, uint *pfx_len)
{
    wbt_node_pfx(self->node, pfx, pfx_len);
}

merr_t
wbti_alloc(struct wbti **wbti_out)
{
    struct wbti *self;

    self = kmem_cache_alloc(wbti_cache);
    if (ev(!self))
        return merr(ENOMEM);

    *wbti_out = self;

    return 0;
}

merr_t
wbti_create(
    struct wbti **wbti_out,
    const struct kvs_mblk_desc *md,
    struct wbt_desc *desc,
    struct kvs_ktuple *seek,
    bool reverse,
    bool cache)
{
    struct wbti *self = NULL;
    merr_t err;

    err = wbti_alloc(&self);
    if (ev(err))
        return err;

    err = wbti_reset(self, md, desc, seek, reverse, cache);
    if (ev(err)) {
        wbti_destroy(self);
        return err;
    }

    *wbti_out = self;
    return 0;
}

void
wbti_destroy(struct wbti *self)
{
    kmem_cache_free(wbti_cache, self);
}

merr_t
wbti_init(void)
{
    struct kmem_cache *zone;

    zone = kmem_cache_create("wbti", sizeof(struct wbti), 0, SLAB_HWCACHE_ALIGN, NULL);
    if (ev(!zone))
        return merr(ENOMEM);

    wbti_cache = zone;

    return 0;
}

void
wbti_fini(void)
{
    kmem_cache_destroy(wbti_cache);
    wbti_cache = NULL;
}

static bool HSE_NONNULL(1)
wbtr_hdr_valid(const struct wbt_hdr_omf *omf)
{
    const uint32_t version = omf_wbt_version(omf);
    const uint32_t magic = omf_wbt_magic(omf);

    return HSE_LIKELY(version == WBT_TREE_VERSION && magic == WBT_TREE_MAGIC);
}

merr_t
wbtr_read_desc(const struct wbt_hdr_omf *wbt_hdr, struct wbt_desc *desc)
{
    if (!wbtr_hdr_valid(wbt_hdr))
        return merr(EINVAL);

    desc->wbd_version = omf_wbt_version(wbt_hdr);

    switch (desc->wbd_version) {
    case WBT_TREE_VERSION:
        desc->wbd_root = omf_wbt_root(wbt_hdr);
        desc->wbd_leaf = omf_wbt_leaf(wbt_hdr);
        desc->wbd_leaf_cnt = omf_wbt_leaf_cnt(wbt_hdr);
        desc->wbd_kmd_pgc = omf_wbt_kmd_pgc(wbt_hdr);
        break;

    default:
        abort();
    }

    return 0;
}

#if HSE_MOCKING
#include "wbt_reader_ut_impl.i"
#endif /* HSE_MOCKING */
