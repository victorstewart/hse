/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2026 The HSE authors
 */

#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <sys/resource.h>
#include <sys/stat.h>

#include <hse/experimental.h>
#include <hse/hse.h>

#include <hse/error/merr.h>
#include <hse/ikvdb/c0.h>
#include <hse/ikvdb/cn.h>
#include <hse/ikvdb/ikvdb.h>
#include <hse/ikvdb/kvdb_ctxn.h>
#include <hse/ikvdb/multi_get.h>
#include <hse/util/atomic.h>
#include <hse/util/base.h>

#include <hse/test/fixtures/kvdb.h>
#include <hse/test/fixtures/kvs.h>
#include <hse/test/mtf/framework.h>

#include "cn/cn_tree_internal.h"
#include "kvdb/viewset.h"

/* Keys are "<16 byte group>.<4 digits>", GROUPC groups of GROUPSZ keys each. */
#define GROUPC   60
#define GROUPSZ  100
#define KEYC     (GROUPC * GROUPSZ)
#define VLEN_MAX (300 << 10)
#define BATCHMAX 300
#define BUFSZ    (64 << 20)

static uint32_t genv[KEYC];   /* what each key should contain, 0 if it does not exist */
static uint32_t txgenv[KEYC]; /* the same as seen by the open transaction */
static uint32_t gen;
static char *buf;
static uint64_t *valbuf, *expectbuf, *pattern;

static struct hse_kvdb *kvdb;
static struct hse_kvs *kvs;

/* The linker redirects all calls of c0_get() to the wrapper. */
static atomic_int get_calls;   /* if not 0, count the calls to let some of them fail */
static void (*get_hook)(void); /* called once, after @get_hook_calls more calls */
static int get_hook_calls;

merr_t
__real_c0_get(
    struct c0 *c0,
    const struct kvs_ktuple *kt,
    uint64_t view_seqno,
    uintptr_t seqnoref,
    enum key_lookup_res *res,
    struct kvs_buf *vbuf);

merr_t
__wrap_c0_get(
    struct c0 *c0,
    const struct kvs_ktuple *kt,
    uint64_t view_seqno,
    uintptr_t seqnoref,
    enum key_lookup_res *res,
    struct kvs_buf *vbuf)
{
    if (atomic_load(&get_calls) > 0) {
        const int nr = atomic_fetch_add(&get_calls, 1);

        if (nr >= 70 && nr <= 72)
            return merr(EIO);
        if (nr == 90)
            return merr(EPROTO);
    }

    if (get_hook && get_hook_calls-- == 0) {
        void (*hook)(void) = get_hook;

        get_hook = NULL;
        hook();
    }

    return __real_c0_get(c0, kt, view_seqno, seqnoref, res, vbuf);
}

/* What the last multi-get of this thread did to get its view */
static thread_local uint64_t view_tseqno;
static thread_local int view_waits;
static thread_local bool view_fail;

merr_t
__real_viewset_insert(struct viewset *vs, uint64_t *viewp, uint64_t *tseqnop, void **cookiep);

merr_t
__wrap_viewset_insert(struct viewset *vs, uint64_t *viewp, uint64_t *tseqnop, void **cookiep)
{
    merr_t err;

    if (view_fail)
        return merr(ENOMEM);

    err = __real_viewset_insert(vs, viewp, tseqnop, cookiep);

    view_tseqno = *tseqnop;
    view_waits = 0;

    return err;
}

void
__real_kvdb_ctxn_set_wait_commits(struct kvdb_ctxn_set *set, uint64_t head);

void
__wrap_kvdb_ctxn_set_wait_commits(struct kvdb_ctxn_set *set, uint64_t head)
{
    if (head == view_tseqno)
        view_waits++;

    __real_kvdb_ctxn_set_wait_commits(set, head);
}

static int
collection_pre(struct mtf_test_info *info)
{
    buf = malloc(BUFSZ);
    valbuf = malloc(HSE_KVS_VALUE_LEN_MAX);
    expectbuf = malloc(VLEN_MAX);
    pattern = malloc(3 * VLEN_MAX);

    /* Half of it can be compressed. */
    for (size_t i = 0; i < 3 * VLEN_MAX / 8; i++)
        pattern[i] = i % 8 < 4 ? 0 : i * 0x9e3779b97f4a7c15ul;

    return 0;
}

static int
collection_post(struct mtf_test_info *info)
{
    free(buf);
    free(valbuf);
    free(expectbuf);
    free(pattern);

    return 0;
}

static int
test_pre(struct mtf_test_info *info)
{
    memset(genv, 0, sizeof(genv));
    gen = 0;

    return 0;
}

static int
test_post(struct mtf_test_info *info)
{
    atomic_store(&get_calls, 0);
    get_hook = NULL;

    return 0;
}

MTF_BEGIN_UTEST_COLLECTION_PREPOST(multi_get_test, collection_pre, collection_post)

static uint32_t
mix(uint64_t x)
{
    return (x + 1) * 0x9e3779b97f4a7c15ul >> 33;
}

static size_t
key_make(char *key, uint32_t k)
{
    return sprintf(
        key, "group%011u.%04u", mix(k / GROUPSZ) % 1000000 * 100 + k / GROUPSZ, k % GROUPSZ);
}

