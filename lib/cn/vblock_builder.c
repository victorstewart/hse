/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2015 Micron Technology, Inc.
 */

#define MTF_MOCK_IMPL_vblock_builder

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <hse/kvdb_perfc.h>
#include <hse/limits.h>

#include <hse/error/merr.h>
#include <hse/ikvdb/blk_list.h>
#include <hse/ikvdb/cn.h>
#include <hse/ikvdb/kvset_builder.h>
#include <hse/ikvdb/limits.h>
#include <hse/ikvdb/mclass_policy.h>
#include <hse/ikvdb/tuple.h>
#include <hse/logging/logging.h>
#include <hse/mpool/mblock_csum.h>
#include <hse/mpool/mpool.h>
#include <hse/util/alloc.h>
#include <hse/util/assert.h>
#include <hse/util/event_counter.h>
#include <hse/util/page.h>
#include <hse/util/perfc.h>
#include <hse/util/slab.h>
#include <hse/util/vlb.h>

#include "blk_list.h"
#include "cn_mblocks.h"
#include "cn_metrics.h"
#include "cn_perfc.h"
#include "omf.h"
#include "vblock_builder.h"

#define WBUF_LEN_MAX ((1024 * 1024) + VBLOCK_FOOTER_LEN)

/* Number of write buffers with asynchronous I/O.  One buffer is filled while the
 * others are written.
 */
#define WBUF_CNT_ASYNC 5

/**
 * struct vblock_lost - pages of a vblock that stand for a lost value
 *
 * @pg:  first page
 * @cnt: number of pages
 */
struct vblock_lost {
    uint32_t pg;
    uint32_t cnt;
};

/**
 * struct vblock_builder - create vblocks from a stream of values
 * @mp:        mpool handle
 * @pc:        performance counters
 * @vblk_list: list of vblocks
 * @mbio:      asynchronous I/O context, NULL to write synchronously
 * @wbufv:     vector of write buffers
 * @wbufc:     number of write buffers
 * @wbufx:     index of @wbuf in @wbufv
 * @tagv:      state of the write of each buffer
 * @wbuf:      current write buffer
 * @wbuf_off:  offset of next unused byte in write buffer
 * @wbuf_len:  length of next write to media
 * @vblk_off:  offset of next unused byte in vblock
 * @vsize:     vblock size for compaction stats.  for vblocks, vsize
 *             is the number of bytes written to the vblock before committing it
 * @destruct:  if true, vlbock builder is ready to be destroyed
 * @mblocksz:  mblock size of specified media class
 * @lostv:     pages in the current vblock whose values nobody could read
 * @lostc:     number of items in @lostv
 * @cur_minklen: min key length
 * @cur_minkey:  a copy of the min key referencing this vblock
 *
 * WBUF_LEN_MAX is the allocated size of the write buffer.  Each mblock write
 * will be at most WBUF_LEN_MAX bytes.  Member @wbuf_len is the actual write
 * size, and is <= WBUF_LEN_MAX.
 *
 * The vblock builder creates as many vblocks as needed to store the values.
 * The write buffers are allocated once when the builder is created, and are
 * reused between vblocks.  With asynchronous I/O, writing @wbuf only starts the
 * write and makes the next buffer current, after waiting for the write that
 * used that buffer before.  The following logic explains how the vlbock
 * builder state is managed as new values are added.
 *
 * When a new value is given to the vblock builder:
 *
 *   Let @vlen be the length of the new value
 *
 *   If current vblock has not been allocated, start a new vblock as follows:
 *     - allocate vblock
 *     - set @wbuf_len to WBUF_LEN_MAX - VBLOCK_FOOTER_LEN, reserving space for footer
 *
 *   If current vblock does not have room for new value:
 *     - write residual contents of @wbuf to mblock
 *     - start a new vblock as described above
 *
 *   While @vlen > 0:
 *     - copy whatever fits into @wbuf (cannot exceed @wbuf_len)
 *     - let @copied be number of bytes copied
 *     - set @vlen -= @copied
 *     - set @wbuf_off += @copied
 *     - if @wbuf_off == @wbuf_len:
 *       -- write @wbuf_len bytes to mblock
 *       -- set @wbuf_off to 0
 *       -- set @vblk_off += @wbuff_off
 */
