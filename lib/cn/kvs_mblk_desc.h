/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2015 Micron Technology, Inc.
 */

#ifndef HSE_MBLK_DESC_H
#define HSE_MBLK_DESC_H

#include <assert.h>
#include <inttypes.h>
#include <stdbool.h>

#include <hse/types.h>

#include <hse/error/merr.h>
#include <hse/util/arch.h>
#include <hse/util/atomic.h>
#include <hse/util/base.h>
#include <hse/util/compiler.h>
#include <hse/util/page.h>
#include <hse/util/timer.h>

/* MTF_MOCK_DECL(mblk_desc) */

struct mpool;

/* Checking what was read
 *
 * Nobody may use data of an mblock before mblk_check() said that it is there and
 * is what was written.  Touching a page of the memory map that the media cannot
 * read ends the process with a SIGBUS.  Wrong data in the index sends a lookup
 * anywhere, and wrong data in a value goes to the application.
 *
 * mblk_check() remembers which pages it has checked, and checks them again when
 * that is older than mblk_verify_ttl.  A page may have been dropped from the page
 * cache and read again since then.
 */

/* clang-format off */

#define MBLK_VERIFY_LINE_WORDS  (7)
#define MBLK_VERIFY_LINE_PAGES  (MBLK_VERIFY_LINE_WORDS * 64)

/* clang-format on */

/**
 * struct mblk_verify_line - which of 448 adjacent pages are checked
 *
 * @vl_expires: jclock_ns until which @vl_ok is valid, 0 while it is being reset
 * @vl_ok:      one bit per page
 */
struct mblk_verify_line {
    atomic_ulong vl_expires;
    atomic_ulong vl_ok[MBLK_VERIFY_LINE_WORDS];
} HSE_L1D_ALIGNED;

/**
 * struct mblk_verify - state of the checks of an mblock
 *
 * @mv_mp:      mpool
 * @mv_seed:    seed of the checksums
 * @mv_tblpg:   first page of the table with the checksums
 * @mv_tblpgc:  number of its pages, 0 if the mblock has no checksums
 * @mv_linev:   a bit for each page of the data, then for each page of the table
 */
struct mblk_verify {
    struct mpool *mv_mp;
    uint64_t mv_seed;
    uint32_t mv_tblpg;
    uint32_t mv_tblpgc;
    struct mblk_verify_line mv_linev[];
};

/* Nanoseconds for which a page counts as checked. */
extern uint64_t mblk_verify_ttl;

/* Mblock descriptor */
struct kvs_mblk_desc {
    void *map_base;      // memory mapped address of mblock
    uint64_t mbid;       // mblock id
    uint16_t alen_pages; // allocated length of mblock, in 4K pages
    uint16_t wlen_pages; // written length of mblock, in 4K pages
    uint16_t ra_pages;   // max readahead pages
    uint8_t mclass;      // media class

    struct mblk_verify *verify; // NULL if nothing is to be checked
};

static_assert(
    HSE_MCLASS_MAX <= UINT8_MAX,
    "struct kvs_mblk_desc member mclass too small to hold enum hse_mclass");

/* Map an mblock and initialize an mblock descriptor.
 */
/* MTF_MOCK */
merr_t
mblk_mmap(struct mpool *mp, uint64_t mbid, struct kvs_mblk_desc *md_out);

/* Unmap an mblock.
 */
/* MTF_MOCK */
merr_t
mblk_munmap(struct mpool *mp, struct kvs_mblk_desc *md);

/* MTF_MOCK */
merr_t
mblk_madvise_pages(const struct kvs_mblk_desc *md, size_t pg, size_t pg_cnt, int advice);

/**
 * mblk_check_pages() - see mblk_check()
 */
merr_t
mblk_check_pages(const struct kvs_mblk_desc *md, size_t pg, size_t pg_cnt);

static HSE_ALWAYS_INLINE bool
mblk_page_is_checked(const struct mblk_verify *mv, size_t pg)
{
    const struct mblk_verify_line *line = mv->mv_linev + pg / MBLK_VERIFY_LINE_PAGES;
    const uint bit = pg % MBLK_VERIFY_LINE_PAGES;

    if (HSE_UNLIKELY(jclock_ns >= atomic_read_acq(&line->vl_expires)))
        return false;

    return (atomic_read(&line->vl_ok[bit / 64]) >> (bit % 64)) & 1;
}

/**
 * mblk_check() - check a part of the memory map before it is used
 *
 * @md:   mblock descriptor
 * @addr: address in the memory map
 * @len:  number of bytes, what is beyond the end of the mblock is ignored
 *
 * Return: EBADMSG if the data is damaged or cannot be read
 */
static HSE_ALWAYS_INLINE merr_t
mblk_check(const struct kvs_mblk_desc *md, const void *addr, size_t len)
{
    size_t first, last;

    if (HSE_UNLIKELY(!md->verify || !len))
        return 0;

    first = (addr - md->map_base) / PAGE_SIZE;
    last = (addr - md->map_base + len - 1) / PAGE_SIZE;

    if (HSE_LIKELY(
            first == last && first < md->wlen_pages && mblk_page_is_checked(md->verify, first)))
        return 0;

    return mblk_check_pages(md, first, last - first + 1);
}

/**
 * mblk_check_prefetch() - get what mblk_check() reads first into the CPU caches
 */
static HSE_ALWAYS_INLINE void
mblk_check_prefetch(const struct kvs_mblk_desc *md, const void *addr)
{
    if (md->verify)
        __builtin_prefetch(
            md->verify->mv_linev + (addr - md->map_base) / PAGE_SIZE / MBLK_VERIFY_LINE_PAGES);
}

/**
 * mblk_check_willneed() - start to read what mblk_check() needs to check @addr
 */
void
mblk_check_willneed(const struct kvs_mblk_desc *md, const void *addr);

/**
 * mblk_check_buf() - check pages that were read into a buffer
 *
 * @mp:     mpool
 * @md:     mblock descriptor
 * @pg:     first page
 * @pg_cnt: number of pages
 * @buf:    page aligned buffer
 * @err:    what the read has returned
 *
 * One bad page fails the read of all pages.  Hence in case of an I/O error this
 * reads the pages one by one, which succeeds if just other pages of the buffer
 * are bad.
 *
 * Return: EBADMSG if the data is damaged or cannot be read
 */
merr_t
mblk_check_buf(
    struct mpool *mp,
    const struct kvs_mblk_desc *md,
    size_t pg,
    size_t pg_cnt,
    void *buf,
    merr_t err);

/**
 * mblk_is_lost() - find out whether nobody can get damaged data back
 *
 * @md:   mblock descriptor
 * @off:  offset of the data
 * @len:  its length
 * @lost: (output) false if the media can read it after all
 *
 * To be used before the only copy is given up, after mblk_check() returned EBADMSG.  It takes some
 * time.
 *
 * Return: EIO if the media can't read anything else either.  That may be a temporary condition.
 */
merr_t
mblk_is_lost(const struct kvs_mblk_desc *md, size_t off, size_t len, bool *lost);

static inline enum hse_mclass
mblk_mclass(const struct kvs_mblk_desc *d)
{
    return d->mclass;
}

static inline uint64_t
mblk_alen(const struct kvs_mblk_desc *d)
{
    return d->alen_pages * PAGE_SIZE;
}

static inline uint64_t
mblk_wlen(const struct kvs_mblk_desc *d)
{
    return d->wlen_pages * PAGE_SIZE;
}

#ifdef HSE_MOCKING
#include "kvs_mblk_desc_ut.h"
#endif

#endif