/* From empty values and those that go into the kblocks to large ones */
static size_t
val_make(uint64_t *val, uint32_t key, uint32_t g)
{
    const uint32_t r = mix(key * 1000003ul + g);
    const size_t maxv[] = { 9, 9, 100, 1000, 1000, 5000, 5000, 20000 };
    const size_t max = r % 500 == 0 ? VLEN_MAX : maxv[r % 8];
    const size_t len = r / 8 % (max + 1);

    memcpy(val, pattern + r % (VLEN_MAX / 8), len);
    if (len >= 8) {
        ((uint32_t *)val)[0] = key;
        ((uint32_t *)val)[1] = g;
    }

    return len;
}

/* Whether multi-gets assume that data has to be read from media */
static void
media_set(bool media)
{
    struct cn_tree *tree = cn_get_tree(ikvdb_kvs_get_cn(kvs));

    atomic_set(&tree->ct_mget_media, media);
}

static void
kvdb_make(struct mtf_test_info *lcl_ti, const char *cparam)
{
    hse_err_t err;

    err = fxt_kvdb_setup(mtf_kvdb_home, 0, NULL, 0, NULL, &kvdb);
    ASSERT_EQ(0, hse_err_to_errno(err));
    err = fxt_kvs_setup(kvdb, "kvs", 0, NULL, cparam ? 1 : 0, &cparam, &kvs);
    ASSERT_EQ(0, hse_err_to_errno(err));
    err = hse_kvdb_close(kvdb);
    ASSERT_EQ(0, hse_err_to_errno(err));
}

static void
kvdb_open(struct mtf_test_info *lcl_ti, bool txn, const char *rparam)
{
    const char *paramv[] = { txn ? "transactions.enabled=true" : "transactions.enabled=false",
                             rparam };
    const char *no_wal = "durability.enabled=false";
    hse_err_t err;

    /* Without a WAL, hse_kvdb_sync() moves all data from c0 to cn. */
    err = hse_kvdb_open(mtf_kvdb_home, 1, &no_wal, &kvdb);
    ASSERT_EQ(0, hse_err_to_errno(err));
    err = hse_kvdb_kvs_open(kvdb, "kvs", rparam ? 2 : 1, paramv, &kvs);
    ASSERT_EQ(0, hse_err_to_errno(err));
}

static void
kvdb_done(struct mtf_test_info *lcl_ti)
{
    hse_err_t err;

    err = hse_kvdb_close(kvdb);
    ASSERT_EQ(0, hse_err_to_errno(err));
    err = hse_kvdb_drop(mtf_kvdb_home);
    ASSERT_EQ(0, hse_err_to_errno(err));
}

static int
file_uncache(const char *path, const struct stat *sb, int type, struct FTW *ftw)
{
    int fd;

    if (type != FTW_F)
        return 0;

    fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;

    fsync(fd);
    posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);

    return close(fd);
}

/* Drop the data of the KVDB, which must be closed, from the page cache. */
static void
uncache(struct mtf_test_info *lcl_ti)
{
    ASSERT_EQ(0, nftw(mtf_kvdb_home, file_uncache, 16, FTW_PHYS));
}

/* Put or delete @c keys in one transaction, whose view is @v. */
static void
update(struct mtf_test_info *lcl_ti, struct hse_kvdb_txn *txn, uint32_t *v, int c, bool prefixed)
{
    char key[32];
    hse_err_t err;

    /* Prefix deletes don't affect what the same transaction puts, hence begin with them. */
    for (int i = 0; i < 6 && prefixed; i++) {
        const uint32_t k = mix(++gen) % GROUPC * GROUPSZ;

        key_make(key, k);
        err = hse_kvs_prefix_delete(kvs, 0, txn, key, 16);
        ASSERT_EQ(0, hse_err_to_errno(err));
        memset(v + k, 0, GROUPSZ * sizeof(*v));
    }

    for (int i = 0; i < c; i++) {
        const uint32_t k = mix(++gen) % KEYC;
        const size_t klen = key_make(key, k);

        if (mix(gen * 7ul) % 10 == 0) {
            err = hse_kvs_delete(kvs, 0, txn, key, klen);
            v[k] = 0;
        } else {
            err = hse_kvs_put(kvs, 0, txn, key, klen, valbuf, val_make(valbuf, k, gen));
            v[k] = gen;
        }
        ASSERT_EQ(0, hse_err_to_errno(err));
    }
}

