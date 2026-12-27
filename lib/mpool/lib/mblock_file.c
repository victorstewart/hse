/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2021 Micron Technology, Inc.
 */

#include <fcntl.h>
#include <ftw.h>

#include <sys/mman.h>

#include <hse/logging/logging.h>
#include <hse/mpool/mblock_csum.h>
#include <hse/util/assert.h>
#include <hse/util/event_counter.h>
#include <hse/util/log2.h>
#include <hse/util/minmax.h>
#include <hse/util/mutex.h>
#include <hse/util/page.h>
#include <hse/util/platform.h>
#include <hse/util/slab.h>

#include "io.h"
#include "mblock_file.h"
#include "mclass.h"
#include "omf.h"

/* clang-format off */

#define MBLOCK_FILE_META_HDRLEN    (4096)
#define MBLOCK_FILE_UNIQ_DELTA     (1024)
#define MBLOCK_MMAP_CHUNK_MAX      (1024)

/**
 * struct mblock_rgnmap -
 *
 * @rm_lock: lock protecting the region map
 * @rm_root: root of the region map rbtree
 */
struct mblock_rgnmap {
    struct mutex   rm_lock HSE_ACP_ALIGNED;
    struct rb_root rm_root;

    struct kmem_cache *rm_cache HSE_L1D_ALIGNED;
};

/**
 * struct mblock_mmap -
 *
 * @addr: base address of the mmap chunk
 * @ref:  ref. count on the mapped chunk
 */
struct mblock_mmap {
    char   *addr HSE_ACP_ALIGNED;
    int64_t ref HSE_L1D_ALIGNED;
};

/**
 * struct mblock_csumtab - checksums of an mblock that isn't committed yet
 *
 * @ct_node:  linkage in the tree of the mblock file
 * @ct_block: block of the mblock
 * @ct_csum:  where the table is, the type is not set until it is there
 * @ct_tbl:   the table
 */
struct mblock_csumtab {
    struct rb_node ct_node;
    uint32_t ct_block;
    struct mblock_csum_props ct_csum;
    uint32_t *ct_tbl;
};

/**
 * struct mblock_file - mblock file handle (one per file)
 *
 * @rgnmap: region map for block management
 *
 * @mbfsp: mblock fileset handle
 * @io:    io handle for sync/async rw ops
 *
 * @fszmax:   max. file size
 * @mblocksz: mblock size
 * @mcid:     media class id of this mblock file
 * @fileid:   mblock file identifier
 * @fd:       file descriptor
 *
 * @wlenv:    vector of write lengths, one slot for each mblock
 *
 * @uniq_lock: lock to protect uniquifier
 * @uniq:      uniquifier used in mblock id
 *
 * @meta_lock: lock to protect metadata updates
 * @meta_addr: start of the metadata region for this data file
 *
 * @mmap_lock: lock protecting mmapv
 * @mmapc:     number of mapped chunks
 * @mmapv:     vector of mapped chunks
 *
 * @lazysync:  sync the data in mblock_file_commit(), instead of in every write
 * @unsynced:  data was written since the last sync started (lazysync only)
 * @sync_lock: serializes the syncs, and protects sync_err
 * @sync_err:  a sync failed, hence no later commit can vouch for the data
 *
 * @csum:      store checksums of new mblocks
 * @csum_lock: protects csum_root
 * @csum_root: checksums of the mblocks that aren't committed yet
 *
 * @wlen:      total write length for this file
 * @mbcnt:     count of allocated mblocks
 */
struct mblock_file {
    struct mblock_rgnmap rgnmap;

    struct mblock_fset *mbfsp;
    struct io_ops       dataio;
    struct io_ops       metaio;

    size_t         fszmax;
    size_t         mblocksz;
    enum mclass_id mcid;
    int            fileid;
    int            fd;

    atomic_uint_least32_t *wlenv;

    struct mutex uniq_lock HSE_L1D_ALIGNED;
    uint32_t     uniq;

    struct mutex meta_lock HSE_L1D_ALIGNED;
    char        *meta_addr;
    char        *meta_ugaddr;

    struct mutex        mmap_lock HSE_L1D_ALIGNED;
    int                 mmapc;
    struct mblock_mmap *mmapv;

    struct mutex sync_lock HSE_L1D_ALIGNED;
    merr_t       sync_err;
    atomic_int   unsynced;
    bool         lazysync;

    struct mutex   csum_lock HSE_L1D_ALIGNED;
    struct rb_root csum_root;
    bool           csum;

    atomic_long wlen HSE_L1D_ALIGNED;
    atomic_int  mbcnt;
};

/* clang-format on */

/* Forward declarations */
static void
mblock_file_unmap(struct mblock_file *mbfp);

static HSE_ALWAYS_INLINE uint32_t
mblock_wlen_get(const struct mblock_file *mbfp, uint64_t mbid);

static int
mblock_mmap_cshift(size_t mblocksz);

static merr_t
mblock_file_insert(struct mblock_file *mbfp, uint64_t mbid);

/**
 * Region map interfaces.
 */

static merr_t
mblock_rgnmap_init(struct mblock_file *mbfp, struct kmem_cache *rmcache)
{
    struct mblock_rgnmap *rgnmap;
    struct mblock_rgn *rgn;
    uint32_t rmax;

    rgnmap = &mbfp->rgnmap;
    mutex_init(&rgnmap->rm_lock);
    rgnmap->rm_root = RB_ROOT;

    rgn = kmem_cache_alloc(rmcache);
    if (!rgn)
        return merr(ENOMEM);

    rgn->rgn_start = 1;
    rmax = mbfp->fszmax >> ilog2(mbfp->mblocksz);
    rgn->rgn_end = rmax + 1;

    mutex_lock(&rgnmap->rm_lock);
    rb_link_node(&rgn->rgn_node, NULL, &rgnmap->rm_root.rb_node);
    rb_insert_color(&rgn->rgn_node, &rgnmap->rm_root);
    mutex_unlock(&rgnmap->rm_lock);

    rgnmap->rm_cache = rmcache;

    return 0;
}

static uint32_t
mblock_rgn_alloc(struct mblock_rgnmap *rgnmap)
{
    struct mblock_rgn *rgn;
    struct rb_root *root;
    struct rb_node *node;
    uint32_t key;

    rgn = NULL;
    key = 0;

    mutex_lock(&rgnmap->rm_lock);
    root = &rgnmap->rm_root;
    node = rb_first(root);

    if (node) {
        rgn = rb_entry(node, struct mblock_rgn, rgn_node);

        key = rgn->rgn_start++;

        if (rgn->rgn_start < rgn->rgn_end)
            rgn = NULL;
        else
            rb_erase(&rgn->rgn_node, root);
    }
    mutex_unlock(&rgnmap->rm_lock);

    if (rgn)
        kmem_cache_free(rgnmap->rm_cache, rgn);

    return key;
}

