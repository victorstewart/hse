/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2022 Micron Technology, Inc.
 */

#define MTF_MOCK_IMPL_mblk_desc

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/mman.h>

#include <hse/error/merr.h>
#include <hse/ikvdb/limits.h>
#include <hse/logging/logging.h>
#include <hse/mpool/mblock_csum.h>
#include <hse/mpool/mpool.h>
#include <hse/mpool/mpool_damage.h>
#include <hse/mpool/mpool_structs.h>
#include <hse/util/alloc.h>
#include <hse/util/assert.h>
#include <hse/util/base.h>
#include <hse/util/compiler.h>
#include <hse/util/event_counter.h>
#include <hse/util/minmax.h>
#include <hse/util/page.h>

#include "kvs_mblk_desc.h"

#ifndef MADV_POPULATE_READ
#define MADV_POPULATE_READ (22)
#endif

/* The largest folio of the page cache, see mblk_evict(). */
#define MBLK_EVICT_PAGES ((2ul << 20) / PAGE_SIZE)

/* How often to try, and how long to wait in between, before data counts as lost. */
#define MBLK_LOST_TRIES   (4)
#define MBLK_LOST_WAIT_US (25000)

uint64_t mblk_verify_ttl HSE_READ_MOSTLY = 600 * NSEC_PER_SEC;

/* The kernel is older than 5.14. */
static bool mblk_populate_unsupported HSE_READ_MOSTLY;

static merr_t
mblk_verify_create(struct mpool *mp, const struct mblock_props *props, struct kvs_mblk_desc *md)
{
    const uint32_t tblpgc = props->mpr_csum.type == MBLOCK_CSUM_CRC32C
        ? mblock_csum_tbl_len(props->mpr_csum.pg)
        : 0;
    struct mblk_verify *mv;
    uint32_t linec;

    linec = roundup(md->wlen_pages + tblpgc, MBLK_VERIFY_LINE_PAGES) / MBLK_VERIFY_LINE_PAGES;

    mv = aligned_alloc(__alignof__(*mv), sizeof(*mv) + linec * sizeof(mv->mv_linev[0]));
    if (ev(!mv))
        return merr(ENOMEM);

    memset(mv, 0, sizeof(*mv) + linec * sizeof(mv->mv_linev[0]));
    mv->mv_mp = mp;
    mv->mv_seed = props->mpr_csum.seed;
    mv->mv_tblpg = props->mpr_csum.pg;
    mv->mv_tblpgc = tblpgc;

    for (uint32_t i = 0; i < linec; i++)
        atomic_set(&mv->mv_linev[i].vl_expires, 1);

    md->verify = mv;

    return 0;
}

merr_t
mblk_mmap(struct mpool *mp, uint64_t mbid, struct kvs_mblk_desc *md)
{
    merr_t err;
    struct mblock_props props = { 0 };
    const void *base;

    err = mpool_mblock_props_get(mp, mbid, &props);
    if (ev(err))
        return err;

    err = mpool_mblock_mmap(mp, mbid, &base);
    if (ev(err))
        return err;

    assert(props.mpr_alloc_cap % PAGE_SIZE == 0);
    assert(props.mpr_write_len % PAGE_SIZE == 0);

    md->alen_pages = props.mpr_alloc_cap / PAGE_SIZE;
    md->wlen_pages = props.mpr_write_len / PAGE_SIZE;
    md->ra_pages = props.mpr_ra_pages;
    md->mclass = props.mpr_mclass;
    md->mbid = mbid;

    /* Verify mappings to pages and smaller int types don't lose information.
     */
    assert(md->alen_pages * PAGE_SIZE == props.mpr_alloc_cap);
    assert(md->wlen_pages * PAGE_SIZE == props.mpr_write_len);
    assert(md->mclass == props.mpr_mclass);

    err = mblk_verify_create(mp, &props, md);
    if (ev(err)) {
        mpool_mblock_munmap(mp, mbid);
        return err;
    }

    md->map_base = (void *)base;

    return 0;
}

merr_t
mblk_munmap(struct mpool *mp, struct kvs_mblk_desc *md)
{
    merr_t err = 0;

    INVARIANT(mp);
    INVARIANT(md);

    if (md->map_base) {
        assert(md->mbid);
        err = mpool_mblock_munmap(mp, md->mbid);
        if (!err) {
            md->map_base = NULL;
            free(md->verify);
            md->verify = NULL;
        }
    }

    return err;
}

