/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2015 Micron Technology, Inc.
 */

#include <stdint.h>

#include <hse/error/merr.h>
#include <hse/util/bloom_filter.h>
#include <hse/util/hash.h>
#include <hse/util/page.h>

#include <hse/test/mtf/framework.h>

#include "cn/bloom_reader.h"

MTF_BEGIN_UTEST_COLLECTION(bloom_filter_basic);

MTF_DEFINE_UTEST(bloom_filter_basic, DoesAnything)
{
    struct bf_bithash_desc desc;
    struct bloom_filter f;
    uint8_t bit_block[PAGE_SIZE];
    const uint nkeys = sizeof(bit_block) / 3;

    const char *buf1 = "The cow jumped over the moon";
    const char *buf2 = "Now just wait a damp minute";
    uint64_t val1, val2;

    desc = bf_compute_bithash_est(20000);
    bf_filter_init(&f, desc, nkeys, bit_block, sizeof(bit_block));

    val1 = hse_hash64(buf1, strlen(buf1));
    val2 = hse_hash64(buf2, strlen(buf2));
    ASSERT_NE(val1, val2);
}

MTF_DEFINE_UTEST(bloom_filter_basic, BloomParameters)
{
    struct bf_bithash_desc desc;

    uint32_t last_bpe, last_num_hashes;
    double ratio;
    int i;

    desc = bf_compute_bithash_est(200);
    last_bpe = desc.bhd_bits_per_elt;
    last_num_hashes = desc.bhd_num_hashes;

    for (i = 200; i < 1000000; i += 100) {
        uint32_t est_sz;

        desc = bf_compute_bithash_est(i);
        ASSERT_LE(desc.bhd_bits_per_elt, last_bpe);
        ASSERT_LE(desc.bhd_num_hashes, last_num_hashes);

        ratio = (double)desc.bhd_num_hashes / desc.bhd_bits_per_elt;

        ASSERT_TRUE(0.699 < ratio);
        ASSERT_TRUE(0.834 > ratio);

        last_bpe = desc.bhd_bits_per_elt;
        last_num_hashes = desc.bhd_num_hashes;

        est_sz = bf_size_estimate(desc, i);
        ASSERT_EQ(1 + (desc.bhd_bits_per_elt * i) / 8, est_sz);
    }
}

MTF_DEFINE_UTEST(bloom_filter_basic, Initialization)
{
    struct bf_bithash_desc desc;
    struct bloom_filter f;
    uint8_t bits[PAGE_SIZE * 7];
    const uint nkeys = sizeof(bits) / 3;

    desc = bf_compute_bithash_est(20000);
    bf_filter_init(&f, desc, nkeys, bits, sizeof(bits));

    ASSERT_EQ(desc.bhd_num_hashes, f.bf_n_hashes);
    ASSERT_EQ(&bits[0], f.bf_bitmap);
    ASSERT_EQ(sizeof(bits), f.bf_bitmapsz);
    ASSERT_GE(8 * sizeof(bits), f.bf_modulus);
    ASSERT_GT(f.bf_modulus, 0);
    ASSERT_LE(f.bf_modulus, sizeof(bits) * CHAR_BIT);
    ASSERT_EQ((1u << f.bf_bktshift) - 1, f.bf_bktmask);
}

MTF_DEFINE_UTEST(bloom_filter_basic, BasicInsert)
{
    struct bf_bithash_desc desc;
    struct bloom_filter f;
    uint8_t *bits;
    uint32_t n_elts;
    uint32_t i, n, prob;
    uint64_t hash;
    char buf[100];

    n_elts = 10000;

    for (prob = 1000; prob < 90000; prob += 1773) {
        uint32_t fpc = 0;
        size_t sz;

        desc = bf_compute_bithash_est(prob);

        sz = ALIGN(n_elts * desc.bhd_bits_per_elt, PAGE_SIZE);
        bits = aligned_alloc(PAGE_SIZE, sz);
        memset(bits, 0, sz);
        ASSERT_NE(NULL, bits);

        bf_filter_init(&f, desc, n_elts, bits, sz);

        for (i = 0; i < n_elts; ++i) {
            n = sprintf(buf, "%x:%d", i, i);
            hash = hse_hash64(buf, n);
            bf_filter_insert_by_hash(&f, hash);
        }

        for (i = 0; i < n_elts; ++i) {
            const uint8_t *bitmap = bits;
            bool hit;

            n = sprintf(buf, "%x:%d", i, i);
            hash = hse_hash64(buf, n);

            bitmap += bf_hash2bkt(hash, f.bf_modulus, f.bf_bktshift);

            hit = bf_lookup(hash, bitmap, f.bf_n_hashes, f.bf_rotl, f.bf_bktmask);
            ASSERT_TRUE(hit);

            hit = bf_lookup(~hash, bitmap, f.bf_n_hashes, f.bf_rotl, f.bf_bktmask);
            if (hit)
                ++fpc;
        }

        ASSERT_LE(fpc, (prob * n_elts) / 1000000);

        free(bits);
    }
}