static merr_t
mblock_rgn_insert(struct mblock_rgnmap *rgnmap, uint32_t key)
{
    struct mblock_rgn *this, *to_free = NULL;
    struct rb_root *root;
    struct rb_node *node, **new, *parent;
    uint32_t start, end;
    merr_t err = 0;

    mutex_lock(&rgnmap->rm_lock);
    root = &rgnmap->rm_root;
    node = root->rb_node;

    while (node) {
        this = rb_entry(node, struct mblock_rgn, rgn_node);

        if (key < this->rgn_start)
            node = node->rb_left;
        else if (key >= this->rgn_end)
            node = node->rb_right;
        else
            break; /* Found overlapping node */
    };

    if (ev(!node)) {
        err = merr(ENOENT);
        goto exit;
    }

    if (key == this->rgn_start) {
        this->rgn_start++;
        if (this->rgn_start == this->rgn_end) {
            rb_erase(&this->rgn_node, root);
            to_free = this;
        }
        node = NULL;
    } else if (key == this->rgn_end - 1) {
        this->rgn_end--;
        node = NULL;
    }

    if (!node)
        goto exit;

    /* Split the current node and find a position for the new node */
    start = this->rgn_start;
    end = key;
    this->rgn_start = key + 1;

    new = &node->rb_left;
    parent = node;

    while (*new) {
        this = rb_entry(*new, struct mblock_rgn, rgn_node);
        parent = *new;

        if (this->rgn_end == start) {
            this->rgn_end = end;
            new = NULL;
            break;
        }

        new = &(*new)->rb_right;
    }

    if (new) {
        struct mblock_rgn *rgn;

        /* Allocate new node and link it at parent */
        rgn = kmem_cache_alloc(rgnmap->rm_cache);
        if (!rgn) {
            err = merr(ENOMEM);
            goto exit;
        }

        rgn->rgn_start = start;
        rgn->rgn_end = end;

        rb_link_node(&rgn->rgn_node, parent, new);
        rb_insert_color(&rgn->rgn_node, root);
    }

exit:
    mutex_unlock(&rgnmap->rm_lock);

    if (to_free)
        kmem_cache_free(rgnmap->rm_cache, to_free);

    return err;
}

static merr_t
mblock_rgn_free(struct mblock_rgnmap *rgnmap, uint32_t key)
{
    struct mblock_rgn *this, *that;
    struct rb_node **new, *parent;
    struct rb_node *nxtprv;
    struct rb_root *root;
    merr_t err = 0;

    assert(rgnmap && key > 0);

    this = that = NULL;
    parent = NULL;
    nxtprv = NULL;

    mutex_lock(&rgnmap->rm_lock);
    root = &rgnmap->rm_root;
    new = &root->rb_node;

    while (*new) {
        this = rb_entry(*new, struct mblock_rgn, rgn_node);
        parent = *new;

        if (key < this->rgn_start) {
            if (key == this->rgn_start - 1) {
                --this->rgn_start;
                nxtprv = rb_prev(*new);
                new = NULL;
                break;
            }
            new = &(*new)->rb_left;
        } else if (key >= this->rgn_end) {
            if (key == this->rgn_end) {
                ++this->rgn_end;
                nxtprv = rb_next(*new);
                new = NULL;
                break;
            }
            new = &(*new)->rb_right;
        } else {
            new = NULL;
            err = merr(ENOENT);
            break;
        }
    }

    if (nxtprv) {
        that = rb_entry(nxtprv, struct mblock_rgn, rgn_node);

        if (this->rgn_start == that->rgn_end) {
            this->rgn_start = that->rgn_start;
            rb_erase(&that->rgn_node, root);
        } else if (this->rgn_end == that->rgn_start) {
            this->rgn_end = that->rgn_end;
            rb_erase(&that->rgn_node, root);
        } else {
            that = NULL;
        }
    } else if (new) {
        struct mblock_rgn *rgn;

        rgn = kmem_cache_alloc(rgnmap->rm_cache);
        if (rgn) {
            rgn->rgn_start = key;
            rgn->rgn_end = key + 1;

            rb_link_node(&rgn->rgn_node, parent, new);
            rb_insert_color(&rgn->rgn_node, root);
        }
    }
    mutex_unlock(&rgnmap->rm_lock);

    if (that)
        kmem_cache_free(rgnmap->rm_cache, that);

    return err;
}

static merr_t
mblock_rgn_find(struct mblock_rgnmap *rgnmap, uint32_t key)
{
    struct mblock_rgn *this;
    struct rb_node *cur;

    assert(rgnmap && key > 0);

    mutex_lock(&rgnmap->rm_lock);
    cur = rgnmap->rm_root.rb_node;

    while (cur) {
        this = rb_entry(cur, struct mblock_rgn, rgn_node);

        if (key < this->rgn_start)
            cur = cur->rb_left;
        else if (key >= this->rgn_end)
            cur = cur->rb_right;
        else
            break;
    }

    mutex_unlock(&rgnmap->rm_lock);

    return cur ? merr(ENOENT) : 0;
}

/**
 * Mblock file meta interfaces.
 */

static HSE_ALWAYS_INLINE uint32_t
block_id(uint64_t mbid)
{
    return mbid & MBID_BLOCK_MASK;
}

static HSE_ALWAYS_INLINE off_t
block_off(uint64_t mbid, size_t mblocksz)
{
    return ((uint64_t)block_id(mbid)) << ilog2(mblocksz);
}

static HSE_ALWAYS_INLINE uint32_t
uniquifier(uint64_t mbid)
{
    return (mbid & MBID_UNIQ_MASK) >> MBID_UNIQ_SHIFT;
}

static off_t
mblock_meta_offset(uint64_t mbid)
{
    return MBLOCK_FILE_META_HDRLEN + (block_id(mbid) * omf_mblock_oid_len(MBLOCK_METAHDR_VERSION));
}

size_t
mblock_file_meta_len(size_t fszmax, size_t mblocksz, uint32_t version)
{
    size_t mblkc;

    mblkc = fszmax >> ilog2(mblocksz);

    return MBLOCK_FILE_META_HDRLEN + mblkc * omf_mblock_oid_len(version);
}

static merr_t
mblock_file_meta_format(struct mblock_file *mbfp, char *addr, struct mblock_filehdr *fh)
{
    omf_mblock_filehdr_pack(fh, addr);

    return mbfp->metaio.msync(addr, omf_mblock_filehdr_len(MBLOCK_METAHDR_VERSION), MS_SYNC);
}

static void
mblock_file_upgrade_log(char *ugaddr, uint64_t mbid, uint32_t wlen)
{
    struct mblock_oid_info mbinfo = { 0 };

    ugaddr += mblock_meta_offset(mbid);

    mbinfo.mb_oid = mbid;
    mbinfo.mb_wlen = wlen;
    omf_mblock_oid_pack(&mbinfo, ugaddr);
}

