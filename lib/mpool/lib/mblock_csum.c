/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2026 The HSE authors
 */

#include <crc32c.h>
#include <stdbool.h>
#include <stdint.h>

#include <hse/mpool/mblock_csum.h>
#include <hse/util/omf.h>
#include <hse/util/assert.h>
#include <hse/util/page.h>

/* Table pages are at positions that no data page can have. */
#define MBLOCK_CSUM_TBL_POS (1u << 31)

/* A bijection of each argument, so that two pages which differ in one of them have
 * different checksums if their contents are equal.
 */
static HSE_ALWAYS_INLINE uint32_t
mblock_csum_mix(uint64_t seed, uint32_t pos)
{
    return (uint32_t)(seed >> 32) * 0x9e3779b1u ^ (uint32_t)seed * 0x85ebca77u ^
        pos * 0xc2b2ae3du;
}

uint32_t
mblock_csum_page(uint64_t seed, uint32_t pg, const void *page)
{
    return crc32c(0, page, PAGE_SIZE) ^ mblock_csum_mix(seed, pg);
}

static HSE_ALWAYS_INLINE size_t
mblock_csum_idx(uint32_t pg)
{
    return (size_t)(pg / MBLOCK_CSUM_TBL_PAGES) * MBLOCK_CSUM_TBL_ENTRIES +
        pg % MBLOCK_CSUM_TBL_PAGES;
}

uint32_t
mblock_csum_get(const void *tbl, uint32_t pg)
{
    return omf32_to_cpu(((const uint32_t *)tbl)[mblock_csum_idx(pg)]);
}

void
mblock_csum_set(void *tbl, uint32_t pg, uint32_t csum)
{
    ((uint32_t *)tbl)[mblock_csum_idx(pg)] = cpu_to_omf32(csum);
}

static uint32_t
mblock_csum_tbl_page(uint64_t seed, uint32_t tblpg, const void *page)
{
    return crc32c(0, page, MBLOCK_CSUM_TBL_PAGES * sizeof(uint32_t)) ^
        mblock_csum_mix(seed, MBLOCK_CSUM_TBL_POS | tblpg);
}

void
mblock_csum_tbl_seal(uint64_t seed, uint32_t tblpg, void *page)
{
    ((uint32_t *)page)[MBLOCK_CSUM_TBL_PAGES] =
        cpu_to_omf32(mblock_csum_tbl_page(seed, tblpg, page));
}

bool
mblock_csum_tbl_isvalid(uint64_t seed, uint32_t tblpg, const void *page)
{
    return omf32_to_cpu(((const uint32_t *)page)[MBLOCK_CSUM_TBL_PAGES]) ==
        mblock_csum_tbl_page(seed, tblpg, page);
}