/* A lookup must read nothing but the bucket at bloom_reader_addr(). */
MTF_DEFINE_UTEST(bloom_filter_basic, ReaderAddress)
{
    const uint32_t n_elts = 10000;
    struct bloom_desc rd = {};
    struct bf_bithash_desc desc;
    struct bloom_filter f;
    uint8_t *bits;
    size_t sz, bktsz;

    desc = bf_compute_bithash_est(10000);
    sz = ALIGN(n_elts * desc.bhd_bits_per_elt / CHAR_BIT, PAGE_SIZE);
    bits = aligned_alloc(PAGE_SIZE, sz);
    ASSERT_NE(NULL, bits);
    memset(bits, 0, sz);

    bf_filter_init(&f, desc, n_elts, bits, sz);
    for (uint32_t i = 0; i < n_elts; i++)
        bf_filter_insert_by_hash(&f, hse_hash64(&i, sizeof(i)));

    /* Without a bitmap there is nothing to read, and every key may exist. */
    ASSERT_EQ(NULL, bloom_reader_addr(&rd, 1));
    ASSERT_TRUE(bloom_reader_lookup(&rd, 1));

    rd.bd_bitmap = bits;
    rd.bd_modulus = f.bf_modulus;
    rd.bd_bktshift = f.bf_bktshift;
    rd.bd_n_hashes = f.bf_n_hashes;
    rd.bd_rotl = f.bf_rotl;
    rd.bd_bktmask = f.bf_bktmask;
    bktsz = (1u << f.bf_bktshift) / CHAR_BIT;

    for (uint32_t i = 0; i < n_elts; i++) {
        const uint64_t hash = hse_hash64(&i, sizeof(i));
        const uint8_t *addr = bloom_reader_addr(&rd, hash);
        uint8_t saved[PAGE_SIZE];

        ASSERT_LE(bktsz, sizeof(saved));
        ASSERT_GE(addr, bits);
        ASSERT_LE(addr + bktsz, bits + sz);
        ASSERT_TRUE(bloom_reader_lookup(&rd, hash));

        memcpy(saved, addr, bktsz);
        memset(bits + (addr - bits), 0, bktsz);
        ASSERT_FALSE(bloom_reader_lookup(&rd, hash));
        memcpy(bits + (addr - bits), saved, bktsz);
    }

    free(bits);
}

MTF_DEFINE_UTEST(bloom_filter_basic, RepeatableBasic)
{
    const char *buf1 = "The cow jumped over the moon";
    const char *buf2 = "Now just wait a damp minute";
    uint64_t val1, val2;

    val1 = hse_hash64(buf1, strlen(buf1));
    val2 = hse_hash64(buf1, strlen(buf1));
    ASSERT_EQ(val1, val2);

    val1 = hse_hash64(buf2, strlen(buf2));
    val2 = hse_hash64(buf2, strlen(buf2));
    ASSERT_EQ(val1, val2);
}

MTF_DEFINE_UTEST(bloom_filter_basic, RepeatableEmpty)
{
    const char *buf1 = "";
    uint64_t val1, val2;

    val1 = hse_hash64(buf1, strlen(buf1));
    val2 = hse_hash64(buf1, strlen(buf1));
    ASSERT_EQ(val1, val2);
}

MTF_END_UTEST_COLLECTION(bloom_filter_basic)
