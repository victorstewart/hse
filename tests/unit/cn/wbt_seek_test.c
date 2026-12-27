/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2026 The HSE authors
 */

/* Compares where an iterator starts in random wbtrees with a sorted array of the same keys.  The keys
 * have much in common, and only a few of them fit into a page.
 */

#include <stdlib.h>
#include <string.h>

#include <hse/limits.h>

#include <hse/util/key_util.h>
#include <hse/util/keycmp.h>
#include <hse/util/page.h>

#include <hse/test/mock/mock_mpool.h>
#include <hse/test/mtf/framework.h>

#include "cn/omf.h"
#include "cn/wbt_builder.h"
#include "cn/wbt_internal.h"
#include "cn/wbt_reader.h"

#define KEYC_MAX 200
#define PGC_MAX  1100
#define TREES    300
#define SEEKS    300

struct key {
    uint32_t len;
    unsigned char data[HSE_KVS_KEY_LEN_MAX];
};

static struct key keyv[KEYC_MAX];
static int keyc;
static unsigned int seed;

static int
key_cmp(const void *a, const void *b)
{
    const struct key * const k1 = a, * const k2 = b;

    return keycmp(k1->data, k1->len, k2->data, k2->len);
}

static void
key_init(struct key *key, int syllables, int syllable_len)
{
    key->len = 0;

    while (syllables-- > 0) {
        memset(key->data + key->len, "az\x01\xf0"[rand_r(&seed) % 4], syllable_len);
        key->len += syllable_len;
    }
}

static void *
tree_create(struct mtf_test_info *lcl_ti, struct wbt_desc *desc)
{
    const int syllable_len = 1 + rand_r(&seed) % 100;
    const int syllables = 2 + rand_r(&seed) % 9;
    struct iovec iov[64];
    struct wbt_hdr_omf hdr;
    struct wbb *wbb;
    uint pgc = 0, iovc = 0;
    size_t len = 0;
    merr_t err;
    void *tree;
    int count;

    count = 1 + rand_r(&seed) % KEYC_MAX;
    for (int i = 0; i < count; i++)
        key_init(keyv + i, 1 + rand_r(&seed) % syllables, syllable_len);

    qsort(keyv, count, sizeof(*keyv), key_cmp);

    keyc = 1;
    for (int i = 1; i < count; i++) {
        if (key_cmp(keyv + keyc - 1, keyv + i))
            keyv[keyc++] = keyv[i];
    }

    err = wbb_create(&wbb, PGC_MAX, &pgc);
    ASSERT_EQ_RET(0, err, NULL);

    for (int i = 0; i < keyc; i++) {
        unsigned char kmd[64];
        struct key_obj kobj;
        size_t kmd_len = 0;
        bool added = false;

        key2kobj(&kobj, keyv[i].data, keyv[i].len);
        kmd_add_ival(kmd, &kmd_len, 1, &i, 1);

        err = wbb_add_entry(wbb, &kobj, 1, 0, kmd, kmd_len, PGC_MAX, &pgc, &added);
        ASSERT_EQ_RET(0, err, NULL);
        ASSERT_TRUE_RET(added, NULL);
    }

    err = wbb_freeze(wbb, &hdr, PGC_MAX, &pgc, iov, NELEM(iov), &iovc);
    ASSERT_EQ_RET(0, err, NULL);

    for (uint i = 0; i < iovc; i++)
        len += iov[i].iov_len;

    tree = aligned_alloc(PAGE_SIZE, roundup(len, PAGE_SIZE));
    ASSERT_NE_RET(NULL, tree, NULL);

    len = 0;
    for (uint i = 0; i < iovc; i++) {
        memcpy(tree + len, iov[i].iov_base, iov[i].iov_len);
        len += iov[i].iov_len;
    }

    wbb_destroy(wbb);

    memset(desc, 0, sizeof(*desc));
    desc->wbd_n_pages = pgc;
    desc->wbd_version = WBT_TREE_VERSION;
    desc->wbd_root = omf_wbt_root(&hdr);
    desc->wbd_leaf = omf_wbt_leaf(&hdr);
    desc->wbd_leaf_cnt = omf_wbt_leaf_cnt(&hdr);
    desc->wbd_kmd_pgc = omf_wbt_kmd_pgc(&hdr);

    return tree;
}

/* A seek finds the next key in the direction of the iterator.  Otherwise an iterator is created for a
 * prefix, it then either starts at a key with this prefix or it is at its end.
 */
