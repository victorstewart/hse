/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2026 The HSE authors
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <hse/experimental.h>
#include <hse/hse.h>

#include <hse/error/merr.h>
#include <hse/ikvdb/cn.h>
#include <hse/ikvdb/ikvdb.h>
#include <hse/ikvdb/kvs.h>
#include <hse/util/base.h>

#include <hse/test/fixtures/kvdb.h>
#include <hse/test/fixtures/kvs.h>
#include <hse/test/mtf/framework.h>

#include "cn/cn_tree_internal.h"
#include "cn/kvset.h"
#include "kvdb/kvdb_kvs.h"

/* Prefix deletes in kvsets, all the more in those that contain nothing else */

#define GROUPC  6
#define GROUPSZ 4
#define KEYC    (GROUPC * GROUPSZ)
#define PFXLEN  4
#define ALL     -1

static struct hse_kvdb *kvdb;
static struct hse_kvs *kvs;
static uint32_t valv[KEYC]; /* 0 if the key does not exist */
static uint32_t gen;
static unsigned int seed;

/* The changes get into kvsets by hse_kvdb_sync(), because there is no WAL. */
static const char *kvdb_paramv[] = { "durability.enabled=false" };
static const char *kvs_cparamv[] = { "prefix.length=4" };
/* This keeps every kvset. */
static const char *kvs_rparamv[] = { "cn_maint_disable=true" };
static int kvs_rparamc;

static int
setup(int rparamc)
{
    hse_err_t err;

    kvs_rparamc = rparamc;
    memset(valv, 0, sizeof(valv));
    seed = 1;

    err = fxt_kvdb_setup(mtf_kvdb_home, NELEM(kvdb_paramv), kvdb_paramv, 0, NULL, &kvdb);
    if (!err)
        err = fxt_kvs_setup(kvdb, "kvs", kvs_rparamc, kvs_rparamv, 1, kvs_cparamv, &kvs);

    return hse_err_to_errno(err);
}

static int
test_pre(struct mtf_test_info *info)
{
    return setup(NELEM(kvs_rparamv));
}

static int
compact_pre(struct mtf_test_info *info)
{
    return setup(0);
}

static int
test_post(struct mtf_test_info *info)
{
    return hse_err_to_errno(fxt_kvdb_teardown(mtf_kvdb_home, kvdb));
}

static hse_err_t
reopen(void)
{
    hse_err_t err;

    err = hse_kvdb_close(kvdb);
    if (!err)
        err = hse_kvdb_open(mtf_kvdb_home, NELEM(kvdb_paramv), kvdb_paramv, &kvdb);
    if (!err)
        err = hse_kvdb_kvs_open(kvdb, "kvs", kvs_rparamc, kvs_rparamv, &kvs);

    return err;
}

/* The gaps between the groups serve to seek to groups that do not exist. */
static size_t
key_make(char *key, int i)
{
    return sprintf(key, "%04d.%04d", 2 * (i / GROUPSZ) + 1, i % GROUPSZ);
}

static hse_err_t
put(int i)
{
    char key[32];

    valv[i] = ++gen;

    return hse_kvs_put(kvs, 0, NULL, key, key_make(key, i), &gen, sizeof(gen));
}

static hse_err_t
prefix_del(int group)
{
    char key[32];

    key_make(key, group * GROUPSZ);
    memset(valv + group * GROUPSZ, 0, GROUPSZ * sizeof(*valv));

    return hse_kvs_prefix_delete(kvs, 0, NULL, key, PFXLEN);
}

/* Returns the number of kvsets that contain nothing but prefix deletes. */
static int
kvsets_without_keys(void)
{
    struct cn_tree *tree = cn_get_tree(kvs_cn(((struct kvdb_kvs *)kvs)->kk_ikvs));
    struct cn_tree_node *node;
    void *lock;
    int c = 0;

    rmlock_rlock(&tree->ct_lock, &lock);
    cn_tree_foreach_node(node, tree) {
        struct kvset_list_entry *le;

        list_for_each_entry(le, &node->tn_kvset_list, le_link)
            c += kvset_get_num_kblocks(le->le_kvset) == 0;
    }
    rmlock_runlock(lock);

    return c;
}