static merr_t
mblock_file_meta_load(struct mblock_file *mbfp, uint32_t version, bool gclose, bool rdonly)
{
    struct mblock_filehdr fh = {};
    char *addr, *end;
    size_t mblkc = 0;
    merr_t err;
    bool upgrade = (!!mbfp->meta_ugaddr && !rdonly);

    addr = mbfp->meta_addr;
    mbfp->uniq = 0;

    err = omf_mblock_filehdr_unpack(addr, version, gclose, &fh);
    if ((err && merr_errno(err) != ENOMSG) || (fh.fileid != mbfp->fileid))
        return err ?: merr(EBADMSG);

    /*
     * Likely crash while updating file header during mblock allocation.
     * Adding MBLOCK_FILE_UNIQ_DELTA to fh.uniq below takes care of this scenario.
     */
    if (ev(err)) {
        assert(merr_errno(err) == ENOMSG);
        err = 0;
    }

    if (upgrade)
        mblock_file_meta_format(mbfp, mbfp->meta_ugaddr, &fh);

    if (fh.uniq != 0)
        mbfp->uniq = fh.uniq + MBLOCK_FILE_UNIQ_DELTA;

    end = addr + mblock_file_meta_len(mbfp->fszmax, mbfp->mblocksz, version);
    addr += MBLOCK_FILE_META_HDRLEN;

    while (addr < end) {
        struct mblock_oid_info mbinfo;
        merr_t err;

        /* ENOMSG return indicates a likely crash while logging mblock commit/delete op */
        err = omf_mblock_oid_unpack(addr, version, gclose, &mbinfo);
        if (err && merr_errno(err) != ENOMSG)
            return err;

        if (!err && mbinfo.mb_oid != 0) {
            mblkc++; /* Debug */

            err = mblock_file_insert(mbfp, mbinfo.mb_oid);
            if (err)
                return merr(EBADMSG);

            atomic_set(mbfp->wlenv + block_id(mbinfo.mb_oid), mbinfo.mb_wlen);
            atomic_inc(&mbfp->mbcnt);
            atomic_add(&mbfp->wlen, mbinfo.mb_wlen & MBLOCK_WLEN_MASK);

            if (HSE_UNLIKELY(fh.uniq == 0))
                mbfp->uniq = max_t(uint32_t, mbfp->uniq, uniquifier(mbinfo.mb_oid) + 1);

            if (upgrade)
                mblock_file_upgrade_log(mbfp->meta_ugaddr, mbinfo.mb_oid, mbinfo.mb_wlen);
        } else if (err && !rdonly) {
            assert(merr_errno(err) == ENOMSG);
            omf_mblock_oid_pack_zero(addr);
            mbfp->metaio.msync(addr, omf_mblock_oid_len(MBLOCK_METAHDR_VERSION), MS_SYNC);
        }

        addr += omf_mblock_oid_len(version);
    }

    if (upgrade) {
        char *start;

        addr = mbfp->meta_ugaddr;
        start = (void *)((uintptr_t)addr & PAGE_MASK);
        end = addr + mblock_file_meta_len(mbfp->fszmax, mbfp->mblocksz, MBLOCK_METAHDR_VERSION);

        err = mbfp->metaio.msync(start, end - start, MS_SYNC);
        if (err)
            return err;
    }

    log_debug(
        "mclass %d, file-id %d found %lu valid mblocks, uniq %u", mbfp->mcid, mbfp->fileid, mblkc,
        mbfp->uniq);

    return 0;
}

static inline bool
mblock_oid_isvalid(uint64_t mbid, uint64_t omfid, uint32_t wlen, uint32_t omfwlen, bool exists)
{
    return (exists && mbid == omfid && wlen == omfwlen) || (0 == omfid && 0 == omfwlen);
}

static merr_t
mblock_file_meta_log(
    struct mblock_file *mbfp,
    uint64_t *mbidv,
    int mbidc,
    bool delete,
    const struct mblock_csum_props *csum)
{
    struct mblock_oid_info mbinfo;
    uint32_t wlen;
    merr_t err;
    char *addr;

    wlen = atomic_read(mbfp->wlenv + block_id(*mbidv));

    addr = mbfp->meta_addr;
    addr += mblock_meta_offset(*mbidv);

    mutex_lock(&mbfp->meta_lock);

    err = omf_mblock_oid_unpack(addr, MBLOCK_METAHDR_VERSION, true, &mbinfo);

    if (err || !mblock_oid_isvalid(*mbidv, mbinfo.mb_oid, wlen, mbinfo.mb_wlen, delete)) {
        mutex_unlock(&mbfp->meta_lock);
        return err ?: merr(EINVAL);
    }

    if (delete) {
        omf_mblock_oid_pack_zero(addr);
    } else {
        mbinfo.mb_oid = *mbidv;
        mbinfo.mb_wlen = wlen;
        mbinfo.mb_csum = *csum;
        omf_mblock_oid_pack(&mbinfo, addr);
    }

    err = mbfp->metaio.msync(addr, omf_mblock_oid_len(MBLOCK_METAHDR_VERSION), MS_SYNC);
    mutex_unlock(&mbfp->meta_lock);

    return err;
}

/**
 * Mblock checksum interfaces, see mblock_csum.h.
 */

static struct mblock_csumtab *
mblock_csumtab_find(struct mblock_file *mbfp, uint32_t block)
{
    struct rb_node *node;

    mutex_lock(&mbfp->csum_lock);
    node = mbfp->csum_root.rb_node;

    while (node) {
        struct mblock_csumtab *ct = rb_entry(node, struct mblock_csumtab, ct_node);

        if (block == ct->ct_block)
            break;

        node = (block < ct->ct_block) ? node->rb_left : node->rb_right;
    }
    mutex_unlock(&mbfp->csum_lock);

    return node ? rb_entry(node, struct mblock_csumtab, ct_node) : NULL;
}

/* Only the thread that writes the mblock uses its table. */
static struct mblock_csumtab *
mblock_csumtab_create(struct mblock_file *mbfp, uint64_t mbid)
{
    const size_t sz = mblock_csum_tbl_len(mbfp->mblocksz / PAGE_SIZE) * PAGE_SIZE;
    struct mblock_csumtab *ct;
    struct rb_node **new, *parent = NULL;

    ct = calloc(1, sizeof(*ct));
    if (!ct)
        return NULL;

    ct->ct_tbl = aligned_alloc(PAGE_SIZE, sz);
    if (!ct->ct_tbl) {
        free(ct);
        return NULL;
    }

    memset(ct->ct_tbl, 0, sz);
    ct->ct_block = block_id(mbid);
    ct->ct_csum.seed = mbid;

    mutex_lock(&mbfp->csum_lock);
    new = &mbfp->csum_root.rb_node;

    while (*new) {
        struct mblock_csumtab *this = rb_entry(*new, struct mblock_csumtab, ct_node);

        assert(this->ct_block != ct->ct_block);

        parent = *new;
        new = (ct->ct_block < this->ct_block) ? &parent->rb_left : &parent->rb_right;
    }

    rb_link_node(&ct->ct_node, parent, new);
    rb_insert_color(&ct->ct_node, &mbfp->csum_root);
    mutex_unlock(&mbfp->csum_lock);

    return ct;
}

static void
mblock_csumtab_destroy(struct mblock_file *mbfp, struct mblock_csumtab *ct)
{
    if (!ct)
        return;

    mutex_lock(&mbfp->csum_lock);
    rb_erase(&ct->ct_node, &mbfp->csum_root);
    mutex_unlock(&mbfp->csum_lock);

    free(ct->ct_tbl);
    free(ct);
}

/* Compute the checksums of data that goes to offset @off of the mblock.
 */