merr_t
mblk_madvise_pages(const struct kvs_mblk_desc *md, size_t pg, size_t pg_cnt, int advice)
{
    const size_t wlen_pages = md->wlen_pages;
    size_t ra_pages;
    size_t chunk = 0;

    if (pg >= wlen_pages)
        return merr(EINVAL);

    if (pg + pg_cnt > wlen_pages)
        pg_cnt = wlen_pages - pg;

    if (pg_cnt == 0)
        return 0;

    ra_pages = (advice == MADV_WILLNEED) ? md->ra_pages : pg_cnt;
    if (ev(!ra_pages))
        return 0;

    for (size_t pg_end = pg + pg_cnt; pg < pg_end; pg += chunk) {
        int rc;

        chunk = min_t(size_t, pg_end - pg, ra_pages);

        /* Cast away the const of map_base for madvise().
         */
        rc = madvise((void *)md->map_base + (pg * PAGE_SIZE), chunk * PAGE_SIZE, advice);
        if (rc)
            return merr(errno);
    }

    return 0;
}

static HSE_ALWAYS_INLINE void *
mblk_page(const struct kvs_mblk_desc *md, size_t pg)
{
    return md->map_base + pg * PAGE_SIZE;
}

/* Remember that a page is fine.  @bit is its number, or for a page of the table what comes after
 * the number of the last page.
 */
static void
mblk_page_set_checked(struct mblk_verify *mv, size_t bit)
{
    struct mblk_verify_line *line = mv->mv_linev + bit / MBLK_VERIFY_LINE_PAGES;
    const uint64_t now = jclock_ns;
    ulong expires;

    expires = atomic_read_acq(&line->vl_expires);
    if (now >= expires) {
        /* Another thread may be at it, then just check the page again next time. */
        if (!expires || !atomic_cas(&line->vl_expires, expires, 0ul))
            return;

        for (uint i = 0; i < MBLK_VERIFY_LINE_WORDS; i++)
            atomic_set(&line->vl_ok[i], 0);

        atomic_set_rel(&line->vl_expires, now + mblk_verify_ttl);
    }

    bit %= MBLK_VERIFY_LINE_PAGES;
    atomic_or_rel(&line->vl_ok[bit / 64], 1ul << (bit % 64));
}

/* Read pages of the memory map from media unless they are in memory.  In contrast to an access,
 * this doesn't raise a SIGBUS if the media cannot read them.
 */
static merr_t
mblk_populate(const struct kvs_mblk_desc *md, size_t pg, size_t pg_cnt)
{
    int rc;

    if (HSE_UNLIKELY(mblk_populate_unsupported))
        return 0;

    do {
        rc = madvise(mblk_page(md, pg), pg_cnt * PAGE_SIZE, MADV_POPULATE_READ);
    } while (rc && errno == EINTR);

    if (HSE_LIKELY(!rc))
        return 0;

    if (errno == EINVAL) {
        mblk_populate_unsupported = true;
        log_warn("kernel lacks MADV_POPULATE_READ, unreadable data will raise a SIGBUS");
        return 0;
    }

    /* EHWPOISON is what the kernel returns for damaged memory. */
    return merr(errno == EFAULT || errno == EHWPOISON ? EIO : errno);
}

/* Make the kernel forget its copy of a page, such that the next access reads it from media.  The
 * page may be a part of a folio, which it only forgets as a whole.
 */
static void
mblk_evict(const struct kvs_mblk_desc *md, size_t pg)
{
    const struct mblk_verify *mv = md->verify;
    const size_t first = pg - pg % MBLK_EVICT_PAGES;
    const size_t end = max_t(size_t, md->wlen_pages, mv->mv_tblpg + mv->mv_tblpgc);
    const size_t cnt = min_t(size_t, MBLK_EVICT_PAGES, end - first);

    if (madvise(mblk_page(md, first), cnt * PAGE_SIZE, MADV_DONTNEED))
        ev(1);

    mpool_mblock_evict(mv->mv_mp, md->mbid, first * PAGE_SIZE, cnt * PAGE_SIZE);
}

/* Get the table page that has the checksum of page @pg, NULL if it is unusable.
 */