struct vblock_builder {
    struct mpool *mp;
    struct cn *cn;
    struct perfc_set *pc;
    struct cn_merge_stats *mstats;
    struct blk_list vblk_list;
    enum hse_mclass_policy_age agegroup;
    uint64_t vsize;
    uint64_t blkid;
    uint32_t max_size;
    off_t vblk_off;
    struct mpool_mbio *mbio;
    void *wbufv;
    uint32_t wbufc;
    uint32_t wbufx;
    struct mpool_mbio_tag tagv[WBUF_CNT_ASYNC];
    void *wbuf;
    off_t wbuf_off;
    unsigned int wbuf_len;
    uint64_t vgroup;
    uint64_t tot_vlen;
    bool destruct;
    struct vblock_lost *lostv;
    uint32_t lostc;
    uint32_t cur_minklen;
    char cur_minkey[HSE_KVS_KEY_LEN_MAX];
};

static inline bool
vblock_has_room(const struct vblock_builder *bld, size_t vlen)
{
    return bld->vblk_off + vlen <= (bld->max_size - VBLOCK_FOOTER_LEN);
}

static inline uint32_t HSE_MAYBE_UNUSED
vblock_unused_media_space(const struct vblock_builder *bld)
{
    return bld->max_size - bld->vblk_off;
}

size_t
vbb_estimate_alen(struct cn *cn, size_t wlen, enum hse_mclass mclass)
{
    uint64_t zonealloc_unit;

    zonealloc_unit = cn_mpool_dev_zone_alloc_unit_default(cn, mclass);
    return cn_mb_est_alen(
        VBLOCK_MAX_SIZE, zonealloc_unit, wlen, CN_MB_EST_FLAGS_TRUNCATE | CN_MB_EST_FLAGS_PREALLOC);
}

static merr_t
vblock_start(struct vblock_builder *bld, const struct key_obj *min_kobj)
{
    merr_t err = 0;
    struct mblock_props mbprop;
    uint64_t blkid;
    uint64_t tstart;
    struct cn_merge_stats *stats = bld->mstats;
    enum hse_mclass mclass;
    struct mclass_policy *mpolicy = cn_get_mclass_policy(bld->cn);

    tstart = get_time_ns();

    bld->destruct = true;

    mclass = mclass_policy_get_type(mpolicy, bld->agegroup, HSE_MPOLICY_DTYPE_VALUE);
    if (mclass == HSE_MCLASS_INVALID)
        return merr(EINVAL);

    err = mpool_mblock_alloc(bld->mp, mclass, 0, &blkid, &mbprop);
    if (err)
        return err;

    if (stats)
        count_ops(&stats->ms_vblk_alloc, 1, mbprop.mpr_alloc_cap, get_time_ns() - tstart);

    assert(mblock_csum_data_max(mbprop.mpr_alloc_cap) == bld->max_size);

    err = blk_list_append(&bld->vblk_list, blkid);
    if (err) {
        mpool_mblock_delete(bld->mp, blkid);
        return err;
    }

    bld->vblk_off = bld->wbuf_off = 0;
    bld->blkid = blkid;
    bld->wbuf_len = WBUF_LEN_MAX - VBLOCK_FOOTER_LEN; /* Reserve space for footer */

    /* Store a copy of the first key referencing this vblock.
     * It is written later to the vblock footer as the min key.
     */
    key_obj_copy(bld->cur_minkey, sizeof(bld->cur_minkey), &bld->cur_minklen, min_kobj);

    bld->destruct = false;

    return 0;
}