static merr_t
mblock_csum_add(
    struct mblock_file *mbfp,
    uint64_t mbid,
    const struct iovec *iov,
    int iovc,
    size_t off)
{
    struct mblock_csumtab *ct;
    char *bounce = NULL;
    size_t part = 0;
    uint32_t pg;

    if (!mbfp->csum)
        return 0;

    ct = mblock_csumtab_find(mbfp, block_id(mbid));
    if (!ct) {
        if (ev(off > 0))
            return 0; /* somebody adds to a committed mblock */

        ct = mblock_csumtab_create(mbfp, mbid);
        if (!ct)
            return merr(ENOMEM);
    } else if (ev(ct->ct_csum.type != MBLOCK_CSUM_NONE)) {
        /* The new data overwrites the table that is on media. */
        if (ct->ct_csum.seed != mbid) {
            mblock_csumtab_destroy(mbfp, ct);
            return 0; /* somebody adds to a clone */
        }

        ct->ct_csum.type = MBLOCK_CSUM_NONE;
    }

    pg = off / PAGE_SIZE;

    for (int i = 0; i < iovc; i++) {
        const char *buf = iov[i].iov_base;
        size_t len = iov[i].iov_len;

        while (len > 0) {
            const size_t n = min_t(size_t, len, PAGE_SIZE - part);
            const char *page = buf;

            /* Usually, the buffers have whole pages. */
            if (HSE_UNLIKELY(n < PAGE_SIZE)) {
                if (!bounce) {
                    bounce = malloc(PAGE_SIZE);
                    if (!bounce)
                        return merr(ENOMEM);
                }

                memcpy(bounce + part, buf, n);
                page = bounce;
            }

            part = (part + n) % PAGE_SIZE;
            buf += n;
            len -= n;

            if (part == 0) {
                mblock_csum_set(ct->ct_tbl, pg, mblock_csum_page(ct->ct_csum.seed, pg, page));
                pg++;
            }
        }
    }

    assert(part == 0);
    free(bounce);

    return 0;
}

/* Write the checksums of an mblock after its data, as the last step before it is synced.
 */
static merr_t
mblock_csum_write(struct mblock_file *mbfp, uint64_t mbid, struct mblock_csumtab *ct)
{
    const uint32_t wlen = mblock_wlen_get(mbfp, mbid);
    const uint32_t tblpgc = mblock_csum_tbl_len(wlen / PAGE_SIZE);
    struct iovec iov;
    merr_t err;

    if (tblpgc == 0)
        return 0;

    /* The caller should have left room for it, see mblock_csum_data_max(). */
    if (ev(wlen + tblpgc * PAGE_SIZE > mbfp->mblocksz))
        return 0;

    for (uint32_t i = 0; i < tblpgc; i++)
        mblock_csum_tbl_seal(ct->ct_csum.seed, i, (char *)ct->ct_tbl + i * PAGE_SIZE);

    iov.iov_base = ct->ct_tbl;
    iov.iov_len = tblpgc * PAGE_SIZE;

    err = mbfp->dataio.write(
        mbfp->fd, block_off(mbid, mbfp->mblocksz) + wlen, &iov, 1, 0, NULL);
    if (err)
        return err;

    mblock_file_written(mbfp);

    ct->ct_csum.pg = wlen / PAGE_SIZE;
    ct->ct_csum.type = MBLOCK_CSUM_CRC32C;

    return 0;
}

merr_t
mblock_csum_spoil(struct mblock_file *mbfp, uint64_t mbid, uint32_t pg, uint32_t cnt)
{
    struct mblock_csumtab *ct;

    INVARIANT(mbfp);

    if (!mbfp->csum)
        return merr(ENOTSUP);

    if (pg + cnt > mblock_wlen_get(mbfp, mbid) / PAGE_SIZE)
        return merr(EINVAL);

    ct = mblock_csumtab_find(mbfp, block_id(mbid));
    if (!ct || ct->ct_csum.type != MBLOCK_CSUM_NONE)
        return merr(EINVAL);

    for (; cnt > 0; pg++, cnt--)
        mblock_csum_set(ct->ct_tbl, pg, mblock_csum_spoiled(mblock_csum_get(ct->ct_tbl, pg)));

    return 0;
}

merr_t
mblock_csum_inherit(
    struct mblock_file *mbfp,
    uint64_t mbid,
    const struct mblock_csum_props *csum)
{
    struct mblock_csumtab *ct;

    ct = mblock_csumtab_create(mbfp, mbid);
    if (!ct)
        return merr(ENOMEM);

    ct->ct_csum = *csum;

    return 0;
}

/**
 * Mblock file interfaces.
 */

void
mblock_wlen_set(
    struct mblock_file *mbfp,
    uint64_t mbid,
    uint32_t wlen,
    bool prealloced,
    bool punched)
{
    INVARIANT(mbfp);
    INVARIANT(wlen <= mbfp->mblocksz);

    if (prealloced)
        wlen |= (1U << MBLOCK_WLEN_PREALLOC_SHIFT);

    if (punched)
        wlen |= (1U << MBLOCK_WLEN_PUNCH_SHIFT);

    atomic_set(mbfp->wlenv + block_id(mbid), wlen);
}

static HSE_ALWAYS_INLINE uint32_t
mblock_wlen_get(const struct mblock_file *mbfp, uint64_t mbid)
{
    return atomic_read(mbfp->wlenv + block_id(mbid)) & MBLOCK_WLEN_MASK;
}

static HSE_ALWAYS_INLINE bool
mblock_is_prealloced(const struct mblock_file *mbfp, uint64_t mbid)
{
    const uint32_t wlen = atomic_read(mbfp->wlenv + block_id(mbid));

    return ((wlen & MBLOCK_WLEN_PREALLOC_MASK) >> MBLOCK_WLEN_PREALLOC_SHIFT) == 1;
}

static HSE_ALWAYS_INLINE bool
mblock_is_punched(const struct mblock_file *mbfp, uint64_t mbid)
{
    const uint32_t wlen = atomic_read(mbfp->wlenv + block_id(mbid));

    return ((wlen & MBLOCK_WLEN_PUNCH_MASK) >> MBLOCK_WLEN_PUNCH_SHIFT) == 1;
}

static HSE_ALWAYS_INLINE void
mblock_wlen_add(struct mblock_file *mbfp, uint64_t mbid, uint32_t len)
{
    bool prealloc = mblock_is_prealloced(mbfp, mbid);
    uint32_t wlen = mblock_wlen_get(mbfp, mbid);

    assert(!mblock_is_punched(mbfp, mbid));

    mblock_wlen_set(mbfp, mbid, wlen + len, prealloc, false);
}

merr_t
mblock_file_open(
    struct mblock_fset *mbfsp,
    struct media_class *mc,
    struct mblock_file_params *params,
    int flags,
    uint32_t version,
    struct mblock_file **handle)
{
    struct mblock_file *mbfp;
    enum mclass_id mcid;
    int fd, rc, dirfd, mmapc, wlenc, fileid;
    merr_t err = 0;
    char name[32];
    bool create = (flags & O_CREAT), rdonly = ((flags & O_ACCMODE) == O_RDONLY);
    size_t sz, mblocksz, fszmax;

    if (!mbfsp || !mc || !handle || !params)
        return merr(EINVAL);

    INVARIANT(params->rmcache && params->meta_addr);

    mblocksz = params->mblocksz;
    fszmax = params->fszmax;
    fileid = params->fileid;

    mcid = mclass_id(mc);
    dirfd = mclass_dirfd(mc);
    snprintf(name, sizeof(name), "%s-%s-%d-%d", MBLOCK_FILE_PFX, "data", mcid, fileid);

    rc = faccessat(dirfd, name, F_OK, 0);
    if (rc == -1 && errno == ENOENT && !create)
        return merr(ENOENT);
    if (rc == 0 && create)
        return merr(EEXIST);

