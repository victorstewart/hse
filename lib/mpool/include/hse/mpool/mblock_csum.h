/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2026 The HSE authors
 */

#ifndef MPOOL_MBLOCK_CSUM_H
#define MPOOL_MBLOCK_CSUM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <hse/util/compiler.h>
#include <hse/util/page.h>

/*
 * Mblock checksums
 *
 * A committed mblock has a checksum of each of its pages, so that a reader can
 * tell whether it got what was written.  They are in a table in the pages that
 * follow the written data, but are not a part of it, i.e., they do not count
 * for the write length.
 *
 * Each page of the table has the checksums of 1023 pages, and then one of
 * itself.  The latter tells a reader who finds a mismatch whether it is the
 * data that is damaged, or the table.
 *
 * All checksums depend on the ID of the mblock and on the position of the page.
 * Thus a page is also bad if it has old data, or data that belongs elsewhere.
 *
 * The record of the mblock in the metadata file tells where the table is, in a
 * field that is reserved and zero in earlier versions.  Those ignore it, and can
 * use an mblock that has a table.  An mblock that they wrote has none.
 */

/* clang-format off */

#define MBLOCK_CSUM_NONE        (0)
#define MBLOCK_CSUM_CRC32C      (1)

#define MBLOCK_CSUM_TBL_ENTRIES (PAGE_SIZE / sizeof(uint32_t))
#define MBLOCK_CSUM_TBL_PAGES   (MBLOCK_CSUM_TBL_ENTRIES - 1)

/* clang-format on */

/**
 * mblock_csum_tbl_len() - number of table pages for the given number of data pages
 */
static HSE_ALWAYS_INLINE uint32_t
mblock_csum_tbl_len(uint32_t pages)
{
    return (pages + MBLOCK_CSUM_TBL_PAGES - 1) / MBLOCK_CSUM_TBL_PAGES;
}

/**
 * mblock_csum_data_max() - how much data fits into an mblock together with its table
 *
 * @cap: size of the mblock in bytes
 */
static HSE_ALWAYS_INLINE size_t
mblock_csum_data_max(size_t cap)
{
    const size_t pages = cap / PAGE_SIZE;

    return (pages - (pages + MBLOCK_CSUM_TBL_ENTRIES - 1) / MBLOCK_CSUM_TBL_ENTRIES) * PAGE_SIZE;
}

/**
 * mblock_csum_page() - checksum of a data page
 *
 * @seed: seed of the mblock
 * @pg:   position of the page in the mblock
 * @page: data
 */
uint32_t
mblock_csum_page(uint64_t seed, uint32_t pg, const void *page);

/**
 * mblock_csum_spoiled() - get the wrong checksum that tells that nobody could read the data
 *
 * @csum: the right one
 */
static HSE_ALWAYS_INLINE uint32_t
mblock_csum_spoiled(uint32_t csum)
{
    return ~csum;
}

/**
 * mblock_csum_get() - read the checksum of a data page from the table
 *
 * @tbl: start of the table
 * @pg:  position of the page in the mblock
 */
uint32_t
mblock_csum_get(const void *tbl, uint32_t pg);

/**
 * mblock_csum_set() - store the checksum of a data page in the table
 *
 * @tbl: start of the table
 * @pg:  position of the page in the mblock
 */
void
mblock_csum_set(void *tbl, uint32_t pg, uint32_t csum);

/**
 * mblock_csum_tbl_seal() - store the checksum of a table page in the page
 *
 * @seed:  seed of the mblock
 * @tblpg: position of the page in the table
 * @page:  the page
 */
void
mblock_csum_tbl_seal(uint64_t seed, uint32_t tblpg, void *page);

/**
 * mblock_csum_tbl_isvalid() - check a table page
 *
 * @seed:  seed of the mblock
 * @tblpg: position of the page in the table
 * @page:  the page
 */
bool
mblock_csum_tbl_isvalid(uint64_t seed, uint32_t tblpg, const void *page);

#endif /* MPOOL_MBLOCK_CSUM_H */