/* Compare one multi-get of @c keys with what they should contain, and with single gets. */
static void
verify_batch(
    struct mtf_test_info *lcl_ti,
    struct hse_kvdb_txn *txn,
    const uint32_t *v,
    int c,
    size_t bufsz)
{
    static struct hse_kvs_multi_get_entry entryv[BATCHMAX];
    static uint32_t kv[BATCHMAX];
    static char keyv[BATCHMAX][32];
    static uint32_t seed;
    const bool one_group = mix(++seed) % 2;
    const uint32_t first = mix(seed * 3ul);
    size_t used = 0;
    hse_err_t err;

    ASSERT_LE(c, BATCHMAX);
    ASSERT_LE(bufsz, BUFSZ);

    memset(entryv, 0xa5, sizeof(entryv));
    memset(buf, 0xa5, min_t(size_t, bufsz + 8, BUFSZ));

    for (int i = 0; i < c; i++) {
        kv[i] = one_group ? first % GROUPC * GROUPSZ + mix(seed * 1009ul + i) % GROUPSZ
                          : mix(seed * 1009ul + i) % KEYC;
        entryv[i].entry_key = keyv[i];
        entryv[i].entry_key_len = key_make(keyv[i], kv[i]);
    }

    err = hse_kvs_multi_get(kvs, 0, txn, entryv, c, bufsz ? buf : NULL, bufsz);
    ASSERT_EQ(0, hse_err_to_errno(err));

    for (int i = 0; i < c; i++) {
        const struct hse_kvs_multi_get_entry *entry = entryv + i;
        const uint32_t g = v[kv[i]];
        size_t len;
        bool found;

        ASSERT_EQ(keyv[i], entry->entry_key);
        ASSERT_EQ(0, hse_err_to_errno(entry->entry_err));
        ASSERT_EQ(g != 0, entry->entry_found);

        err = hse_kvs_get(
            kvs, 0, txn, keyv[i], entry->entry_key_len, &found, valbuf, HSE_KVS_VALUE_LEN_MAX,
            &len);
        ASSERT_EQ(0, hse_err_to_errno(err));
        ASSERT_EQ(found, entry->entry_found);

        if (!found) {
            ASSERT_EQ(NULL, entry->entry_val);
            ASSERT_EQ(0, entry->entry_val_len);
            continue;
        }

        ASSERT_EQ(len, entry->entry_val_len);
        ASSERT_EQ(val_make(expectbuf, kv[i], g), len);

        if (bufsz == 0) {
            ASSERT_EQ(NULL, entry->entry_val);
            continue;
        }

        if (entry->entry_val) {
            const char *val = entry->entry_val;

            ASSERT_TRUE(val >= buf && val + len <= buf + bufsz);
            ASSERT_EQ(0, (val - buf) % 8);
            ASSERT_EQ(0, memcmp(expectbuf, val, len));
            used += roundup(len, 8);
        }
    }

    /* The buffer must hold every value that would have fit at the end, and nothing behind it
     * may have been written.
     */
    for (int i = 0; i < c && bufsz > 0; i++) {
        if (entryv[i].entry_found && !entryv[i].entry_val)
            ASSERT_GT(used + entryv[i].entry_val_len, bufsz);
    }
    if (bufsz + 8 <= BUFSZ) {
        for (int i = 0; i < 8; i++)
            ASSERT_EQ((char)0xa5, buf[bufsz + i]);
    }
}

static void
verify(struct mtf_test_info *lcl_ti, struct hse_kvdb_txn *txn, const uint32_t *v)
{
    const int cv[] = { 1, 2, 5, 63, 64, 65, 128, BATCHMAX };
    const size_t bufszv[] = { BUFSZ, BUFSZ, 0, 5000, 100001 };

    for (int i = 0; i < 80; i++) {
        media_set(i % 2);
        verify_batch(lcl_ti, txn, v, cv[i % NELEM(cv)], bufszv[i % NELEM(bufszv)]);
    }
}

static void
compact(struct mtf_test_info *lcl_ti)
{
    struct hse_kvdb_compact_status status;
    hse_err_t err;

    err = hse_kvdb_compact(kvdb, HSE_KVDB_COMPACT_FULL);
    ASSERT_EQ(0, hse_err_to_errno(err));
    for (int i = 0; i < 300; i++) {
        usleep(100000);
        err = hse_kvdb_compact_status_get(kvdb, &status);
        ASSERT_EQ(0, hse_err_to_errno(err));
        if (!status.kvcs_active)
            break;
    }
}

/* Every state data can be in, with several versions of it on top of each other */
static void
states(struct mtf_test_info *lcl_ti, const char *cparam, const char *rparam)
{
    struct hse_kvdb_txn *txn;
    hse_err_t err;

    kvdb_make(lcl_ti, cparam);
    kvdb_open(lcl_ti, true, rparam);
    txn = hse_kvdb_txn_alloc(kvdb);
    ASSERT_NE(NULL, txn);

    for (int round = 0; round < 6; round++) {
        err = hse_kvdb_txn_begin(kvdb, txn);
        ASSERT_EQ(0, hse_err_to_errno(err));
        memcpy(txgenv, genv, sizeof(txgenv));

        update(lcl_ti, txn, txgenv, round == 0 ? 2 * KEYC : KEYC / 4, cparam);

        /* Move what is not committed yet from c0 to lc. */
        if (round % 2 == 1) {
            verify(lcl_ti, txn, txgenv);
            err = hse_kvdb_sync(kvdb, 0);
            ASSERT_EQ(0, hse_err_to_errno(err));
        }

        /* Uncommitted, from the inside and the outside */
        verify(lcl_ti, txn, txgenv);
        verify(lcl_ti, NULL, genv);

        if (round % 3 == 1) {
            err = hse_kvdb_txn_abort(kvdb, txn);
        } else {
            err = hse_kvdb_txn_commit(kvdb, txn);
            memcpy(genv, txgenv, sizeof(genv));
        }
        ASSERT_EQ(0, hse_err_to_errno(err));
        verify(lcl_ti, NULL, genv);

        /* A transaction doesn't see what happens after it began. */
        err = hse_kvdb_txn_begin(kvdb, txn);
        ASSERT_EQ(0, hse_err_to_errno(err));
        memcpy(txgenv, genv, sizeof(txgenv));

        {
            struct hse_kvdb_txn *other = hse_kvdb_txn_alloc(kvdb);

            err = hse_kvdb_txn_begin(kvdb, other);
            ASSERT_EQ(0, hse_err_to_errno(err));
            update(lcl_ti, other, genv, KEYC / 10, cparam);
            err = hse_kvdb_txn_commit(kvdb, other);
            ASSERT_EQ(0, hse_err_to_errno(err));
            hse_kvdb_txn_free(kvdb, other);
        }

        err = hse_kvdb_sync(kvdb, 0);
        ASSERT_EQ(0, hse_err_to_errno(err));

        if (round == 3)
            compact(lcl_ti);

        verify(lcl_ti, txn, txgenv);
        verify(lcl_ti, NULL, genv);

        err = hse_kvdb_txn_abort(kvdb, txn);
        ASSERT_EQ(0, hse_err_to_errno(err));

        /* From here on all data so far is in cn. */
        if (round % 2 == 0) {
            hse_kvdb_txn_free(kvdb, txn);
            err = hse_kvdb_close(kvdb);
            ASSERT_EQ(0, hse_err_to_errno(err));
            uncache(lcl_ti);
            kvdb_open(lcl_ti, true, rparam);
            txn = hse_kvdb_txn_alloc(kvdb);
            ASSERT_NE(NULL, txn);

            /* Without media_set(), to let it find out by itself */
            for (int i = 0; i < 20; i++)
                verify_batch(lcl_ti, NULL, genv, 1 + 7 * i, BUFSZ);
            verify(lcl_ti, NULL, genv);
        }
    }

    hse_kvdb_txn_free(kvdb, txn);
    kvdb_done(lcl_ti);
}