/* Read what is left of the cursor.  The next key should be i, or one that follows. */
static bool
read_check(struct hse_kvs_cursor *cursor, int i, int first, int last, int step)
{
    while (1) {
        const void *key, *val;
        size_t klen, vlen;
        char expect[32];
        hse_err_t err;
        bool eof;

        while (i >= first && i <= last && !valv[i])
            i += step;

        err = hse_kvs_cursor_read(cursor, 0, &key, &klen, &val, &vlen, &eof);
        if (err)
            return false;

        if (i < first || i > last)
            return eof;

        if (eof || klen != key_make(expect, i) || memcmp(key, expect, klen) ||
            vlen != sizeof(*valv) || memcmp(val, valv + i, vlen))
            return false;

        i += step;
    }
}

static bool
scan_check(int group, bool reverse)
{
    const int first = group == ALL ? 0 : group * GROUPSZ;
    const int last = group == ALL ? KEYC - 1 : first + GROUPSZ - 1;
    const int step = reverse ? -1 : 1;
    struct hse_kvs_cursor *cursor;
    char key[32];
    hse_err_t err;
    bool ok;

    key_make(key, first);
    err = hse_kvs_cursor_create(
        kvs, reverse ? HSE_CURSOR_CREATE_REV : 0, NULL, group == ALL ? NULL : key,
        group == ALL ? 0 : PFXLEN, &cursor);
    if (err)
        return false;

    ok = read_check(cursor, reverse ? last : first, first, last, step);

    /* Seek to each key, and to where there is none. */
    for (int i = first; ok && i <= last; i++) {
        size_t klen = key_make(key, i);

        err = hse_kvs_cursor_seek(cursor, 0, key, klen, NULL, NULL);
        ok = !err && read_check(cursor, i, first, last, step);
    }

    for (int i = 0; ok && group == ALL && i <= GROUPC; i++) {
        sprintf(key, "%04d", 2 * i);
        err = hse_kvs_cursor_seek(cursor, 0, key, PFXLEN, NULL, NULL);
        ok = !err && read_check(cursor, reverse ? i * GROUPSZ - 1 : i * GROUPSZ, first, last, step);
    }

    err = hse_kvs_cursor_destroy(cursor);

    return ok && !err;
}

/* Returns the number of wrong results. */
static int
state_check(void)
{
    int bad = 0;

    for (int group = ALL; group < GROUPC; group++)
        bad += !scan_check(group, false) + !scan_check(group, true);

    for (int i = 0; i < KEYC; i++) {
        uint32_t val = 0;
        char key[32];
        bool found;
        size_t len;
        hse_err_t err;

        err = hse_kvs_get(kvs, 0, NULL, key, key_make(key, i), &found, &val, sizeof(val), &len);
        bad += err || found != (valv[i] != 0) || (found && val != valv[i]);
    }

    for (int group = 0; group < GROUPC; group++) {
        char key[32], kbuf[HSE_KVS_KEY_LEN_MAX], vbuf[16];
        enum hse_kvs_pfx_probe_cnt cnt, expect;
        size_t klen, vlen;
        hse_err_t err;
        int c = 0;

        for (int i = 0; i < GROUPSZ; i++)
            c += valv[group * GROUPSZ + i] != 0;
        expect = c == 0 ? HSE_KVS_PFX_FOUND_ZERO
            : c == 1    ? HSE_KVS_PFX_FOUND_ONE
                        : HSE_KVS_PFX_FOUND_MUL;

        key_make(key, group * GROUPSZ);
        err = hse_kvs_prefix_probe(
            kvs, 0, NULL, key, PFXLEN, &cnt, kbuf, sizeof(kbuf), &klen, vbuf, sizeof(vbuf), &vlen);
        bad += err || cnt != expect;
    }

    return bad;
}

MTF_BEGIN_UTEST_COLLECTION(prefix_delete_test)