static int
start_get(const struct key *key, bool seek, bool reverse)
{
    int i;

    if (reverse) {
        for (i = keyc - 1; i >= 0; i--) {
            if (keycmp(keyv[i].data, keyv[i].len, key->data, key->len) <= 0 ||
                (!seek && !keycmp_prefix(key->data, key->len, keyv[i].data, keyv[i].len)))
                break;
        }
    } else {
        for (i = 0; i < keyc; i++) {
            if (keycmp(keyv[i].data, keyv[i].len, key->data, key->len) >= 0)
                break;
        }
    }

    if (i >= 0 && i < keyc && !seek &&
        keycmp_prefix(key->data, key->len, keyv[i].data, keyv[i].len) != 0)
        return -1;

    return i;
}

static bool
seek_check(void *tree, struct wbt_desc *desc, bool seek, bool reverse)
{
    const struct kvs_mblk_desc md = { .map_base = tree };
    struct kvs_ktuple kt;
    struct wbti *wbti;
    struct key key;
    merr_t err;
    int i;

    /* Either somewhere, or near one of the keys */
    if (rand_r(&seed) % 4) {
        key = keyv[rand_r(&seed) % keyc];
        key.len = 1 + rand_r(&seed) % key.len;
        if (rand_r(&seed) % 4 == 0)
            key.data[key.len - 1] += rand_r(&seed) % 2 ? 1 : -1;
    } else {
        key_init(&key, 1 + rand_r(&seed) % 6, 1 + rand_r(&seed) % 10);
    }

    /* This is what the cursors do. */
    if (!seek && reverse)
        memset(key.data + key.len, 0xff, sizeof(key.data) - key.len);

    kvs_ktuple_init_nohash(&kt, key.data, seek ? (int32_t)key.len : -(int32_t)key.len);

    err = wbti_create(&wbti, &md, desc, &kt, reverse, false);
    if (err)
        return false;

    i = start_get(&key, seek, reverse);

    /* Some more keys, in order to cross the pages */
    for (int n = 0; n < 5; n++) {
        const bool want = i >= 0 && i < keyc;
        struct key_obj found, kobj;
        const void *kmd;
        bool more;

        more = wbti_next(wbti, &found.ko_sfx, &found.ko_sfx_len, &kmd);
        if (more != want) {
            printf("found %d instead of %d, length %u, step %d\n", more, want, key.len, n);
            return false;
        }

        if (!more)
            break;

        wbti_prefix(wbti, &found.ko_pfx, &found.ko_pfx_len);
        key2kobj(&kobj, keyv[i].data, keyv[i].len);
        if (key_obj_cmp(&found, &kobj)) {
            printf("not key %d of %d, length %u, step %d\n", i, keyc, key.len, n);
            return false;
        }

        i += reverse ? -1 : 1;
    }

    wbti_destroy(wbti);

    return true;
}

static bool
run(struct mtf_test_info *lcl_ti, bool seek, bool reverse)
{
    int pages = 0;

    for (unsigned int n = 1; n <= TREES; n++) {
        struct wbt_desc desc;
        void *tree;

        seed = n;
        tree = tree_create(lcl_ti, &desc);
        if (!tree)
            return false;

        pages = pages > desc.wbd_leaf_cnt ? pages : desc.wbd_leaf_cnt;

        for (int i = 0; i < SEEKS; i++) {
            if (!seek_check(tree, &desc, seek, reverse)) {
                printf("tree %u, %d keys in %u pages, seek %d\n", n, keyc, desc.wbd_leaf_cnt, i);
                return false;
            }
        }

        free(tree);
    }

    return pages > 10;
}

static int
collection_pre(struct mtf_test_info *info)
{
    mock_mpool_set();

    return wbti_init() ? EX_SOFTWARE : 0;
}

static int
collection_post(struct mtf_test_info *info)
{
    wbti_fini();
    mock_mpool_unset();

    return 0;
}

MTF_BEGIN_UTEST_COLLECTION_PREPOST(wbt_seek_test, collection_pre, collection_post);

MTF_DEFINE_UTEST(wbt_seek_test, seek_forward)
{
    ASSERT_TRUE(run(lcl_ti, true, false));
}

MTF_DEFINE_UTEST(wbt_seek_test, seek_reverse)
{
    ASSERT_TRUE(run(lcl_ti, true, true));
}

MTF_DEFINE_UTEST(wbt_seek_test, prefix_forward)
{
    ASSERT_TRUE(run(lcl_ti, false, false));
}

MTF_DEFINE_UTEST(wbt_seek_test, prefix_reverse)
{
    ASSERT_TRUE(run(lcl_ti, false, true));
}

MTF_END_UTEST_COLLECTION(wbt_seek_test)