MTF_DEFINE_UTEST_PREPOST(multi_get_test, states_default, test_pre, test_post)
{
    states(lcl_ti, NULL, NULL);
}

MTF_DEFINE_UTEST_PREPOST(multi_get_test, states_prefixed, test_pre, test_post)
{
    states(lcl_ti, "prefix.length=16", "cn_mcache_vmax=1048577");
}

MTF_DEFINE_UTEST_PREPOST(multi_get_test, states_compressed, test_pre, test_post)
{
    states(lcl_ti, "prefix.length=16", "value.compression.default=on");
}

MTF_DEFINE_UTEST_PREPOST(multi_get_test, states_suffixed, test_pre, test_post)
{
    states(lcl_ti, NULL, "kvs_sfx_len=5");
}

MTF_DEFINE_UTEST_PREPOST(multi_get_test, arguments, test_pre, test_post)
{
    struct hse_kvs_multi_get_entry entryv[3] = {
        { .entry_key = "a", .entry_key_len = 1 },
        { .entry_key = "b", .entry_key_len = 1 },
        { .entry_key = "c", .entry_key_len = 1 },
    };
    char val[64];
    hse_err_t err;

    kvdb_make(lcl_ti, NULL);
    kvdb_open(lcl_ti, false, NULL);

    err = hse_kvs_multi_get(NULL, 0, NULL, entryv, 3, val, sizeof(val));
    ASSERT_EQ(EINVAL, hse_err_to_errno(err));
    err = hse_kvs_multi_get(kvs, 1, NULL, entryv, 3, val, sizeof(val));
    ASSERT_EQ(EINVAL, hse_err_to_errno(err));
    err = hse_kvs_multi_get(kvs, 0, NULL, NULL, 3, val, sizeof(val));
    ASSERT_EQ(EINVAL, hse_err_to_errno(err));
    err = hse_kvs_multi_get(kvs, 0, NULL, entryv, 3, NULL, sizeof(val));
    ASSERT_EQ(EINVAL, hse_err_to_errno(err));

    err = hse_kvs_multi_get(kvs, 0, NULL, NULL, 0, NULL, 0);
    ASSERT_EQ(0, hse_err_to_errno(err));

    entryv[2].entry_key = NULL;
    err = hse_kvs_multi_get(kvs, 0, NULL, entryv, 3, val, sizeof(val));
    ASSERT_EQ(EINVAL, hse_err_to_errno(err));

    entryv[2].entry_key = "c";
    entryv[2].entry_key_len = 0;
    err = hse_kvs_multi_get(kvs, 0, NULL, entryv, 3, val, sizeof(val));
    ASSERT_EQ(ENOENT, hse_err_to_errno(err));

    entryv[2].entry_key_len = HSE_KVS_KEY_LEN_MAX + 1;
    err = hse_kvs_multi_get(kvs, 0, NULL, entryv, 3, val, sizeof(val));
    ASSERT_EQ(ENAMETOOLONG, hse_err_to_errno(err));

    kvdb_done(lcl_ti);
}