static const void *
mblk_table(const struct kvs_mblk_desc *md, size_t pg)
{
    struct mblk_verify *mv = md->verify;
    const uint32_t tblpg = pg / MBLOCK_CSUM_TBL_PAGES;
    const size_t bit = md->wlen_pages + tblpg;
    const void *page;

    assert(tblpg < mv->mv_tblpgc);

    page = mblk_page(md, mv->mv_tblpg + tblpg);

    if (HSE_LIKELY(mblk_page_is_checked(mv, bit)))
        return page;

    if (mpool_damage_is_known(mv->mv_mp, md->mbid, mv->mv_tblpg + tblpg))
        return NULL;

    for (int tries = 0; tries < 2; tries++) {
        if (tries > 0)
            mblk_evict(md, mv->mv_tblpg + tblpg);

        if (!mblk_populate(md, mv->mv_tblpg + tblpg, 1) &&
            mblock_csum_tbl_isvalid(mv->mv_seed, tblpg, page))
        {
            mblk_page_set_checked(mv, bit);
            return page;
        }
    }

    mpool_damage_report(mv->mv_mp, md->mbid, mv->mv_tblpg + tblpg, MPOOL_DAMAGE_TABLE);

    return NULL;
}

/* Compare a page with its checksum, if there is one.
 */
static bool
mblk_page_isvalid(const struct kvs_mblk_desc *md, size_t pg, const void *page, bool *spoiled)
{
    const struct mblk_verify *mv = md->verify;
    const void *tblpage;
    uint32_t csum, want;

    if (!mv || !mv->mv_tblpgc)
        return true;

    /* The data is most likely fine if the table is damaged. */
    tblpage = mblk_table(md, pg);
    if (HSE_UNLIKELY(!tblpage))
        return true;

    csum = mblock_csum_page(mv->mv_seed, pg, page);
    want = mblock_csum_get(tblpage, pg % MBLOCK_CSUM_TBL_PAGES);

    if (spoiled)
        *spoiled = want == mblock_csum_spoiled(csum);

    return csum == want;
}

/* Read a page from media and not from the page cache.
 */
static merr_t
mblk_read_page(struct mpool *mp, const struct kvs_mblk_desc *md, size_t pg, void *buf)
{
    struct iovec iov = { .iov_base = buf, .iov_len = PAGE_SIZE };
    enum mpool_damage damage;
    bool spoiled;
    merr_t err;

    err = mpool_mblock_read(mp, md->mbid, &iov, 1, pg * PAGE_SIZE);
    if (!err) {
        if (mblk_page_isvalid(md, pg, buf, &spoiled))
            return 0;

        damage = spoiled ? MPOOL_DAMAGE_LOST : MPOOL_DAMAGE_CHECKSUM;
    } else {
        if (merr_errno(err) != EIO)
            return err;

        damage = MPOOL_DAMAGE_UNREADABLE;
    }

    if (md->verify)
        mpool_damage_report(mp, md->mbid, pg, damage);

    return merr(EBADMSG);
}

static merr_t
mblk_check_page(const struct kvs_mblk_desc *md, size_t pg)
{
    struct mblk_verify *mv = md->verify;
    void *buf = NULL;
    merr_t err;

    for (int tries = 0; tries < 3; tries++) {
        err = mblk_populate(md, pg, 1);
        if (!err && mblk_page_isvalid(md, pg, mblk_page(md, pg), NULL)) {
            mblk_page_set_checked(mv, pg);
            goto out;
        }

        if (err && merr_errno(err) != EIO)
            goto out;

        /* Don't wait for the media again if it just told that it can't read the page. */
        if (mpool_damage_is_known(mv->mv_mp, md->mbid, pg)) {
            err = merr(EBADMSG);
            goto out;
        }

        if (!buf) {
            buf = aligned_alloc(PAGE_SIZE, PAGE_SIZE);
            if (ev(!buf))
                return merr(ENOMEM);
        }

        mblk_evict(md, pg);

        err = mblk_read_page(mv->mv_mp, md, pg, buf);
        if (err)
            goto out;

        /* The media is fine, thus it was the copy in memory.  Or the kernel tried to read a large
         * folio at once, and some other page of it is damaged.
         */
        mpool_damage_report(mv->mv_mp, md->mbid, pg, MPOOL_DAMAGE_MEMORY);
    }

    err = merr(EBADMSG);

out:
    free(buf);

    return ev(err);
}