    mmapc = fszmax >> mblock_mmap_cshift(mblocksz);
    wlenc = fszmax >> ilog2(mblocksz);

    sz = sizeof(*mbfp);
    sz += roundup(wlenc * sizeof(*mbfp->wlenv), __alignof__(*mbfp->mmapv));
    sz += mmapc * sizeof(*mbfp->mmapv);
    sz = roundup(sz, __alignof__(*mbfp));

    assert(__alignof__(*mbfp) >= __alignof__(*mbfp->mmapv));

    mbfp = aligned_alloc(__alignof__(*mbfp), sz);
    if (!mbfp)
        return merr(ENOMEM);

    memset(mbfp, 0, sz);
    mbfp->fd = -1;
    mbfp->mbfsp = mbfsp;
    mbfp->meta_addr = params->meta_addr;
    mbfp->fileid = fileid;
    mbfp->mcid = mcid;
    mbfp->mblocksz = mblocksz;
    mbfp->dataio = io_sync_ops;
    mbfp->metaio = *params->metaio;

    mbfp->lazysync = mclass_lazysync(mc);

    mutex_init(&mbfp->csum_lock);
    mbfp->csum_root = RB_ROOT;
    mbfp->csum = params->csum;

    mbfp->fszmax = fszmax;
    err = mblock_rgnmap_init(mbfp, params->rmcache);
    if (err) {
        free(mbfp);
        return err;
    }

    mbfp->wlenv = (void *)(mbfp + 1);

    if (create) {
        struct mblock_filehdr fh = {};

        fh.fileid = fileid;
        err = mblock_file_meta_format(mbfp, mbfp->meta_addr, &fh);
    } else {
        mbfp->meta_ugaddr = params->meta_ugaddr;
        err = mblock_file_meta_load(mbfp, version, params->gclose, rdonly);
        if (!err && mbfp->meta_ugaddr)
            mbfp->meta_addr = mbfp->meta_ugaddr;
    }
    if (err)
        goto err_exit;

    fd = openat(dirfd, name, flags | (mbfp->lazysync ? 0 : O_SYNC), S_IRUSR | S_IWUSR);
    if (fd < 0) {
        err = merr(errno);
        goto err_exit;
    }
    mbfp->fd = fd;

    /* ftruncate to the maximum size to make it a sparse file */
    if (!rdonly) {
        rc = ftruncate(fd, mbfp->fszmax);
        if (rc == -1) {
            err = merr(errno);
            goto err_exit;
        }
    }

    mutex_init(&mbfp->uniq_lock);
    mutex_init(&mbfp->meta_lock);
    mutex_init(&mbfp->sync_lock);

    mutex_init(&mbfp->mmap_lock);
    mbfp->mmapc = mmapc;
    mbfp->mmapv = (void *)roundup((uintptr_t)(mbfp->wlenv + wlenc), __alignof__(*mbfp->mmapv));

    *handle = mbfp;

    return 0;

err_exit:
    mblock_file_close(mbfp);

    if (create)
        unlinkat(dirfd, name, 0);

    return err;
}

void
mblock_file_close(struct mblock_file *mbfp)
{
    struct mblock_csumtab *ct, *nextct;
    struct mblock_rgnmap *rgnmap;
    struct mblock_rgn *rgn, *next;

    if (!mbfp)
        return;

    rgnmap = &mbfp->rgnmap;

    rbtree_postorder_for_each_entry_safe(rgn, next, &rgnmap->rm_root, rgn_node)
        kmem_cache_free(rgnmap->rm_cache, rgn);

    rgnmap->rm_cache = NULL;

    rbtree_postorder_for_each_entry_safe(ct, nextct, &mbfp->csum_root, ct_node) {
        free(ct->ct_tbl);
        free(ct);
    }

    mblock_file_unmap(mbfp);

    if (mbfp->fd != -1) {
        fsync(mbfp->fd);
        close(mbfp->fd);
    }

    free(mbfp);
}

merr_t
mblock_file_insert(struct mblock_file *mbfp, uint64_t mbid)
{
    return mblock_rgn_insert(&mbfp->rgnmap, block_id(mbid) + 1);
}

static merr_t
mblock_uniq_gen(struct mblock_file *mbfp, uint32_t *uniqout)
{
    uint32_t uniq;
    merr_t err = 0;

    mutex_lock(&mbfp->uniq_lock);

    uniq = ++mbfp->uniq;
    if (uniq % MBLOCK_FILE_UNIQ_DELTA == 0) {
        struct mblock_filehdr fh = {};

        fh.fileid = mbfp->fileid;
        fh.uniq = uniq;

        err = mblock_file_meta_format(mbfp, mbfp->meta_addr, &fh);
    }

    mutex_unlock(&mbfp->uniq_lock);

    if (!err && uniqout)
        *uniqout = uniq;

    return err;
}

merr_t
mblock_file_alloc(struct mblock_file *mbfp, uint32_t flags, int mbidc, uint64_t *mbidv)
{
    bool prealloc, punch_hole;
    uint32_t block, uniq;
    uint64_t mbid;
    merr_t err;

    INVARIANT(mbfp && mbidv && mbidc == 1);

    prealloc = (flags & MPOOL_MBLOCK_PREALLOC);
    punch_hole = (flags & MPOOL_MBLOCK_PUNCH_HOLE);

    if (prealloc && punch_hole)
        return merr(EINVAL);

    block = mblock_rgn_alloc(&mbfp->rgnmap);
    if (block == 0)
        return merr(ENOSPC);

    err = mblock_uniq_gen(mbfp, &uniq);
    if (err) {
        mblock_rgn_free(&mbfp->rgnmap, block);
        return err;
    }

    if ((mbfp->fileid & (MBID_FILEID_MASK >> MBID_FILEID_SHIFT)) != mbfp->fileid ||
        (mbfp->mcid & (MBID_MCID_MASK >> MBID_MCID_SHIFT)) != mbfp->mcid ||
        ((block - 1) & MBID_BLOCK_MASK) != block - 1)
    {
        mblock_rgn_free(&mbfp->rgnmap, block);
        return merr(EBUG);
    }

    mbid = 0;
    mbid |= ((uint64_t)uniq << MBID_UNIQ_SHIFT);
    mbid |= ((uint64_t)mbfp->fileid << MBID_FILEID_SHIFT);
    mbid |= ((uint64_t)mbfp->mcid << MBID_MCID_SHIFT);
    mbid |= (block - 1);

    if (prealloc) {
        int rc;

        rc = posix_fallocate(mbfp->fd, block_off(mbid, mbfp->mblocksz), mbfp->mblocksz);
        if (ev(rc != 0)) /* advisory */
            prealloc = false;
    } else if (punch_hole) {
        int rc;

        rc = fallocate(
            mbfp->fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, block_off(mbid, mbfp->mblocksz),
            mbfp->mblocksz);
        if (rc == -1) {
            mblock_rgn_free(&mbfp->rgnmap, block);
            return merr(errno);
        }
    }

    /* Unconditionally clearing the punch bit as the entire mblock is punched when
     * PUNCH_HOLE flag is set and an mblock can be written only sequentially.
     */
    mblock_wlen_set(mbfp, mbid, 0, prealloc, false);
    atomic_inc(&mbfp->mbcnt);

    *mbidv = mbid;

    return 0;
}

