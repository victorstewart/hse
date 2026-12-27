/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2015 Micron Technology, Inc.
 */

#ifndef HSE_KVS_CN_WBT_READER_H
#define HSE_KVS_CN_WBT_READER_H

#include <stdbool.h>
#include <stdint.h>

#include <hse/ikvdb/omf_kmd.h>
#include <hse/ikvdb/tuple.h>
#include <hse/util/key_util.h>

#include "kvs_mblk_desc.h"

struct mpool;
struct wbt_hdr_omf;
struct vgmap;

/* MTF_MOCK_DECL(wbt_reader) */

#define NODE_EOF ((uint32_t)-1)

/**
 * struct wbt_desc - a descriptor for accessing a KBLOCK's WBT
 * @wbd_first_page: offset, in pages, from start of MBLOCK to WBT data region
 * @wbd_n_pages: size of data region in pages
 * @wbd_root: root node's page number (@wbd_root < @wbd_n_pages)
 * @wbd_leaf: first leaf node (@wbd_leaf < @wbd_n_pages)
 * @wbd_leaf_cnt: number of leaf nodes
 * @wbd_kmd_pgc: size of key-metadata region in pages
 *
 * When a KBLOCK is opened for reading, the @wbt_hdr_omf struct is read from
 * media and the relevant information is stored in a @wbt_desc struct.
 *
 * Notes:
 *  - @wbt_first_page and @wbt_n_pages are in units of 4K pages.
 *    So, if @wbt_first_page=2 and @wbt_n_pages=3, then the WBT
 *    data region occupies pages 2,3 and 4 -- which maps
 *    to bytes 2*4096 to 5*4096-1 (end of page 4).
 */
struct wbt_desc {
    uint32_t wbd_first_page;
    uint32_t wbd_n_pages;
    uint16_t wbd_root;
    uint16_t wbd_leaf;
    uint16_t wbd_leaf_cnt;
    uint16_t wbd_kmd_pgc;
    uint16_t wbd_version;
};

struct wbti {
    struct wbt_desc *wbd; /* MUST BE FIRST */
    const struct kvs_mblk_desc *md;
    const struct wbt_node_hdr_omf *node;
    const void *kmd;
    const void *kmd_end;
    merr_t err;
    uint32_t node_idx;
    uint32_t lfe_idx;

    bool reverse;
};

/**
 * wbtr_kmd_end() - get the end of the metadata of the keys
 */
const void *
wbtr_kmd_end(const struct kvs_mblk_desc *md, const struct wbt_desc *wbd);

/**
 * wbtr_kmd_check() - check the metadata of a key before reading it, see mblk_check()
 * @md:      descriptor of the block
 * @kmd:     metadata of the key
 * @kmd_end: end of the metadata of all keys
 * @off:     where the next value reference starts, or 0 to check the number of
 *           values and the first one
 */
static HSE_ALWAYS_INLINE merr_t
wbtr_kmd_check(
    const struct kvs_mblk_desc *md,
    const void *kmd,
    const void *kmd_end,
    size_t off)
{
    const size_t len = (off ? 0 : KMD_MAX_ENCODED_COUNT_LEN) + KMD_MAX_ENCODED_ENTRY_LEN;

    kmd += off;

    return mblk_check(md, kmd, kmd + len <= kmd_end ? len : kmd_end - kmd);
}

/**
 * wbtr_read_vref() - Read the metadata data for the value associated with key
 * @md: descriptor of the block
 * @wbd: wbtree descriptor
 * @kt: key to search for
 * @lookup_res: (output) one of NOT_FOUND, FOUND_VAL,
 *              or FOUND_TMB (tombstone)
 * @vref: (output) value metadata if found
 */
/* MTF_MOCK */
merr_t
wbtr_read_vref(
    const struct kvs_mblk_desc *md,
    const struct wbt_desc *wbd,
    const struct kvs_ktuple *kt,
    uint64_t seq,
    enum key_lookup_res *lookup_res,
    struct vgmap *vgmap,
    struct kvs_vtuple_ref *vref);