void
mblk_check_willneed(const struct kvs_mblk_desc *md, const void *addr)
{
    const struct mblk_verify *mv = md->verify;
    size_t pg, tblpg;

    if (!mv || !mv->mv_tblpgc)
        return;

    pg = (addr - md->map_base) / PAGE_SIZE;
    if (pg >= md->wlen_pages)
        return;

    tblpg = pg / MBLOCK_CSUM_TBL_PAGES;

    if (!mblk_page_is_checked(mv, md->wlen_pages + tblpg) &&
        madvise(mblk_page(md, mv->mv_tblpg + tblpg), PAGE_SIZE, MADV_WILLNEED))
        ev(1);
}

merr_t
mblk_check_pages(const struct kvs_mblk_desc *md, size_t pg, size_t pg_cnt)
{
    struct mblk_verify *mv = md->verify;
    size_t end = min_t(size_t, pg + pg_cnt, md->wlen_pages);

    if (!mv)
        return 0;

    /* Some offset in the mblock is wrong. */
    if (ev(pg >= md->wlen_pages))
        return merr(EBADMSG);

    while (pg < end) {
        size_t next;

        if (mblk_page_is_checked(mv, pg)) {
            pg++;
            continue;
        }

        for (next = pg + 1; next < end && !mblk_page_is_checked(mv, next);)
            next++;

        /* Read the table at the same time. */
        mblk_check_willneed(md, mblk_page(md, pg));

        if (HSE_LIKELY(!mblk_populate(md, pg, next - pg))) {
            for (; pg < next && mblk_page_isvalid(md, pg, mblk_page(md, pg), NULL); pg++)
                mblk_page_set_checked(mv, pg);
        }

        for (; pg < next; pg++) {
            merr_t err;

            err = mblk_check_page(md, pg);
            if (err)
                return err;
        }
    }

    return 0;
}

merr_t
mblk_check_buf(
    struct mpool *mp,
    const struct kvs_mblk_desc *md,
    size_t pg,
    size_t pg_cnt,
    void *buf,
    merr_t err)
{
    if (err && merr_errno(err) != EIO)
        return err;

    for (; pg_cnt > 0; pg++, pg_cnt--, buf += PAGE_SIZE) {
        merr_t err2;

        if (HSE_LIKELY(!err && mblk_page_isvalid(md, pg, buf, NULL)))
            continue;

        if (md->verify && mpool_damage_is_known(mp, md->mbid, pg))
            return merr(EBADMSG);

        err2 = mblk_read_page(mp, md, pg, buf);
        if (ev(err2))
            return err2;
    }

    return 0;
}

merr_t
mblk_is_lost(const struct kvs_mblk_desc *md, size_t off, size_t len, bool *lost)
{
    const size_t last = min_t(size_t, (off + len - 1) / PAGE_SIZE, md->wlen_pages - 1);
    const size_t otherv[] = { 0, md->wlen_pages / 2, md->wlen_pages - 1 };
    struct mpool *mp;
    struct iovec iov;
    merr_t err = 0;

    *lost = false;

    if (ev(!md->verify || !len))
        return merr(EINVAL);

    mp = md->verify->mv_mp;

    iov.iov_len = PAGE_SIZE;
    iov.iov_base = aligned_alloc(PAGE_SIZE, PAGE_SIZE);
    if (ev(!iov.iov_base))
        return merr(ENOMEM);

    for (size_t pg = off / PAGE_SIZE; pg <= last && !err; pg++) {
        bool ok = false;

        for (int tries = 0; tries < MBLK_LOST_TRIES && !ok; tries++) {
            if (tries > 0)
                usleep(MBLK_LOST_WAIT_US << tries);

            err = mpool_mblock_read(mp, md->mbid, &iov, 1, pg * PAGE_SIZE);
            if (err && merr_errno(err) != EIO)
                goto out;

            ok = !err && mblk_page_isvalid(md, pg, iov.iov_base, NULL);
        }

        if (!ok && !err) {
            *lost = true;
            goto out;
        }
    }

    /* If the media can read other pages of the mblock then only this one is bad. */
    for (int i = 0; i < NELEM(otherv) && err; i++) {
        err = mpool_mblock_read(mp, md->mbid, &iov, 1, otherv[i] * PAGE_SIZE);
        *lost = !err;
    }

out:
    free(iov.iov_base);

    return ev(err);
}

#if HSE_MOCKING
#include "kvs_mblk_desc_ut_impl.i"
#endif