static merr_t
mblock_file_meta_validate(
    const struct mblock_file *mbfp,
    uint64_t *mbidv,
    int mbidc,
    bool exists,
    struct mblock_csum_props *csum)
{
    struct mblock_oid_info mbinfo;
    uint32_t wlen;
    merr_t err;
    char *addr;

    INVARIANT(mbfp && mbidv && mbidc == 1);

    wlen = atomic_read(mbfp->wlenv + block_id(*mbidv));

    addr = mbfp->meta_addr;
    addr += mblock_meta_offset(*mbidv);

    err = omf_mblock_oid_unpack(addr, MBLOCK_METAHDR_VERSION, true, &mbinfo);

    if (!err && !mblock_oid_isvalid(*mbidv, mbinfo.mb_oid, wlen, mbinfo.mb_wlen, exists)) {
        if (exists && *mbidv != mbinfo.mb_oid)
            err = (mbinfo.mb_oid != 0) ? merr(ENOENT) : 0;
        else
            err = merr(EINVAL);
    }

    if (!err)
        *csum = mbinfo.mb_csum; /* all zero if the mblock isn't committed */

    return err;
}

static merr_t
mblock_alen_get(struct mblock_file *mbfp, uint64_t mbid, uint32_t *alen)
{
    off_t start, cur, end;
    size_t mblocksz;

    INVARIANT(mbfp && alen);

    mblocksz = mbfp->mblocksz;
    start = block_off(mbid, mblocksz);
    end = start + mblocksz - 1;

    cur = lseek(mbfp->fd, start, SEEK_SET);

    *alen = mblocksz;
    while ((cur = lseek(mbfp->fd, cur, SEEK_HOLE)) >= 0) {
        off_t hole_start = cur;

        if (hole_start > end)
            break;

        cur = lseek(mbfp->fd, cur, SEEK_DATA);
        if (cur > end || (cur < 0 && errno == ENXIO)) {
            assert(hole_start <= end);
            *alen -= (end - hole_start + 1);
            cur = 0;
            break;
        }

        assert(hole_start <= cur);
        *alen -= (cur - hole_start);
    }

    return cur < 0 ? merr(errno) : 0;
}

merr_t
mblock_file_find(struct mblock_file *mbfp, uint64_t *mbidv, int mbidc, struct mblock_props *props)
{
    struct mblock_csum_props csum;
    merr_t err, err2;
    uint32_t block;

    INVARIANT(mbfp && mbidv && mbidc == 1);

    block = block_id(*mbidv);

    mutex_lock(&mbfp->meta_lock);
    err = mblock_rgn_find(&mbfp->rgnmap, block + 1);
    if (err && merr_errno(err) != ENOENT) {
        mutex_unlock(&mbfp->meta_lock);
        return err;
    }

    err2 = mblock_file_meta_validate(mbfp, mbidv, mbidc, !err, &csum);
    if (!err && !err2 && props) {
        uint32_t alen = 0;

        props->mpr_csum = csum;

        props->mpr_objid = *mbidv;
        props->mpr_mclass = mcid_to_mclass(mbfp->mcid);
        props->mpr_write_len = mblock_wlen_get(mbfp, *mbidv);

        if (mblock_is_punched(mbfp, *mbidv)) {
            err2 = mblock_alen_get(mbfp, *mbidv, &alen);
            if (!err2 && csum.type != MBLOCK_CSUM_NONE)
                alen -= min_t(uint32_t, alen, mblock_csum_tbl_len(csum.pg) * PAGE_SIZE);
            if (!err2 && mblock_is_prealloced(mbfp, *mbidv))
                alen += (mbfp->mblocksz - props->mpr_write_len);
        } else if (mblock_is_prealloced(mbfp, *mbidv)) {
            alen = mbfp->mblocksz;
        } else {
            alen = props->mpr_write_len;
        }

        assert(alen <= mbfp->mblocksz);
        props->mpr_alloc_cap = alen;
    }
    mutex_unlock(&mbfp->meta_lock);

    return err2 ?: err;
}

void
mblock_file_written(struct mblock_file *mbfp)
{
    if (mbfp->lazysync)
        atomic_set_rel(&mbfp->unsynced, 1);
}

/* Make all writes durable that completed before this call.
 *
 * A caller that finds nothing to sync must still take the lock, because its
 * data may be a part of a sync that is in progress.
 */
static merr_t
mblock_file_sync(struct mblock_file *mbfp)
{
    merr_t err;

    if (!mbfp->lazysync)
        return 0;

    mutex_lock(&mbfp->sync_lock);
    if (!mbfp->sync_err && atomic_cas(&mbfp->unsynced, 1, 0)) {
        if (fdatasync(mbfp->fd) == -1)
            mbfp->sync_err = merr(errno);
    }
    err = mbfp->sync_err;
    mutex_unlock(&mbfp->sync_lock);

    return err;
}

merr_t
mblock_file_seal(struct mblock_file *mbfp, uint64_t mbid)
{
    struct mblock_csumtab *ct;

    INVARIANT(mbfp);

    /* It has no table if it is empty.  A clone, or an mblock that is already sealed, has it on
     * media.
     */
    ct = mblock_csumtab_find(mbfp, block_id(mbid));
    if (!ct || ct->ct_csum.type != MBLOCK_CSUM_NONE)
        return 0;

    return mblock_csum_write(mbfp, mbid, ct);
}

merr_t
mblock_file_commit(struct mblock_file *mbfp, uint64_t *mbidv, int mbidc)
{
    struct mblock_csum_props csum = { 0 };
    struct mblock_csumtab *ct;
    bool delete = false;
    uint32_t block;
    merr_t err;

    INVARIANT(mbfp && mbidv && mbidc == 1);

    block = block_id(*mbidv);

    err = mblock_rgn_find(&mbfp->rgnmap, block + 1);
    if (err)
        return err;

    hse_wmesg_tls = "mbcommit";

    err = mblock_file_seal(mbfp, *mbidv);

    ct = mblock_csumtab_find(mbfp, block);
    if (ct)
        csum = ct->ct_csum;

    if (!err)
        err = mblock_file_sync(mbfp);
    if (!err)
        err = mblock_file_meta_log(mbfp, mbidv, mbidc, delete, &csum);
    if (!err)
        mblock_csumtab_destroy(mbfp, ct);

    hse_wmesg_tls = "-";

    return err;
}

merr_t
mblock_file_delete(struct mblock_file *mbfp, uint64_t *mbidv, int mbidc)
{
    uint32_t block;
    size_t mblocksz;
    merr_t err;
    int rc;

    INVARIANT(mbfp && mbidv && mbidc == 1);

    block = block_id(*mbidv);
    err = mblock_rgn_find(&mbfp->rgnmap, block + 1);
    if (err)
        return err;

    err = mblock_file_meta_log(mbfp, mbidv, mbidc, true, NULL);
    if (err)
        return err;

    mblock_csumtab_destroy(mbfp, mblock_csumtab_find(mbfp, block));

    mblocksz = mbfp->mblocksz;
    rc = fallocate(
        mbfp->fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, block_off(*mbidv, mblocksz),
        mblocksz);
    ev(rc);

    atomic_sub(&mbfp->wlen, mblock_wlen_get(mbfp, *mbidv));

    /* Clear prelloc and punch bits at delete
     */
    mblock_wlen_set(mbfp, *mbidv, 0, false, false);
    atomic_dec(&mbfp->mbcnt);

    err = mblock_rgn_free(&mbfp->rgnmap, block + 1);
    if (err)
        return err;

    return 0;
}

