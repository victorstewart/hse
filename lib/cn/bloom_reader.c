/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2015 Micron Technology, Inc.
 */

#include <hse/util/bloom_filter.h>
#include <hse/util/page.h>

#include "bloom_reader.h"

/* [HSE_REVISIT] bloom_filter.[ch] provides an abstracted data type for a bloom
 * filter, but does not provide for creation of a self-managed bloom filter
 * object.  This leaves it up to the client to create and manage the operation
 * of the filter.
 *
 * Moving forward, we need to have bloom filter create a self managed object
 * so that clients (such as what we see here) need not have to manage
 * the details.
 */

/* Return the address in the bloom bitmap that decides whether a key with the
 * given hash is in the set.
 */
static HSE_ALWAYS_INLINE const uint8_t *
bloom_reader_bkt(const struct bloom_desc *desc, uint64_t hash)
{
    const size_t bkt = bf_hash2bkt(hash, desc->bd_modulus, desc->bd_bktshift);

    return desc->bd_bitmap + (bkt / PAGE_SIZE) * PAGE_SIZE + (bkt % PAGE_SIZE);
}

bool
bloom_reader_lookup(const struct bloom_desc *desc, uint64_t hash)
{
    if (!desc->bd_bitmap)
        return true;

    return bf_lookup(
        hash, bloom_reader_bkt(desc, hash), desc->bd_n_hashes, desc->bd_rotl, desc->bd_bktmask);
}

const void *
bloom_reader_addr(const struct bloom_desc *desc, uint64_t hash)
{
    return desc->bd_bitmap ? bloom_reader_bkt(desc, hash) : NULL;
}
