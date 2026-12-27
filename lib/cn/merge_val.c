/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2026 The HSE authors
 */

#include <errno.h>
#include <stdlib.h>

#include <hse/limits.h>

#include <hse/util/alloc.h>
#include <hse/util/assert.h>
#include <hse/util/event_counter.h>
#include <hse/util/page.h>

#include "kvset.h"
#include "merge_val.h"

#define MERGE_VAL_TRIES (3)

/*
 * [HSE_REVISIT] direct read path allocates buffer. Performing direct reads into the buffer
 * in kvset builder without this is a future opportunity.
 */
static merr_t
get_direct_read_buf(uint len, bool aligned_voff, uint32_t *bufsz, void **buf)
{
    uint bufsz_min = len;

    if (ev(len > HSE_KVS_VALUE_LEN_MAX)) {
        assert(len <= HSE_KVS_VALUE_LEN_MAX);
        return merr(EBUG);
    }

    /* If value offset is not page aligned then allocate one additional page to prevent a
     * potential copy inside direct read function
     */
    if (!aligned_voff)
        bufsz_min += PAGE_SIZE;

    if (!(*buf) || *bufsz < bufsz_min) {
        const uint vlen_max = HSE_KVS_VALUE_LEN_MAX;

        *bufsz =
            (len < vlen_max / 4) ? vlen_max / 4 : ((len < vlen_max / 2) ? vlen_max / 2 : vlen_max);

        /* add an extra page if not aligned */
        if (bufsz_min < *bufsz)
            *bufsz += PAGE_SIZE;

        free(*buf);

        *buf = aligned_alloc(PAGE_SIZE, *bufsz);
        if (!(*buf))
            return merr(ENOMEM);
    }

    return 0;
}

merr_t
merge_val_get(
    struct kv_iterator *iter,
    struct kvset_iter_vctx *vc,
    enum kmd_vtype vtype,
    uint vbidx,
    uint vboff,
    uint direct_len,
    struct merge_val *mv)
{
    const uint omlen =
        (vtype == VTYPE_UCVAL) ? mv->mv_vlen : ((vtype == VTYPE_CVAL) ? mv->mv_complen : 0);

    mv->mv_lost = false;

    for (int tries = 1;; tries++) {
        merr_t err;

        if (omlen > direct_len) {
            err = get_direct_read_buf(omlen, !(vboff % PAGE_SIZE), &mv->mv_bufsz, &mv->mv_buf);
            if (err)
                return err;

            err = kvset_iter_next_val_direct(
                iter, vtype, vbidx, vboff, mv->mv_buf, omlen, mv->mv_bufsz);
            mv->mv_vdata = mv->mv_buf;
        } else {
            err = kvset_iter_val_get(
                iter, vc, vtype, vbidx, vboff, &mv->mv_vdata, &mv->mv_vlen, &mv->mv_complen);
        }

        if (HSE_LIKELY(!err) || merr_errno(err) != EBADMSG || omlen == 0 ||
            tries >= MERGE_VAL_TRIES)
            return err;

        err = kvset_iter_val_is_lost(iter, vbidx, vboff, omlen, &mv->mv_lost);
        if (err)
            return err;

        if (mv->mv_lost) {
            mv->mv_vdata = NULL;
            return 0;
        }
    }
}
