/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2026 The HSE authors
 */

#ifndef HSE_IKVDB_MULTI_GET_H
#define HSE_IKVDB_MULTI_GET_H

#include <stddef.h>
#include <stdint.h>

#include <hse/limits.h>

#include <hse/error/merr.h>
#include <hse/ikvdb/tuple.h>
#include <hse/util/base.h>
#include <hse/util/key_util.h>
#include <hse/util/minmax.h>
#include <hse/util/page.h>

/* A multi-get works on this many keys at a time.  It is also the most reads
 * that a multi-get has in flight.
 */
#define KVS_MGET_MAX (64)

/**
 * struct kvs_mget_key - one key of a multi-get
 * @mk_kt:    the key
 * @mk_kdisc: discriminator of the key, for cn
 * @mk_vbuf:  where the value goes
 * @mk_res:   result of the lookup
 * @mk_err:   error of the lookup, @mk_res is not valid if set
 */
struct kvs_mget_key {
    struct kvs_ktuple mk_kt;
    struct key_disc mk_kdisc;
    struct kvs_buf mk_vbuf;
    enum key_lookup_res mk_res;
    merr_t mk_err;
};

/**
 * struct kvs_mget_buf - the caller's buffer, which all values share
 * @mb_base: the buffer, NULL if the caller doesn't want the values
 * @mb_size: size of the buffer
 * @mb_used: how much of it already holds values
 */
struct kvs_mget_buf {
    char *mb_base;
    size_t mb_size;
    size_t mb_used;
};

/* How much of its value the next key can have.
 */
static inline uint32_t
kvs_mget_buf_avail(const struct kvs_mget_buf *mb)
{
    return min_t(size_t, mb->mb_size - mb->mb_used, HSE_KVS_VALUE_LEN_MAX);
}

/* Point a key at the unused part of the buffer.  With nothing left a lookup
 * still finds out the length of the value, but it must not see a NULL buffer.
 */
static inline void
kvs_mget_buf_get(const struct kvs_mget_buf *mb, struct kvs_mget_key *mk)
{
    const uint32_t avail = kvs_mget_buf_avail(mb);

    kvs_buf_init(&mk->mk_vbuf, avail ? mb->mb_base + mb->mb_used : (void *)-1, avail);
}

/* Keep the value of a key that was found, if all of it is in the buffer.
 */
static inline void
kvs_mget_buf_put(struct kvs_mget_buf *mb, const struct kvs_mget_key *mk)
{
    if (!mk->mk_err && mk->mk_res == FOUND_VAL && mk->mk_vbuf.b_len <= mk->mk_vbuf.b_buf_sz)
        mb->mb_used =
            min_t(size_t, ALIGN(mb->mb_used + mk->mk_vbuf.b_len, sizeof(uint64_t)), mb->mb_size);
}

#endif