MTF_DEFINE_UTEST_PREPOST(multi_get_test, buffer, test_pre, test_post)
{
    struct hse_kvs_multi_get_entry entryv[] = {
        { .entry_key = "a", .entry_key_len = 1 }, /* 10 bytes, takes 16 */
        { .entry_key = "b", .entry_key_len = 1 }, /* 100 bytes, doesn't fit */
        { .entry_key = "c", .entry_key_len = 1 }, /* 8 bytes, just fits */
        { .entry_key = "d", .entry_key_len = 1 }, /* empty, fits even if nothing is left */
        { .entry_key = "a", .entry_key_len = 1 }, /* again, nothing is left */
        { .entry_key = "e", .entry_key_len = 1 }, /* does not exist */
    };
    char val[100];
    uint64_t space[4];
    hse_err_t err;

    kvdb_make(lcl_ti, NULL);
    kvdb_open(lcl_ti, false, "value.compression.default=on");

    memset(val, 'x', sizeof(val));
    err = hse_kvs_put(kvs, 0, NULL, "a", 1, val, 10);
    ASSERT_EQ(0, hse_err_to_errno(err));
    err = hse_kvs_put(kvs, 0, NULL, "b", 1, val, 100);
    ASSERT_EQ(0, hse_err_to_errno(err));
    err = hse_kvs_put(kvs, 0, NULL, "c", 1, val, 8);
    ASSERT_EQ(0, hse_err_to_errno(err));
    err = hse_kvs_put(kvs, 0, NULL, "d", 1, NULL, 0);
    ASSERT_EQ(0, hse_err_to_errno(err));

    /* First in memory, then in cn */
    for (int i = 0; i < 2; i++) {
        const char *base = (const char *)space;

        err = hse_kvs_multi_get(kvs, 0, NULL, entryv, NELEM(entryv), space, 24);
        ASSERT_EQ(0, hse_err_to_errno(err));

        ASSERT_TRUE(entryv[0].entry_found);
        ASSERT_EQ(10, entryv[0].entry_val_len);
        ASSERT_EQ(base, entryv[0].entry_val);
        ASSERT_TRUE(entryv[1].entry_found);
        ASSERT_EQ(100, entryv[1].entry_val_len);
        ASSERT_EQ(NULL, entryv[1].entry_val);
        ASSERT_TRUE(entryv[2].entry_found);
        ASSERT_EQ(8, entryv[2].entry_val_len);
        ASSERT_EQ(base + 16, entryv[2].entry_val);
        ASSERT_TRUE(entryv[3].entry_found);
        ASSERT_EQ(0, entryv[3].entry_val_len);
        ASSERT_NE(NULL, entryv[3].entry_val);
        ASSERT_TRUE(entryv[4].entry_found);
        ASSERT_EQ(10, entryv[4].entry_val_len);
        ASSERT_EQ(NULL, entryv[4].entry_val);
        ASSERT_FALSE(entryv[5].entry_found);
        ASSERT_EQ(NULL, entryv[5].entry_val);

        err = hse_kvdb_close(kvdb);
        ASSERT_EQ(0, hse_err_to_errno(err));
        kvdb_open(lcl_ti, false, "value.compression.default=on");
    }

    kvdb_done(lcl_ti);
}

/* The length of a value doesn't depend on the buffer, or on where the value is. */
MTF_DEFINE_UTEST_PREPOST(multi_get_test, value_length, test_pre, test_post)
{
    const size_t bufszv[] = { 0, 1, 100, 3999, 4000, 5000 };
    enum hse_kvs_pfx_probe_cnt cnt;
    char val[5000], out[5001], keybuf[HSE_KVS_KEY_LEN_MAX];
    size_t len, klen;
    hse_err_t err;
    bool found;

    kvdb_make(lcl_ti, "prefix.length=3");
    kvdb_open(lcl_ti, false, "value.compression.default=on");

    memset(val, 'x', sizeof(val));
    err = hse_kvs_put(kvs, 0, NULL, "key1", 4, val, 4000);
    ASSERT_EQ(0, hse_err_to_errno(err));

    for (int i = 0; i < 2; i++) {
        for (int j = 0; j < NELEM(bufszv); j++) {
            const size_t copied = min_t(size_t, 4000, bufszv[j]);

            memset(out, 0, sizeof(out));
            err = hse_kvs_get(
                kvs, 0, NULL, "key1", 4, &found, bufszv[j] ? out : NULL, bufszv[j], &len);
            ASSERT_EQ(0, hse_err_to_errno(err));
            ASSERT_TRUE(found);
            ASSERT_EQ(4000, len);
            ASSERT_EQ(0, memcmp(val, out, copied));
            ASSERT_EQ(0, out[bufszv[j]]);

            memset(out, 0, sizeof(out));
            err = hse_kvs_prefix_probe(
                kvs, 0, NULL, "key", 3, &cnt, keybuf, sizeof(keybuf), &klen, bufszv[j] ? out : NULL,
                bufszv[j], &len);
            ASSERT_EQ(0, hse_err_to_errno(err));
            ASSERT_EQ(HSE_KVS_PFX_FOUND_ONE, cnt);
            ASSERT_EQ(4000, len);
            ASSERT_EQ(0, memcmp(val, out, copied));
            ASSERT_EQ(0, out[bufszv[j]]);
        }

        err = hse_kvdb_close(kvdb);
        ASSERT_EQ(0, hse_err_to_errno(err));
        kvdb_open(lcl_ti, false, "value.compression.default=on");
    }

    kvdb_done(lcl_ti);
}