MTF_DEFINE_UTEST_PREPOST(prefix_delete_test, nothing_else, test_pre, test_post)
{
    /* The very first kvset contains just prefix deletes. */
    for (int group = 1; group < GROUPC; group += 2)
        ASSERT_EQ(0, prefix_del(group));
    ASSERT_EQ(0, hse_kvdb_sync(kvdb, 0));
    ASSERT_EQ(1, kvsets_without_keys());
    ASSERT_EQ(0, state_check());
    ASSERT_EQ(0, reopen());
    ASSERT_EQ(1, kvsets_without_keys());
    ASSERT_EQ(0, state_check());

    for (int i = 0; i < KEYC; i++)
        ASSERT_EQ(0, put(i));
    ASSERT_EQ(0, state_check());
    ASSERT_EQ(0, hse_kvdb_sync(kvdb, 0));
    ASSERT_EQ(0, state_check());

    /* Now one in between and one at the top, starting with the first and with the last group */
    for (int i = 0; i < 2; i++) {
        ASSERT_EQ(0, prefix_del(i ? GROUPC - 1 : 0));
        ASSERT_EQ(0, prefix_del(2 + i));
        ASSERT_EQ(0, hse_kvdb_sync(kvdb, 0));
        ASSERT_EQ(i + 2, kvsets_without_keys());
        ASSERT_EQ(0, state_check());
        ASSERT_EQ(0, reopen());
        ASSERT_EQ(0, state_check());
    }
}

MTF_DEFINE_UTEST_PREPOST(prefix_delete_test, random_changes, test_pre, test_post)
{
    int emptyc = 0;

    for (int i = 0; i < 120; i++) {
        const int what = rand_r(&seed) % 4;

        if (what != 0) {
            for (int j = rand_r(&seed) % 3; j >= 0; j--)
                ASSERT_EQ(0, prefix_del(rand_r(&seed) % GROUPC));
        }
        if (what != 1) {
            for (int j = rand_r(&seed) % 10; j > 0; j--)
                ASSERT_EQ(0, put(rand_r(&seed) % KEYC));
        }

        if (rand_r(&seed) % 2)
            ASSERT_EQ(0, state_check());
        if (rand_r(&seed) % 3)
            ASSERT_EQ(0, hse_kvdb_sync(kvdb, 0));
        ASSERT_EQ(0, state_check());

        emptyc += kvsets_without_keys() > 0;

        if (rand_r(&seed) % 10 == 0) {
            ASSERT_EQ(0, reopen());
            ASSERT_EQ(0, state_check());
        }
    }

    log_info("%d of 120 states with kvsets that have no keys", emptyc);
    ASSERT_GT(emptyc, 20);
}

/* Compactions merge such kvsets with each other, and with older ones. */
MTF_DEFINE_UTEST_PREPOST(prefix_delete_test, compaction, compact_pre, test_post)
{
    for (int i = 0; i < 4; i++) {
        struct hse_kvdb_compact_status status;

        for (int j = 0; j < 12; j++) {
            if (j % 3 == 0)
                ASSERT_EQ(0, put(rand_r(&seed) % KEYC));
            ASSERT_EQ(0, prefix_del(rand_r(&seed) % GROUPC));
            if (i % 2 == 0 && j > 6)
                ASSERT_EQ(0, prefix_del(rand_r(&seed) % GROUPC));
            ASSERT_EQ(0, hse_kvdb_sync(kvdb, 0));
        }
        ASSERT_EQ(0, state_check());

        ASSERT_EQ(0, hse_kvdb_compact(kvdb, HSE_KVDB_COMPACT_FULL));
        for (int j = 0; j < 100; j++) {
            ASSERT_EQ(0, state_check());
            ASSERT_EQ(0, hse_kvdb_compact_status_get(kvdb, &status));
            if (j > 10 && !status.kvcs_active)
                break;
            usleep(10000);
        }
        ASSERT_EQ(0, hse_kvdb_compact(kvdb, HSE_KVDB_COMPACT_CANCEL));

        ASSERT_EQ(0, reopen());
        ASSERT_EQ(0, state_check());
    }
}

MTF_END_UTEST_COLLECTION(prefix_delete_test)