static merr_t
vblock_write(struct vblock_builder *bld)
{
    merr_t err;
    struct iovec iov;
    struct cn_merge_stats *stats = bld->mstats;
    uint64_t tstart;

    assert(bld->blkid);

    iov.iov_base = bld->wbuf;
    iov.iov_len = bld->wbuf_len;

    /* Function mblk_blow_chunks(), which is used in the kblock builder,
     * is not needed here because our write buffer is already
     * smallish (1MiB) and a multiple of the mblock stripe length.
     */
    tstart = get_time_ns();

    if (bld->mbio) {
        err = mpool_mbio_write(bld->mbio, bld->blkid, &iov, 1, &bld->tagv[bld->wbufx]);
        if (!err) {
            bld->wbufx = (bld->wbufx + 1) % bld->wbufc;
            bld->wbuf = bld->wbufv + bld->wbufx * WBUF_LEN_MAX;
            err = mpool_mbio_wait(bld->mbio, &bld->tagv[bld->wbufx]);
        }
    } else {
        err = mpool_mblock_write(bld->mp, bld->blkid, &iov, 1);
    }

    if (stats)
        count_ops(&stats->ms_vblk_write, 1, iov.iov_len, get_time_ns() - tstart);

    if (ev(err)) {
        bld->destruct = true;
        return err;
    }

    bld->wbuf_off = 0;

    perfc_inc(bld->pc, PERFC_RA_CNCOMP_WREQS);
    perfc_add(bld->pc, PERFC_RA_CNCOMP_WBYTES, bld->wbuf_len);

    return 0;
}

static merr_t
vblock_finish(struct vblock_builder *bld, const struct key_obj *max_kobj)
{
    struct vblock_footer_omf *vbfomf;
    uint32_t buflen, zfill_len, klen, max_klen;
    off_t min_koff, max_koff;
    merr_t err = 0;

    if (bld->blkid == 0)
        return 0;

    /* Align the buffer offset to a page boundary and zero out the rounded space */
    zfill_len = PAGE_ALIGN(bld->wbuf_off) - bld->wbuf_off;
    assert(zfill_len <= vblock_unused_media_space(bld));
    memset(bld->wbuf + bld->wbuf_off, 0, zfill_len);
    bld->wbuf_off += zfill_len;

    assert(bld->wbuf_off <= bld->wbuf_len);
    assert(vblock_unused_media_space(bld) >= VBLOCK_FOOTER_LEN);

    vbfomf = bld->wbuf + bld->wbuf_off;
    memset(vbfomf, 0, VBLOCK_FOOTER_LEN);

    omf_set_vbf_magic(vbfomf, VBLOCK_FOOTER_MAGIC);
    omf_set_vbf_version(vbfomf, VBLOCK_FOOTER_VERSION);
    omf_set_vbf_vgroup(vbfomf, bld->vgroup);

    max_klen = key_obj_len(max_kobj);
    omf_set_vbf_min_klen(vbfomf, bld->cur_minklen);
    omf_set_vbf_max_klen(vbfomf, max_klen);
    omf_set_vbf_rsvd(vbfomf, 0);

    min_koff = bld->wbuf_off + VBLOCK_FOOTER_LEN - (2 * HSE_KVS_KEY_LEN_MAX);
    memcpy(bld->wbuf + min_koff, bld->cur_minkey, bld->cur_minklen);

    max_koff = min_koff + HSE_KVS_KEY_LEN_MAX;
    key_obj_copy(bld->wbuf + max_koff, HSE_KVS_KEY_LEN_MAX, &klen, max_kobj);
    assert(klen == max_klen);

    buflen = bld->wbuf_len;
    bld->wbuf_len = bld->wbuf_off + VBLOCK_FOOTER_LEN;
    err = vblock_write(bld);
    if (!err)
        bld->tot_vlen += (bld->wbuf_len - VBLOCK_FOOTER_LEN);
    bld->wbuf_len = buflen;

    for (uint i = 0; i < bld->lostc && !err; i++) {
        err = mpool_mblock_spoil(bld->mp, bld->blkid, bld->lostv[i].pg, bld->lostv[i].cnt);
        /* Without checksums a lost value cannot safely be rewritten. */
        if (merr_errno(err) == ENOTSUP)
            err = merr(EBADMSG);
    }
    bld->lostc = 0;

    bld->blkid = 0;

    return err;
}

/* Wait for all writes that are in progress. */
static merr_t
vblock_wait(struct vblock_builder *bld)
{
    merr_t err = 0;

    if (!bld->mbio)
        return 0;

    for (uint32_t i = 0; i < bld->wbufc; i++) {
        merr_t err2 = mpool_mbio_wait(bld->mbio, &bld->tagv[i]);

        err = err ?: err2;
    }

    return err;
}