/* An error of one key is not an error of the others, and is not lost. */
MTF_DEFINE_UTEST_PREPOST(multi_get_test, errors, test_pre, test_post)
{
    struct hse_kvs_multi_get_entry entryv[100];
    char keyv[100][32];
    struct hse_kvdb_txn *txn;
    hse_err_t err;

    kvdb_make(lcl_ti, NULL);
    kvdb_open(lcl_ti, false, NULL);
    txn = hse_kvdb_txn_alloc(kvdb);
    ASSERT_NE(NULL, txn);

    for (int i = 0; i < 100; i++) {
        entryv[i].entry_key = keyv[i];
        entryv[i].entry_key_len = key_make(keyv[i], i);
        err = hse_kvs_put(kvs, 0, NULL, keyv[i], entryv[i].entry_key_len, &i, sizeof(i));
        ASSERT_EQ(0, hse_err_to_errno(err));
    }

    atomic_store(&get_calls, 1);
    err = hse_kvs_multi_get(kvs, 0, NULL, entryv, 100, buf, BUFSZ);
    atomic_store(&get_calls, 0);

    ASSERT_EQ(EIO, hse_err_to_errno(err));
    for (int i = 0; i < 100; i++) {
        const int expect = i >= 69 && i <= 71 ? EIO : i == 89 ? EPROTO : 0;

        ASSERT_EQ(expect, hse_err_to_errno(entryv[i].entry_err));
        ASSERT_EQ(expect == 0, entryv[i].entry_found);
        if (expect) {
            ASSERT_EQ(NULL, entryv[i].entry_val);
            ASSERT_EQ(0, entryv[i].entry_val_len);
        } else {
            ASSERT_EQ(sizeof(i), entryv[i].entry_val_len);
            ASSERT_EQ(0, memcmp(&i, entryv[i].entry_val, sizeof(i)));
        }
    }

    /* No view, hence no values. */
    view_fail = true;
    err = hse_kvs_multi_get(kvs, 0, NULL, entryv, 100, buf, BUFSZ);
    view_fail = false;
    ASSERT_EQ(ENOMEM, hse_err_to_errno(err));
    for (int i = 0; i < 100; i++) {
        ASSERT_EQ(ENOMEM, hse_err_to_errno(entryv[i].entry_err));
        ASSERT_FALSE(entryv[i].entry_found);
        ASSERT_EQ(NULL, entryv[i].entry_val);
        ASSERT_EQ(0, entryv[i].entry_val_len);
    }

    /* The KVS doesn't support transactions. */
    err = hse_kvs_multi_get(kvs, 0, txn, entryv, 100, buf, BUFSZ);
    ASSERT_EQ(EINVAL, hse_err_to_errno(err));
    hse_kvdb_txn_free(kvdb, txn);
    err = hse_kvdb_close(kvdb);
    ASSERT_EQ(0, hse_err_to_errno(err));

    /* It does, but the transaction isn't active. */
    kvdb_open(lcl_ti, true, NULL);
    txn = hse_kvdb_txn_alloc(kvdb);
    ASSERT_NE(NULL, txn);
    err = hse_kvs_multi_get(kvs, 0, txn, entryv, 100, buf, BUFSZ);
    ASSERT_NE(0, hse_err_to_errno(err));
    for (int i = 0; i < 100; i++) {
        ASSERT_EQ(hse_err_to_errno(err), hse_err_to_errno(entryv[i].entry_err));
        ASSERT_FALSE(entryv[i].entry_found);
        ASSERT_EQ(NULL, entryv[i].entry_val);
    }

    hse_kvdb_txn_free(kvdb, txn);
    kvdb_done(lcl_ti);
}

static uint64_t horizon; /* compaction may drop what is only visible to views before it */
static bool view_was_awaited;

/* Overwrite and delete everything, and try to get rid of the old data. */
static void
overwrite_all(void)
{
    struct hse_kvdb_compact_status status = { .kvcs_active = 1 };
    char key[32];

    for (int round = 0; round < 3; round++) {
        for (uint32_t k = 0; k < GROUPSZ * 2; k++) {
            const size_t klen = key_make(key, k);

            if (k % 3 == 0)
                hse_kvs_delete(kvs, 0, NULL, key, klen);
            else
                hse_kvs_put(kvs, 0, NULL, key, klen, "new", 3);
        }
        hse_kvdb_sync(kvdb, 0);
    }

    horizon = ikvdb_horizon((struct ikvdb *)kvdb);
    view_was_awaited = view_waits == 1;

    hse_kvdb_compact(kvdb, HSE_KVDB_COMPACT_FULL);
    for (int i = 0; i < 100 && status.kvcs_active; i++) {
        usleep(100000);
        hse_kvdb_compact_status_get(kvdb, &status);
    }
}

/* All keys must be read as they were at the start of the call, even if they have been
 * overwritten and moved, and the old data been compacted meanwhile.
 */
