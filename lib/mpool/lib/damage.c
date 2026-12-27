/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2026 The HSE authors
 */

#include <hse/logging/logging.h>
#include <hse/util/assert.h>
#include <hse/util/event_counter.h>
#include <hse/util/platform.h>
#include <hse/util/time.h>

#include "damage.h"
#include "mpool_internal.h"

/* How long to believe that the media cannot read a page. */
#define DAMAGE_KNOWN_NS (60 * NSEC_PER_SEC)

static const char * const damage_text[] = {
    [MPOOL_DAMAGE_CHECKSUM] = "the data is not what was written",
    [MPOOL_DAMAGE_UNREADABLE] = "the media cannot read it",
    [MPOOL_DAMAGE_TABLE] = "the checksums are damaged, cannot check the data",
    [MPOOL_DAMAGE_LOST] = "the data was already lost when it was copied",
    [MPOOL_DAMAGE_MEMORY] = "the copy in memory was damaged, read it again",
};

void
damage_init(struct damage *dm)
{
    mutex_init(&dm->dm_lock);
    atomic_set(&dm->dm_pagec, 0);
    atomic_set(&dm->dm_reportc, 0);
    dm->dm_next = 0;

    for (int i = 0; i < MPOOL_DAMAGE_COUNT; i++)
        atomic_set(&dm->dm_countv[i], 0);
}

void
damage_fini(struct damage *dm)
{
    mutex_destroy(&dm->dm_lock);
}

static struct damaged_page *
damage_find(struct damage *dm, uint64_t mbid, uint32_t pg)
{
    const uint32_t pagec = atomic_read(&dm->dm_pagec);

    for (uint32_t i = 0; i < pagec; i++) {
        struct damaged_page *dp = dm->dm_pagev + i;

        if (dp->dp_mbid == mbid && dp->dp_pg == pg)
            return dp;
    }

    return NULL;
}

void
mpool_damage_report(struct mpool *mp, uint64_t mbid, uint32_t pg, enum mpool_damage damage)
{
    struct damage *dm = mpool_damage_handle(mp);
    struct damaged_page *dp = NULL;
    bool isnew = true;
    uint64_t reports;

    INVARIANT(damage < MPOOL_DAMAGE_COUNT);

    /* The next time it is another bit of the memory. */
    if (damage != MPOOL_DAMAGE_MEMORY) {
        mutex_lock(&dm->dm_lock);
        dp = damage_find(dm, mbid, pg);
        if (dp) {
            isnew = false;
        } else {
            const uint32_t pagec = atomic_read(&dm->dm_pagec);

            if (pagec < DAMAGE_PAGES_MAX) {
                dp = dm->dm_pagev + pagec;
                atomic_set(&dm->dm_pagec, pagec + 1);
            } else {
                dp = dm->dm_pagev + dm->dm_next;
                dm->dm_next = (dm->dm_next + 1) % DAMAGE_PAGES_MAX;
            }

            dp->dp_mbid = mbid;
            dp->dp_pg = pg;
        }
        dp->dp_expiry = get_time_ns() + DAMAGE_KNOWN_NS;
        mutex_unlock(&dm->dm_lock);
    }

    if (!isnew)
        return;

    atomic_inc(&dm->dm_countv[damage]);
    reports = atomic_inc_return(&dm->dm_reportc);
    if (reports <= 100 || reports % 1024 == 0)
        log_err("mblock 0x%lx page %u is damaged: %s", (ulong)mbid, pg, damage_text[damage]);
}

bool
mpool_damage_is_known(struct mpool *mp, uint64_t mbid, uint32_t pg)
{
    struct damage *dm = mpool_damage_handle(mp);
    const struct damaged_page *dp;
    bool known;

    if (atomic_read(&dm->dm_pagec) == 0)
        return false;

    mutex_lock(&dm->dm_lock);
    dp = damage_find(dm, mbid, pg);
    known = dp && get_time_ns() < dp->dp_expiry;
    mutex_unlock(&dm->dm_lock);

    return known;
}

void
mpool_damage_count(struct mpool *mp, uint64_t countv[MPOOL_DAMAGE_COUNT])
{
    struct damage *dm = mpool_damage_handle(mp);

    for (int i = 0; i < MPOOL_DAMAGE_COUNT; i++)
        countv[i] = atomic_read(&dm->dm_countv[i]);
}
