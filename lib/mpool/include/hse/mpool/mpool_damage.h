/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2026 The HSE authors
 */

#ifndef MPOOL_DAMAGE_H
#define MPOOL_DAMAGE_H

#include <stdbool.h>
#include <stdint.h>

#include <sys/types.h>

#include <hse/error/merr.h>

struct mpool;

/**
 * enum mpool_damage - what is wrong with a page of an mblock
 *
 * @MPOOL_DAMAGE_CHECKSUM:   the media returns other data than was written
 * @MPOOL_DAMAGE_UNREADABLE: the media returns an error
 * @MPOOL_DAMAGE_TABLE:      it is a page with checksums, the data that they are for just isn't
 *                           protected any more
 * @MPOOL_DAMAGE_LOST:       the data was damaged when a compaction copied it, and it is the page
 *                           that took its place
 * @MPOOL_DAMAGE_MEMORY:     only the copy in the page cache was bad
 */
enum mpool_damage {
    MPOOL_DAMAGE_CHECKSUM,
    MPOOL_DAMAGE_UNREADABLE,
    MPOOL_DAMAGE_TABLE,
    MPOOL_DAMAGE_LOST,
    MPOOL_DAMAGE_MEMORY,
    MPOOL_DAMAGE_COUNT,
};

/**
 * mpool_damage_report() - log and count a damaged page
 *
 * @mp:     mpool handle
 * @mbid:   mblock ID
 * @pg:     position of the page in the mblock
 * @damage: what is wrong with it
 *
 * A page counts only once, regardless of how often it is reported.
 */
void
mpool_damage_report(struct mpool *mp, uint64_t mbid, uint32_t pg, enum mpool_damage damage);

/**
 * mpool_damage_is_known() - whether a page has been reported lately
 *
 * It can take a drive many seconds to find out that it cannot read something.  Nobody
 * should ask for it again right away.
 */
bool
mpool_damage_is_known(struct mpool *mp, uint64_t mbid, uint32_t pg);

/**
 * mpool_damage_count() - get the number of damaged pages found since the mpool was opened
 *
 * @mp:     mpool handle
 * @countv: number of pages, indexed by enum mpool_damage
 */
void
mpool_damage_count(struct mpool *mp, uint64_t countv[MPOOL_DAMAGE_COUNT]);

/**
 * mpool_mblock_evict() - drop a range of an mblock from the page cache
 *
 * This is a hint.  Pages that are in use, or mapped by a process, stay.
 */
merr_t
mpool_mblock_evict(struct mpool *mp, uint64_t mbid, off_t off, size_t len);

#endif /* MPOOL_DAMAGE_H */