MTF_DEFINE_UTEST_PREPOST(multi_get_test, view_kept, test_pre, test_post)
{
    static struct hse_kvs_multi_get_entry entryv[GROUPSZ * 2];
    static char keyv[GROUPSZ * 2][32];
    uint64_t before;
    hse_err_t err;

    kvdb_make(lcl_ti, NULL);
    kvdb_open(lcl_ti, false, NULL);

    /* While the first key is looked up, one in the middle, and the first of the second batch */
    for (int i = 0; i < 3; i++) {
        for (uint32_t k = 0; k < NELEM(entryv); k++) {
            entryv[k].entry_key = keyv[k];
            entryv[k].entry_key_len = key_make(keyv[k], k);
            err = hse_kvs_put(
                kvs, 0, NULL, keyv[k], entryv[k].entry_key_len, valbuf, val_make(valbuf, k, i + 1));
            ASSERT_EQ(0, hse_err_to_errno(err));
        }
        if (i == 1) {
            err = hse_kvdb_sync(kvdb, 0);
            ASSERT_EQ(0, hse_err_to_errno(err));
        }

        get_hook_calls = (int[]){ 0, 30, KVS_MGET_MAX }[i];
        get_hook = overwrite_all;
        before = ikvdb_horizon((struct ikvdb *)kvdb);
        err = hse_kvs_multi_get(kvs, 0, NULL, entryv, NELEM(entryv), buf, BUFSZ);
        ASSERT_EQ(0, hse_err_to_errno(err));
        ASSERT_EQ(NULL, get_hook);
        ASSERT_TRUE(view_was_awaited);

        /* The view was kept during the call, and is not kept any longer. */
        ASSERT_LE(horizon, before);
        ASSERT_GT(ikvdb_horizon((struct ikvdb *)kvdb), before);

        for (uint32_t k = 0; k < NELEM(entryv); k++) {
            ASSERT_TRUE(entryv[k].entry_found);
            ASSERT_EQ(val_make(expectbuf, k, i + 1), entryv[k].entry_val_len);
            ASSERT_EQ(0, memcmp(expectbuf, entryv[k].entry_val, entryv[k].entry_val_len));
        }

        /* The next call sees the new data. */
        err = hse_kvs_multi_get(kvs, 0, NULL, entryv, NELEM(entryv), buf, BUFSZ);
        ASSERT_EQ(0, hse_err_to_errno(err));
        for (uint32_t k = 0; k < NELEM(entryv); k++) {
            ASSERT_EQ(k % 3 != 0, entryv[k].entry_found);
            if (entryv[k].entry_found) {
                ASSERT_EQ(3, entryv[k].entry_val_len);
                ASSERT_EQ(0, memcmp("new", entryv[k].entry_val, 3));
            }
        }
    }

    kvdb_done(lcl_ti);
}

static long
majflt(void)
{
    struct rusage ru;

    getrusage(RUSAGE_THREAD, &ru);

    return ru.ru_majflt;
}

/* Read-ahead can't change results.  Make sure that it reads what the lookups need, and
 * that a multi-get turns it on and off by itself.
 */
MTF_DEFINE_UTEST_PREPOST(multi_get_test, cold_cache, test_pre, test_post)
{
    static struct hse_kvs_multi_get_entry entryv[64];
    static char keyv[64][32];
    char val[1000];
    long faults[3];
    hse_err_t err;
    bool found;
    size_t len;

    kvdb_make(lcl_ti, NULL);

    /* Two kvsets, both have all groups. */
    for (uint32_t i = 0; i < 2; i++) {
        kvdb_open(lcl_ti, false, NULL);
        for (uint32_t k = i; k < 10 * KEYC; k += 2) {
            memset(val, k, sizeof(val));
            err = hse_kvs_put(kvs, 0, NULL, keyv[0], key_make(keyv[0], k), val, sizeof(val));
            ASSERT_EQ(0, hse_err_to_errno(err));
        }
        err = hse_kvdb_close(kvdb);
        ASSERT_EQ(0, hse_err_to_errno(err));
    }

    for (int i = 0; i < 64; i++) {
        entryv[i].entry_key = keyv[i];
        entryv[i].entry_key_len = key_make(keyv[i], mix(i) % (10 * KEYC));
    }

    /* Single gets, a multi-get with read-ahead, and one that has to find out */
    for (int mode = 0; mode < 3; mode++) {
        struct cn_tree *tree;

        uncache(lcl_ti);
        kvdb_open(lcl_ti, false, NULL);
        tree = cn_get_tree(ikvdb_kvs_get_cn(kvs));
        ASSERT_EQ(0, atomic_read(&tree->ct_mget_media));
        media_set(mode == 1);

        faults[mode] = majflt();
        if (mode == 0) {
            for (int i = 0; i < 64; i++) {
                err = hse_kvs_get(
                    kvs, 0, NULL, keyv[i], entryv[i].entry_key_len, &found, val, sizeof(val), &len);
                ASSERT_EQ(0, hse_err_to_errno(err));
                ASSERT_TRUE(found);
            }
        } else {
            err = hse_kvs_multi_get(kvs, 0, NULL, entryv, 64, buf, BUFSZ);
            ASSERT_EQ(0, hse_err_to_errno(err));
        }
        faults[mode] = majflt() - faults[mode];

        if (mode > 0 && faults[0] > 32) {
            ASSERT_LE(faults[mode], faults[0] / (mode == 1 ? 16 : 4));
            ASSERT_EQ(1, atomic_read(&tree->ct_mget_media));

            /* The second time everything is in memory. */
            err = hse_kvs_multi_get(kvs, 0, NULL, entryv, 64, buf, BUFSZ);
            ASSERT_EQ(0, hse_err_to_errno(err));
            ASSERT_EQ(0, atomic_read(&tree->ct_mget_media));
        }

        for (int i = 0; i < 64 && mode > 0; i++) {
            memset(val, mix(i) % (10 * KEYC), sizeof(val));
            ASSERT_TRUE(entryv[i].entry_found);
            ASSERT_EQ(sizeof(val), entryv[i].entry_val_len);
            ASSERT_EQ(0, memcmp(val, entryv[i].entry_val, sizeof(val)));
        }

        err = hse_kvdb_close(kvdb);
        ASSERT_EQ(0, hse_err_to_errno(err));
    }

    if (faults[0] <= 32)
        printf("Data was not read from media, can't test read-ahead\n");
    else
        printf(
            "Page faults that had to wait for media: %ld %ld %ld\n", faults[0], faults[1],
            faults[2]);

    err = hse_kvdb_drop(mtf_kvdb_home);
    ASSERT_EQ(0, hse_err_to_errno(err));
}