merr_t
mblock_punch(struct mblock_file *mbfp, uint64_t mbid, off_t off, size_t len)
{
    struct mblock_oid_info mbinfo;
    uint32_t block;
    bool prealloced;
    size_t wlen, tail = 0;
    merr_t err;
    char *addr;

    INVARIANT(mbfp);

    if (!PAGE_ALIGNED(off) || !PAGE_ALIGNED(len))
        return merr(EINVAL);

    wlen = mblock_wlen_get(mbfp, mbid);

    if (off < 0 || off >= wlen || off + len > wlen)
        return merr(EINVAL);

    block = block_id(mbid);
    err = mblock_rgn_find(&mbfp->rgnmap, block + 1);
    if (err)
        return err;

    addr = mbfp->meta_addr;
    addr += mblock_meta_offset(mbid);

    mutex_lock(&mbfp->meta_lock);
    err = omf_mblock_oid_unpack(addr, MBLOCK_METAHDR_VERSION, true, &mbinfo);
    mutex_unlock(&mbfp->meta_lock);
    if (err)
        return err;

    prealloced = mblock_is_prealloced(mbfp, mbid);

    /* Adjust wlen if the punch range includes the end of an mblock */
    if (len == 0 || off + len == wlen) {
        size_t end = prealloced ? mbfp->mblocksz : wlen;

        /* The checksums are after the data.  What is left of the mblock still needs them. */
        if (mbinfo.mb_csum.type != MBLOCK_CSUM_NONE) {
            const size_t tbloff = mbinfo.mb_csum.pg * PAGE_SIZE;
            const size_t tblend = tbloff + mblock_csum_tbl_len(mbinfo.mb_csum.pg) * PAGE_SIZE;

            if (off == 0) {
                memset(&mbinfo.mb_csum, 0, sizeof(mbinfo.mb_csum));
                end = max_t(size_t, end, tblend);
            } else {
                tail = prealloced ? mbfp->mblocksz - tblend : 0;
                end = tbloff;
            }
        }

        len = end - off;
        assert(PAGE_ALIGNED(len));

        wlen = off;
        prealloced = false;
    }

    mblock_wlen_set(mbfp, mbid, wlen, prealloced, true);

    mbinfo.mb_oid = mbid;
    mbinfo.mb_wlen = atomic_read(mbfp->wlenv + block);

    mutex_lock(&mbfp->meta_lock);
    omf_mblock_oid_pack(&mbinfo, addr);
    err = mbfp->metaio.msync(addr, omf_mblock_oid_len(MBLOCK_METAHDR_VERSION), MS_SYNC);
    mutex_unlock(&mbfp->meta_lock);

    if (!err) {
        int rc;

        rc = fallocate(
            mbfp->fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
            off + block_off(mbid, mbfp->mblocksz), len);
        if (rc == 0 && tail > 0)
            rc = fallocate(
                mbfp->fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                block_off(mbid, mbfp->mblocksz) + mbfp->mblocksz - tail, tail);

        err = rc < 0 ? merr(errno) : 0;
    }

    return err;
}

static merr_t
iov_len_get(const struct iovec *iov, int iovc, size_t *tlen)
{
    uintptr_t align = 0;
    size_t len = 0;
    int i;

    for (i = 0; i < iovc; i++) {
        align |= (uintptr_t)iov[i].iov_base;
        len += iov[i].iov_len;
    }

    if (!PAGE_ALIGNED(align))
        return merr(EINVAL);

    *tlen = len;

    return 0;
}

merr_t
mblock_read_prep(
    struct mblock_file *mbfp,
    uint64_t mbid,
    const struct iovec *iov,
    int iovc,
    off_t off,
    struct mblock_io *io)
{
    uint32_t block;
    off_t roff, eoff;
    size_t len = 0, mblocksz, wlen;
    merr_t err;

    INVARIANT(mbfp && iov);

    if (!PAGE_ALIGNED(off))
        return merr(EINVAL);

    block = block_id(mbid);
    err = mblock_rgn_find(&mbfp->rgnmap, block + 1);
    if (err)
        return err;

    wlen = mblock_wlen_get(mbfp, mbid);

    mblocksz = mbfp->mblocksz;
    roff = block_off(mbid, mblocksz);
    eoff = roff + wlen - 1;
    roff += off;

    err = iov_len_get(iov, iovc, &len);
    if (err)
        return err;

    if (!PAGE_ALIGNED(len) || (roff + len - 1 > eoff)) {
        log_err(
            "Failed mblock read check: len %ld roff %ld eoff %ld block %u wlen %ld", len, roff,
            eoff, block, wlen);
        return merr(EINVAL);
    }

    io->mbfp = mbfp;
    io->fd = mbfp->fd;
    io->off = roff;
    io->len = len;

    return 0;
}

merr_t
mblock_read(struct mblock_file *mbfp, uint64_t mbid, const struct iovec *iov, int iovc, off_t off)
{
    struct mblock_io io;
    size_t rdlen = 0;
    merr_t err;

    if (iovc == 0)
        return 0;

    err = mblock_read_prep(mbfp, mbid, iov, iovc, off, &io);
    if (err)
        return err;

    hse_wmesg_tls = "mbread";
    err = mbfp->dataio.read(io.fd, io.off, iov, iovc, 0, &rdlen);
    hse_wmesg_tls = "-";

    /* The file is as large as the space that was allocated from it, unless somebody
     * truncated it.
     */
    if (!err && ev(rdlen != io.len))
        err = merr(EIO);

    return err;
}

merr_t
mblock_evict(struct mblock_file *mbfp, uint64_t mbid, off_t off, size_t len)
{
    int rc;

    INVARIANT(mbfp);

    if (off < 0 || off + len > mbfp->mblocksz)
        return merr(EINVAL);

    rc = posix_fadvise(
        mbfp->fd, block_off(mbid, mbfp->mblocksz) + off, len, POSIX_FADV_DONTNEED);

    return rc ? merr(rc) : 0;
}

static merr_t
mblock_write_check(
    struct mblock_file *mbfp,
    uint64_t mbid,
    const struct iovec *iov,
    int iovc,
    struct mblock_io *io)
{
    uint32_t block;
    size_t len = 0, mblocksz;
    off_t woff, eoff, off;
    merr_t err;

    INVARIANT(mbfp && iov);

    block = block_id(mbid);
    err = mblock_rgn_find(&mbfp->rgnmap, block + 1);
    if (err)
        return err;

    off = mblock_wlen_get(mbfp, mbid);
    assert(PAGE_ALIGNED(off));

    mblocksz = mbfp->mblocksz;
    woff = block_off(mbid, mblocksz);
    eoff = woff + mblocksz - 1;
    woff += off;

    err = iov_len_get(iov, iovc, &len);
    if (err)
        return err;

    if (!PAGE_ALIGNED(len) || (woff + len - 1 > eoff)) {
        log_err(
            "Failed mblock write check: len %ld woff %ld eoff %ld block %u", len, woff, eoff,
            block);
        return merr(EINVAL);
    }