/* Make sure that there is a vblock with room for a value */
static merr_t
vblock_reserve(struct vblock_builder *bld, const struct key_obj *kobj, uint len)
{
    merr_t err;

    if (HSE_UNLIKELY(!vblock_has_room(bld, len))) {
        err = vblock_finish(bld, kobj);
        if (ev(err))
            return err;
    }

    if (HSE_UNLIKELY(!bld->blkid)) {
        err = vblock_start(bld, kobj);
        if (ev(err))
            return err;
    }

    assert(bld->blkid);
    assert(vblock_has_room(bld, len));

    return 0;
}

/* Add data to the vblock, or zeros if @data is NULL */
static merr_t
vblock_append(struct vblock_builder *bld, const void *data, uint len)
{
    uint off = 0;

    while (off < len) {
        uint space, bytes;
        merr_t err;

        assert(bld->wbuf_off < bld->wbuf_len);

        /* Copy whatever fits into the write buffer. */
        space = bld->wbuf_len - bld->wbuf_off;
        bytes = len - off;
        if (bytes > space)
            bytes = space;

        if (HSE_LIKELY(data))
            memcpy(bld->wbuf + bld->wbuf_off, data + off, bytes);
        else
            memset(bld->wbuf + bld->wbuf_off, 0, bytes);

        bld->wbuf_off += bytes;
        off += bytes;

        /* Issue write if buffer is full. */
        if (bld->wbuf_off == bld->wbuf_len) {
            err = vblock_write(bld);
            if (ev(err))
                return err;
            bld->tot_vlen += bld->wbuf_len;
        }
    }

    assert(bld->wbuf_off < bld->wbuf_len);

    bld->vblk_off += len;

    return 0;
}

/* Create a vblock builder */
merr_t
vbb_create(
    struct vblock_builder **builder_out,
    struct cn *cn,
    struct perfc_set *pc,
    uint64_t vgroup)
{
    struct mpool_mclass_props props;
    struct mclass_policy *policy;
    struct vblock_builder *bld;
    struct mpool_mbio *mbio;
    uint32_t wbufc;
    void *wbufv;
    merr_t err;

    assert(builder_out);

    mbio = mpool_mbio_create(cn_get_mpool(cn), WBUF_CNT_ASYNC);
    wbufc = mbio ? WBUF_CNT_ASYNC : 1;

    wbufv = vlb_alloc(wbufc * WBUF_LEN_MAX + sizeof(*bld));
    if (ev(!wbufv)) {
        mpool_mbio_destroy(mbio);
        return merr(ENOMEM);
    }

    bld = wbufv + wbufc * WBUF_LEN_MAX;

    memset(bld, 0, sizeof(*bld));
    bld->mbio = mbio;
    bld->wbufv = wbufv;
    bld->wbufc = wbufc;
    bld->cn = cn;
    bld->pc = pc;
    bld->mp = cn_get_mpool(cn);
    bld->vgroup = vgroup;
    bld->agegroup = HSE_MPOLICY_AGE_LEAF;
    bld->wbuf = wbufv;

    policy = cn_get_mclass_policy(bld->cn);

    err = mpool_mclass_props_get(
        bld->mp, policy->mc_table[bld->agegroup][HSE_MPOLICY_DTYPE_VALUE], &props);
    if (err) {
        vbb_destroy(bld);
        return err;
    }

    bld->max_size = mblock_csum_data_max(props.mc_mblocksz);

    *builder_out = bld;

    return 0;
}

/* Destroy a vblock builder. Must also abort any mblocks left behind. */
void
vbb_destroy(struct vblock_builder *bld)
{
    if (ev(!bld))
        return;

    /* A write must not land in an mblock after the mblock is deleted. */
    mpool_mbio_destroy(bld->mbio);

    delete_mblocks(bld->mp, &bld->vblk_list);
    blk_list_free(&bld->vblk_list);
    free(bld->lostv);

    vlb_free(bld->wbufv, bld->wbufc * WBUF_LEN_MAX + sizeof(*bld));
}