/* Writers always change all keys of a set at once. */
#define SETC  4
#define SETSZ 200

static atomic_int stop;
static atomic_ulong committed[SETC];
static atomic_int failures;
static atomic_ulong reads;

static size_t
set_val(uint64_t *val, uint64_t g, int k)
{
    const size_t c = 1 + (g * 31 + k) % 40;

    for (size_t i = 0; i < c; i++)
        val[i] = g;

    return c * sizeof(*val);
}

static void
set_write(struct hse_kvdb_txn *txn, int s, uint64_t g)
{
    uint64_t val[40];
    char key[32];

    if (hse_kvdb_txn_begin(kvdb, txn))
        atomic_fetch_add(&failures, 1);
    for (int k = 0; k < SETSZ; k++) {
        const size_t klen = sprintf(key, "set%d.%05d", s, k * 7919 % 100003);

        if (hse_kvs_put(kvs, 0, txn, key, klen, val, set_val(val, g, k)))
            atomic_fetch_add(&failures, 1);
    }
    if (hse_kvdb_txn_commit(kvdb, txn))
        atomic_fetch_add(&failures, 1);

    atomic_store(&committed[s], g);
}

static void *
writer(void *arg)
{
    const int s = (uintptr_t)arg;
    struct hse_kvdb_txn *txn = hse_kvdb_txn_alloc(kvdb);

    /* Not too fast, flushing c0 is slow if keys have thousands of versions. */
    for (uint64_t g = 2; !atomic_load(&stop); g++) {
        set_write(txn, s, g);
        usleep(1000);
    }

    hse_kvdb_txn_free(kvdb, txn);

    return NULL;
}

static void *
reader(void *arg)
{
    struct hse_kvs_multi_get_entry entryv[SETSZ];
    static thread_local char keyv[SETSZ][32];
    char *space = malloc(SETSZ * 320);

    for (uint32_t n = (uintptr_t)arg; !atomic_load(&stop); n++) {
        const int s = n % SETC;
        const uint64_t before = atomic_load(&committed[s]);
        uint64_t g = 0, val[40];

        media_set(n / SETC % 2);

        for (int k = 0; k < SETSZ; k++) {
            entryv[k].entry_key = keyv[k];
            entryv[k].entry_key_len = sprintf(keyv[k], "set%d.%05d", s, k * 7919 % 100003);
        }

        if (hse_kvs_multi_get(kvs, 0, NULL, entryv, SETSZ, space, SETSZ * 320))
            atomic_fetch_add(&failures, 1);
        atomic_fetch_add(&reads, 1);

        for (int k = 0; k < SETSZ; k++) {
            if (!entryv[k].entry_found || !entryv[k].entry_val) {
                atomic_fetch_add(&failures, 1);
                break;
            }

            if (k == 0)
                g = *(const uint64_t *)entryv[k].entry_val;

            /* All from one transaction, and at least as new as what was committed before */
            if (g < before || set_val(val, g, k) != entryv[k].entry_val_len ||
                memcmp(val, entryv[k].entry_val, entryv[k].entry_val_len))
            {
                atomic_fetch_add(&failures, 1);
                break;
            }
        }
    }

    free(space);

    return NULL;
}

MTF_DEFINE_UTEST_PREPOST(multi_get_test, snapshot, test_pre, test_post)
{
    struct hse_kvdb_txn *txn;
    pthread_t tidv[SETC + 4];
    int syncs = 0;
    hse_err_t err;

    kvdb_make(lcl_ti, NULL);
    kvdb_open(lcl_ti, true, NULL);

    atomic_store(&stop, 0);
    atomic_store(&failures, 0);
    atomic_store(&reads, 0);

    txn = hse_kvdb_txn_alloc(kvdb);
    ASSERT_NE(NULL, txn);
    for (int s = 0; s < SETC; s++)
        set_write(txn, s, 1);
    hse_kvdb_txn_free(kvdb, txn);

    for (uintptr_t i = 0; i < NELEM(tidv); i++)
        ASSERT_EQ(0, pthread_create(&tidv[i], NULL, i < SETC ? writer : reader, (void *)i));

    /* Keep the data moving from c0 to cn and through compactions. */
    for (const time_t end = time(NULL) + 10; time(NULL) < end; syncs++) {
        err = hse_kvdb_sync(kvdb, 0);
        ASSERT_EQ(0, hse_err_to_errno(err));
        err = hse_kvdb_compact(kvdb, HSE_KVDB_COMPACT_FULL);
        ASSERT_EQ(0, hse_err_to_errno(err));
        usleep(100000);
    }

    atomic_store(&stop, 1);
    for (int i = 0; i < NELEM(tidv); i++)
        pthread_join(tidv[i], NULL);

    ASSERT_EQ(0, atomic_load(&failures));
    ASSERT_GT(atomic_load(&committed[0]), 100);
    ASSERT_GT(atomic_load(&reads), 100);
    ASSERT_GT(syncs, 3);
    printf(
        "%lu writes, %lu multi-gets, %d syncs\n", (ulong)atomic_load(&committed[0]),
        (ulong)atomic_load(&reads), syncs);

    kvdb_done(lcl_ti);
}

MTF_END_UTEST_COLLECTION(multi_get_test)