/**
 * wbtr_step() - Take one step of a lookup, reading only one node
 * @md:       descriptor of the block
 * @wbd:      wbtree descriptor
 * @kt:       key to search for
 * @node_num: (in/out) node to read, start with @wbd->wbd_root.  Set to the
 *            next node if this one was an internal node.
 * @kmd_off:  (output) if the node was a leaf that has the key, the offset
 *            in the block of the key's metadata, else zero
 *
 * wbtr_read_vref() does the whole lookup at once.  Read-ahead needs to know
 * what a lookup reads next before the lookup reads it.
 *
 * Return: false if the key is not in the tree, or the node is damaged.
 */
bool
wbtr_step(
    const struct kvs_mblk_desc *md,
    const struct wbt_desc *wbd,
    const struct kvs_ktuple *kt,
    uint32_t *node_num,
    size_t *kmd_off);

merr_t
wbti_alloc(struct wbti **wbti_out);

/**
 * wbti_reset() - Reset the fields of a wbtree iterator.
 * @wbti: wbt iterator
 * @md:   descriptor of the block
 * @wbd:  wbtree descriptor
 * @seek: if set, first key in iterator
 * @reverse: whether to iterate backwards
 * @cache: whether to cache wbt node values
 *
 * Return: EBADMSG if the block is damaged, then the iterator has no keys
 */
merr_t
wbti_reset(
    struct wbti *self,
    const struct kvs_mblk_desc *md,
    struct wbt_desc *desc,
    struct kvs_ktuple *seek,
    bool reverse,
    bool cache);

/**
 * wbti_create() - Create a wbtree iterator
 * @wbti: (output) newly constructed iterator
 * @md:   descriptor of the block
 * @wbd:  wbtree descriptor
 * @seek: if set, first key in iterator
 * @reverse: whether to iterate backwards
 * @cache: whether to cache wbt node values
 */
/* MTF_MOCK */
merr_t
wbti_create(
    struct wbti **wbti,
    const struct kvs_mblk_desc *md,
    struct wbt_desc *wbd,
    struct kvs_ktuple *seek,
    bool reverse,
    bool cache);

/**
 * wbti_destroy() - Destroy a wbtree iterator. Does not
 *       destroy or otherwise modify any other objects.
 * @wbti: iterator to destroy
 */
/* MTF_MOCK */
void
wbti_destroy(struct wbti *wbti);

/**
 * wbti_prefix() - Get the current wbt node's longest common prefix
 * @self:   wbt iterator handle
 * @pfx:    (out) longest common prefix
 * @pfx_len: (out) length of @pfx
 */
/* MTF_MOCK */
void
wbti_prefix(struct wbti *self, const void **pfx, uint *pfx_len);

/**
 * wbti_next() - Retrieve the next entry in the WBT
 * @wbti:  iterator
 * @kdata: (output) key data
 * @klen:  (output) length of key
 * @kmd:   (output) key metadata
 *
 * Returns: false if EOF (outputs not valid), true otherwise (outputs valid).
 *          Ask wbti_error() whether there are more keys that could not be read.
 */
/* MTF_MOCK */
bool
wbti_next(struct wbti *wbti, const void **kdata, uint *klen, const void **kmd);

/**
 * wbti_error() - find out why wbti_next() returned false
 *
 * Return: EBADMSG if the block is damaged, 0 if there are no more keys
 */
merr_t
wbti_error(const struct wbti *wbti);

/* MTF_MOCK */
void
wbt_read_kmd_vref(
    const void *kmd,
    struct vgmap *vgmap,
    size_t *off,
    uint64_t *seq,
    struct kvs_vtuple_ref *vref);

merr_t
wbti_init(void);
void
wbti_fini(void);

/* MTF_MOCK */
merr_t
wbtr_read_desc(const struct wbt_hdr_omf *wbt_hdr, struct wbt_desc *desc);

#if HSE_MOCKING
#include "wbt_reader_ut.h"
#endif /* HSE_MOCKING */

#endif
