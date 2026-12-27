/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2026 The HSE authors
 */

#ifndef HSE_CN_MERGE_VAL_H
#define HSE_CN_MERGE_VAL_H

#include <stdbool.h>
#include <stdint.h>

#include <hse/error/merr.h>

#include "kv_iterator.h"

/**
 * struct merge_val - a value that is copied to a new kvset
 *
 * @mv_vdata:   the value as it is on media, NULL if it is lost
 * @mv_vlen:    uncompressed length
 * @mv_complen: compressed length, 0 if it is not compressed
 * @mv_lost:    the media doesn't have the value any more
 * @mv_buf:     memory for large values, the caller must free it in the end
 * @mv_bufsz:   size of @mv_buf
 */
struct merge_val {
    const void *mv_vdata;
    uint mv_vlen;
    uint mv_complen;
    bool mv_lost;
    void *mv_buf;
    uint32_t mv_bufsz;
};

/**
 * merge_val_get() - get the value that kvset_iter_next_vref() has found
 *
 * @iter:       input kvset
 * @vc:         context of the key
 * @vtype:      from kvset_iter_next_vref(), and so are @vbidx and @vboff
 * @direct_len: read larger values directly from media rather than with the read-ahead
 * @mv:         value, the caller has set mv_vdata, mv_vlen, and mv_complen to what
 *              kvset_iter_next_vref() returned
 *
 * A damaged value is not an error, or nobody could merge the kvset ever again.  It becomes an
 * error only if the media can't read anything else either, because then that may be a temporary
 * condition.
 */
merr_t
merge_val_get(
    struct kv_iterator *iter,
    struct kvset_iter_vctx *vc,
    enum kmd_vtype vtype,
    uint vbidx,
    uint vboff,
    uint direct_len,
    struct merge_val *mv);

#endif