    io->mbfp = mbfp;
    io->fd = mbfp->fd;
    io->off = woff;
    io->len = len;

    return 0;
}

merr_t
mblock_write_prep(
    struct mblock_file *mbfp,
    uint64_t mbid,
    const struct iovec *iov,
    int iovc,
    struct mblock_io *io)
{
    merr_t err;

    err = mblock_write_check(mbfp, mbid, iov, iovc, io);
    if (err)
        return err;

    err = mblock_csum_add(mbfp, mbid, iov, iovc, mblock_wlen_get(mbfp, mbid));
    if (err)
        return err;

    mblock_wlen_add(mbfp, mbid, io->len);
    atomic_add(&mbfp->wlen, io->len);

    return 0;
}

merr_t
mblock_write(struct mblock_file *mbfp, uint64_t mbid, const struct iovec *iov, int iovc)
{
    struct mblock_io io;
    merr_t err;

    if (iovc == 0)
        return 0;

    err = mblock_write_check(mbfp, mbid, iov, iovc, &io);
    if (err)
        return err;

    err = mblock_csum_add(mbfp, mbid, iov, iovc, mblock_wlen_get(mbfp, mbid));
    if (err)
        return err;

    hse_wmesg_tls = "mbwrite";
    err = mbfp->dataio.write(io.fd, io.off, iov, iovc, 0, NULL);
    hse_wmesg_tls = "-";

    if (!err) {
        mblock_file_written(mbfp);
        mblock_wlen_add(mbfp, mbid, io.len);
        atomic_add(&mbfp->wlen, io.len);
    }

    return err;
}

static HSE_ALWAYS_INLINE size_t
mblock_mmap_csize(size_t mblocksz)
{
    return mblocksz * MBLOCK_MMAP_CHUNK_MAX;
}

static HSE_ALWAYS_INLINE uint64_t
mblock_mmap_cmask(size_t mblocksz)
{
    return ~(mblock_mmap_csize(mblocksz) - 1);
}

static HSE_ALWAYS_INLINE int
mblock_mmap_cshift(size_t mblocksz)
{
    return ilog2(mblock_mmap_csize(mblocksz));
}

static HSE_ALWAYS_INLINE uint32_t
chunk_idx(uint64_t mbid, size_t mblocksz)
{
    return block_off(mbid, mblocksz) >> mblock_mmap_cshift(mblocksz);
}

static HSE_ALWAYS_INLINE off_t
chunk_start_off(uint64_t mbid, size_t mblocksz)
{
    return block_off(mbid, mblocksz) & mblock_mmap_cmask(mblocksz);
}

static HSE_ALWAYS_INLINE off_t
chunk_off(uint64_t mbid, size_t mblocksz)
{
    return block_off(mbid, mblocksz) ^ chunk_start_off(mbid, mblocksz);
}

merr_t
mblock_map_getbase(struct mblock_file *mbfp, uint64_t mbid, char **addr_out, uint32_t *wlen)
{
    struct mblock_mmap *map;
    char *addr;
    int cidx, rc;
    off_t soff, off;
    size_t mblocksz;
    merr_t err = 0;

    INVARIANT(mbfp && addr_out);

    mblocksz = mbfp->mblocksz;
    cidx = chunk_idx(mbid, mblocksz);
    map = &mbfp->mmapv[cidx];

    soff = chunk_start_off(mbid, mblocksz);
    off = chunk_off(mbid, mblocksz);

    hse_wmesg_tls = "mbmapget";

    mutex_lock(&mbfp->mmap_lock);
    addr = map->addr;
    if (!addr) {
        /* Setup map */
        err = mbfp->dataio.mmap(
            (void **)&addr, mblock_mmap_csize(mblocksz), PROT_READ, MAP_SHARED, mbfp->fd, soff);
        if (err)
            goto exit;

        rc = madvise(addr, mblock_mmap_csize(mblocksz), MADV_RANDOM);
        if (rc) {
            err = merr(errno);
            goto exit;
        }

        map->addr = addr;
        assert(map->ref == 0);
        map->ref = 1;
    } else {
        assert(map->ref >= 1);
        ++map->ref;

        rc = mprotect(addr + off, mbfp->mblocksz, PROT_READ);
        if (rc)
            err = merr(errno);
    }
exit:
    mutex_unlock(&mbfp->mmap_lock);

    hse_wmesg_tls = "-";

    if (!err) {
        *addr_out = addr + off;
        *wlen = mblock_wlen_get(mbfp, mbid);
    }

    return err;
}

merr_t
mblock_unmap(struct mblock_file *mbfp, uint64_t mbid)
{
    struct mblock_mmap *map;
    char *addr;
    int cidx;
    size_t mblocksz;
    merr_t err = 0;

    INVARIANT(mbfp);

    mblocksz = mbfp->mblocksz;
    cidx = chunk_idx(mbid, mblocksz);
    map = &mbfp->mmapv[cidx];

    hse_wmesg_tls = "mbunmap";

    mutex_lock(&mbfp->mmap_lock);
    addr = map->addr;
    assert(addr);
    if (--map->ref == 0) {
        int rc;

        rc = madvise(addr, mblock_mmap_csize(mblocksz), MADV_DONTNEED);
        ev(rc);

        err = mbfp->dataio.munmap(addr, mblock_mmap_csize(mblocksz));
        if (!err)
            map->addr = NULL;
    }
    mutex_unlock(&mbfp->mmap_lock);

    hse_wmesg_tls = "-";

    return err;
}

static void
mblock_file_unmap(struct mblock_file *mbfp)
{
    struct mblock_mmap *map;
    int i;

    if (!mbfp)
        return;

    mutex_lock(&mbfp->mmap_lock);
    for (i = 0; i < mbfp->mmapc; i++) {
        char *addr;

        map = &mbfp->mmapv[i];

        addr = map->addr;
        if (addr) {
            int rc;

            log_warn(
                "Leaked map mcid %d fileid %d chunk-id %d ref %lu", mbfp->mcid, mbfp->fileid, i,
                map->ref);

            rc = munmap(addr, mblock_mmap_csize(mbfp->mblocksz));
            ev(rc);

            map->addr = NULL;
            map->ref = 0;
        }
    }
    mutex_unlock(&mbfp->mmap_lock);
}

merr_t
mblock_file_info_get(const struct mblock_file *mbfp, struct mblock_file_info *info)
{
    struct stat sbuf;
    int rc;

    INVARIANT(mbfp);
    INVARIANT(info);

    rc = fstat(mbfp->fd, &sbuf);
    if (rc == -1)
        return merr(errno);

    info->allocated = S_BLKSIZE * sbuf.st_blocks;
    info->used = atomic_read(&mbfp->wlen);

    return 0;
}

merr_t
mblock_info_get(struct mblock_file *mbfp, uint64_t mbid, struct mblock_file_mbinfo *mbinfo)
{
    uint32_t block;
    merr_t err;

    block = block_id(mbid);
    err = mblock_rgn_find(&mbfp->rgnmap, block + 1);
    if (err)
        return err;

    mbinfo->fd = mbfp->fd;
    mbinfo->off = block_off(mbid, mbfp->mblocksz);
    mbinfo->wlen = mblock_wlen_get(mbfp, mbid);

    return 0;
}
