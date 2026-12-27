/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2026 The HSE authors
 */

#ifndef MPOOL_DAMAGE_INTERNAL_H
#define MPOOL_DAMAGE_INTERNAL_H

#include <stdint.h>

#include <hse/mpool/mpool_damage.h>
#include <hse/util/atomic.h>
#include <hse/util/mutex.h>

#define DAMAGE_PAGES_MAX (256)

/**
 * struct damaged_page - a page that was reported
 *
 * @dp_mbid:   mblock ID
 * @dp_expiry: time in ns until which mpool_damage_is_known() is true
 * @dp_pg:     position in the mblock
 */
struct damaged_page {
    uint64_t dp_mbid;
    uint64_t dp_expiry;
    uint32_t dp_pg;
};

/**
 * struct damage - damaged pages of an mpool
 *
 * @dm_lock:   protects @dm_pagev and @dm_next
 * @dm_pagec:  number of valid entries in @dm_pagev
 * @dm_next:   the entry to replace once all are in use
 * @dm_reportc: combined report count for log sampling
 * @dm_countv: indexed by enum mpool_damage
 * @dm_pagev:  the latest damaged pages
 */
struct damage {
    struct mutex dm_lock;
    atomic_uint dm_pagec;
    uint32_t dm_next;
    atomic_ulong dm_reportc;
    atomic_ulong dm_countv[MPOOL_DAMAGE_COUNT];
    struct damaged_page dm_pagev[DAMAGE_PAGES_MAX];
};

void
damage_init(struct damage *dm);

void
damage_fini(struct damage *dm);

#endif /* MPOOL_DAMAGE_INTERNAL_H */