/* Add a value to vblock.  Create new vblock if needed. */
merr_t
vbb_add_entry(
    struct vblock_builder *bld,
    const struct key_obj *kobj,
    const void *vdata,
    uint vlen, /* on-media length */
    uint64_t *vbidout,
    uint *vbidxout,
    uint *vboffout)
{
    merr_t err;

    assert(!bld->destruct);

    assert(vdata);
    assert(vlen);
    assert(vlen <= HSE_KVS_VALUE_LEN_MAX);

    err = vblock_reserve(bld, kobj, vlen);
    if (ev(err))
        return err;

    *vboffout = bld->vblk_off;
    *vbidxout = bld->vblk_list.idc - 1;
    *vbidout = bld->vblk_list.idv[*vbidxout];

    err = vblock_append(bld, vdata, vlen);
    if (ev(err))
        return err;

    bld->vsize += vlen;

    return 0;
}

merr_t
vbb_add_lost(
    struct vblock_builder *bld,
    const struct key_obj *kobj,
    uint vlen,
    uint64_t *vbidout,
    uint *vbidxout,
    uint *vboffout)
{
    const uint len = PAGE_ALIGN(vlen);
    struct vblock_lost *lost;
    merr_t err;
    uint pad;

    assert(!bld->destruct);
    assert(vlen);
    assert(vlen <= HSE_KVS_VALUE_LEN_MAX);

    /* It must not share a page with other values. */
    pad = PAGE_ALIGN(bld->vblk_off) - bld->vblk_off;
    err = vblock_reserve(bld, kobj, pad + len);
    if (ev(err))
        return err;

    pad = PAGE_ALIGN(bld->vblk_off) - bld->vblk_off;
    err = vblock_append(bld, NULL, pad);
    if (ev(err))
        return err;

    *vboffout = bld->vblk_off;
    *vbidxout = bld->vblk_list.idc - 1;
    *vbidout = bld->vblk_list.idv[*vbidxout];

    lost = realloc(bld->lostv, (bld->lostc + 1) * sizeof(*lost));
    if (ev(!lost))
        return merr(ENOMEM);

    bld->lostv = lost;
    lost += bld->lostc++;
    lost->pg = bld->vblk_off / PAGE_SIZE;
    lost->cnt = len / PAGE_SIZE;

    err = vblock_append(bld, NULL, len);
    if (ev(err))
        return err;

    bld->vsize += vlen;

    return 0;
}

/* Close out the current vblock, return IDs of all mblocks allocated so far,
 * and mark the builder as closed for business.
 */
merr_t
vbb_finish(struct vblock_builder *bld, struct blk_list *vblks, const struct key_obj *max_kobj)
{
    merr_t err;

    assert(!bld->destruct);

    bld->destruct = true;

    err = vblock_finish(bld, max_kobj);
    if (ev(err))
        return err;

    err = vblock_wait(bld);
    if (ev(err))
        return err;

    /* Transfer ownership of blk_list and the mblocks in
     * the blk_list to caller  */
    *vblks = bld->vblk_list;
    memset(&bld->vblk_list, 0, sizeof(bld->vblk_list));

    return 0;
}

merr_t
vbb_set_agegroup(struct vblock_builder *bld, enum hse_mclass_policy_age age)
{
    merr_t err;
    struct mclass_policy *policy;
    struct mpool_mclass_props props;

    bld->agegroup = age;

    policy = cn_get_mclass_policy(bld->cn);

    err = mpool_mclass_props_get(
        bld->mp, policy->mc_table[bld->agegroup][HSE_MPOLICY_DTYPE_VALUE], &props);
    if (err) {
        bld->destruct = true;
        return err;
    }

    bld->max_size = mblock_csum_data_max(props.mc_mblocksz);

    return 0;
}

enum hse_mclass_policy_age
vbb_get_agegroup(const struct vblock_builder *bld)
{
    return bld->agegroup;
}

void
vbb_set_merge_stats(struct vblock_builder *bld, struct cn_merge_stats *stats)
{
    bld->mstats = stats;
}

uint64_t
vbb_vlen_get(const struct vblock_builder *bld)
{
    return bld->tot_vlen;
}

#if HSE_MOCKING
#include "vblock_builder_ut_impl.i"
#endif /* HSE_MOCKING */
