/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2026 The HSE authors
 */

#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <hse/experimental.h>
#include <hse/hse.h>

#include <hse/mpool/limits.h>
#include <hse/util/base.h>
#include <hse/util/page.h>

#include <hse/test/fixtures/kvdb.h>
#include <hse/test/fixtures/kvs.h>
#include <hse/test/mtf/framework.h>

#include <hse/ikvdb/cn.h>
#include <hse/ikvdb/kvs.h>

#include "cn/cn_tree_internal.h"
#include "cn/kvset_internal.h"
#include "cn/omf.h"
#include "kvdb/kvdb_kvs.h"
#include "mpool/lib/mblock_file.h"

enum row { GOOD, SMALL, COMPRESSED, LARGE, TABLE, LAST, ROWS };
enum damage { VALUES, KEY_PAGE, FOOTER };

static const size_t lens[ROWS] = { 4096, 600, 65536, 600000, 4096, 4096 };
static const char *dbparams[] = { "durability.enabled=false", "csched_full_compact=true" };
static const char *nomaint[] = { "cn_maint_disable=true" };
static unsigned char values[ROWS][600000], buf[HSE_KVS_VALUE_LEN_MAX];
static struct hse_kvdb *db;
static struct hse_kvs *kvs;

static hse_err_t
put(unsigned char key)
{
    unsigned int flags = key == COMPRESSED ? HSE_KVS_PUT_VCOMP_ON : HSE_KVS_PUT_VCOMP_OFF;

    return hse_kvs_put(kvs, flags, NULL, &key, 1, values[key], lens[key]);
}

static int
setup(struct mtf_test_info *info)
{
    const char *cp[] = { "storage.capacity.file.count=1" };
    hse_err_t err;

    err = fxt_kvdb_setup(mtf_kvdb_home, NELEM(dbparams), dbparams, NELEM(cp), cp, &db);
    if (!err)
        err = fxt_kvs_setup(db, "test", NELEM(nomaint), nomaint, 0, NULL, &kvs);

    /* Keep older versions under each key. Each latest value has a vblock of its
     * own, so a bad page cannot also damage its neighbor. No WAL or compactions.
     */
    for (int i = 0; i < 3 && !err; ++i) {
        for (unsigned char k = 0; k < ROWS && !err; ++k)
            err = hse_kvs_put(kvs, 0, NULL, &k, 1, "old", 3);
        if (!err)
            err = hse_kvdb_sync(db, 0);
    }

    for (unsigned char k = 0; k < ROWS && !err; ++k) {
        uint32_t x = 314159 + k;

        for (size_t i = 0; i < lens[k]; ++i) {
            x = x * 1664525u + 1013904223u;
            values[k][i] = x >> 24;
        }
        /* Leave a recognizable literal prefix in the compressed bytes. */
        if (k == COMPRESSED)
            memset(values[k] + 512, 0, lens[k] - 512);
        err = put(k);
        if (!err)
            err = hse_kvdb_sync(db, 0);
    }
    if (!err)
        err = hse_kvdb_close(db);
    if (!err)
        db = NULL;

    return hse_err_to_errno(err);
}

static int
teardown(struct mtf_test_info *info)
{
    return hse_err_to_errno(fxt_kvdb_teardown(mtf_kvdb_home, db));
}

static bool
flip(int fd, off_t off)
{
    unsigned char b;

    if (pread(fd, &b, 1, off) != 1)
        return false;
    b ^= 1;
    return pwrite(fd, &b, 1, off) == 1;
}

/* The fixture allocates at most three mblocks per sync in one fresh data
 * file, in slot order. Visit only their first pages, never scan sparse holes.
 */
static bool
damage_file(int fd, enum damage which)
{
    unsigned char page[PAGE_SIZE], tail[PAGE_SIZE];
    const struct kblock_hdr_omf *hdr = (void *)page;
    unsigned int hits[ROWS] = { 0 };

    for (int i = 0; i < 3 * (3 + ROWS); ++i) {
        off_t off = i * MPOOL_MBLOCK_SIZE_DEFAULT;

        if (pread(fd, page, sizeof(page), off) != sizeof(page))
            return false;
        if (which == KEY_PAGE) {
            uint32_t koff = omf_kbh_min_koff(hdr);

            if (omf_kbh_magic(hdr) != KBLOCK_HDR_MAGIC || omf_kbh_entries(hdr) != 1)
                continue;
            if (koff >= PAGE_SIZE)
                return false;
            if (page[koff] == SMALL)
                return flip(fd, off + omf_kbh_wbt_doff_pg(hdr) * PAGE_SIZE + 32);
            continue;
        }
        for (int k = SMALL; k <= TABLE; ++k) {
            off_t at = off;

            if (which == FOOTER && k != SMALL)
                continue;
            if (!memmem(page, PAGE_SIZE, values[k], 32))
                continue;
            if (k == COMPRESSED || k == TABLE || which == FOOTER) {
                /* These values must fit in one page on disk. This also proves
                 * the compressed case really did compress.
                 */
                if (pread(fd, tail, PAGE_SIZE, off + PAGE_SIZE) != PAGE_SIZE ||
                    omf_vbf_magic((void *)tail) != VBLOCK_FOOTER_MAGIC)
                    return false;
                if (which == FOOTER)
                    return flip(fd, off + PAGE_SIZE + 32);
            }
            if (k == TABLE)
                at += 2 * PAGE_SIZE; /* first checksum, after value and footer */
            if (k == LARGE)
                at += 512 * 1024; /* beyond the 256 KiB merge read-ahead */
            if (!flip(fd, at))
                return false;
            ++hits[k];
        }
    }

    return hits[SMALL] == 1 && hits[COMPRESSED] == 1 && hits[LARGE] == 1 && hits[TABLE] == 1;
}

static bool
damage_closed_db(enum damage which)
{
    char path[PATH_MAX + 32];
    glob_t files = { 0 };
    bool ok = false;

    snprintf(path, sizeof(path), "%s/capacity/mblock-data-*", mtf_kvdb_home);
    if (!glob(path, 0, NULL, &files) && files.gl_pathc == 1) {
        int fd = open(files.gl_pathv[0], O_RDWR | O_CLOEXEC);

        if (fd >= 0) {
            ok = damage_file(fd, which) && !fdatasync(fd);
            close(fd);
        }
    }
    globfree(&files);
    return ok;
}

static hse_err_t
reopen(bool maintain)
{
    hse_err_t err = db ? hse_kvdb_close(db) : 0;

    if (!err) {
        db = NULL;
        err = hse_kvdb_open(mtf_kvdb_home, NELEM(dbparams), dbparams, &db);
    }
    return err ?: hse_kvdb_kvs_open(db, "test", maintain ? 0 : NELEM(nomaint), nomaint, &kvs);
}

static bool
matches(int k, bool found, const void *data, size_t len)
{
    return found && data && len == lens[k] && !memcmp(values[k], data, len);
}

static void
verify(struct mtf_test_info *lcl_ti, unsigned int bad)
{
    struct hse_kvs_multi_get_entry entries[ROWS] = { 0 };
    unsigned char keys[ROWS];
    hse_err_t err;

    for (unsigned char k = 0; k < ROWS; ++k) {
        const int expected = bad & (1u << k) ? EBADMSG : 0;
        struct hse_kvs_cursor *cur;
        const void *key, *val;
        bool found, eof;
        size_t klen, len;

        err = hse_kvs_get(kvs, 0, NULL, &k, 1, &found, buf, sizeof(buf), &len);
        ASSERT_EQ(expected, hse_err_to_errno(err));
        if (!err)
            ASSERT_TRUE(matches(k, found, buf, len));

        /* Restart beyond every damaged row, even if its iterator failed. */
        err = hse_kvs_cursor_create(kvs, 0, NULL, &k, 1, &cur);
        if (!err) {
            err = hse_kvs_cursor_read(cur, 0, &key, &klen, &val, &len, &eof);
            if (!err) {
                ASSERT_FALSE(eof);
                ASSERT_EQ(1, klen);
                ASSERT_EQ(k, *(const unsigned char *)key);
                ASSERT_TRUE(matches(k, true, val, len));
            }
            hse_kvs_cursor_destroy(cur);
        }
        ASSERT_EQ(expected, hse_err_to_errno(err));

        keys[k] = k;
        entries[k].entry_key = keys + k;
        entries[k].entry_key_len = 1;
    }
    err = hse_kvs_multi_get(kvs, 0, NULL, entries, ROWS, buf, sizeof(buf));
    ASSERT_EQ(bad ? EBADMSG : 0, hse_err_to_errno(err));
    for (int k = 0; k < ROWS; ++k) {
        struct hse_kvs_multi_get_entry *e = entries + k;

        ASSERT_EQ(bad & (1u << k) ? EBADMSG : 0, hse_err_to_errno(e->entry_err));
        if (!e->entry_err)
            ASSERT_TRUE(matches(k, e->entry_found, e->entry_val, e->entry_val_len));
    }
}

static void
compact(struct mtf_test_info *lcl_ti, bool damaged_keys)
{
    struct hse_kvdb_compact_status status;

    ASSERT_EQ(0, hse_err_to_errno(reopen(true)));
    ASSERT_EQ(0, hse_err_to_errno(hse_kvdb_compact(db, HSE_KVDB_COMPACT_FULL)));
    for (int i = 0; i < 100; ++i) {
        usleep(100000);
        ASSERT_EQ(0, hse_err_to_errno(hse_kvdb_compact_status_get(db, &status)));
        if (!status.kvcs_active)
            break;
    }
    if (damaged_keys && status.kvcs_active)
        ASSERT_EQ(0, hse_err_to_errno(hse_kvdb_compact(db, HSE_KVDB_COMPACT_CANCEL)));
    else
        ASSERT_FALSE(status.kvcs_active);
    ASSERT_EQ(0, hse_err_to_errno(reopen(false)));
}

MTF_BEGIN_UTEST_COLLECTION(damage_test)

MTF_DEFINE_UTEST_PREPOST(damage_test, values_and_table, setup, teardown)
{
    const unsigned int bad = (1u << SMALL) | (1u << COMPRESSED) | (1u << LARGE);
    struct hse_kvdb_damage_info counts;

    ASSERT_TRUE(damage_closed_db(VALUES));
    ASSERT_EQ(0, hse_err_to_errno(reopen(false)));
    verify(lcl_ti, bad);
    ASSERT_EQ(0, hse_err_to_errno(hse_kvdb_damage_get(db, &counts)));
    ASSERT_EQ(3, counts.checksum);
    ASSERT_EQ(1, counts.table);

    compact(lcl_ti, false);
    verify(lcl_ti, bad);
    ASSERT_EQ(0, hse_err_to_errno(hse_kvdb_damage_get(db, &counts)));
    ASSERT_GT(counts.lost, 0);

    for (unsigned char k = SMALL; k <= LARGE; ++k)
        ASSERT_EQ(0, hse_err_to_errno(put(k)));
    ASSERT_EQ(0, hse_err_to_errno(hse_kvdb_sync(db, 0)));
    verify(lcl_ti, 0);
}

MTF_DEFINE_UTEST_PREPOST(damage_test, key_page, setup, teardown)
{
    ASSERT_TRUE(damage_closed_db(KEY_PAGE));
    ASSERT_EQ(0, hse_err_to_errno(reopen(false)));
    verify(lcl_ti, 1u << SMALL);
    compact(lcl_ti, true);
    verify(lcl_ti, 1u << SMALL);
}

/* Use the live tree to identify a leaf. Obsolete blocks can still be present
 * in the file after the first compaction.
 */
MTF_DEFINE_UTEST_PREPOST(damage_test, leaf_key_page, setup, teardown)
{
    const char *params[] = {
        "durability.enabled=false", "csched_full_compact=true",
        "csched_rspill_params=536871169", "csched_leaf_len_params=520",
    };
    struct cn_tree *tree;
    struct cn_tree_node *tn;
    struct hse_kvdb_damage_info counts;
    char path[PATH_MAX + 32];
    glob_t files = { 0 };
    off_t off = -1;
    void *lock;
    int fd;
    bool paused = false;

    compact(lcl_ti, false);
    tree = cn_get_tree(kvs_cn(((struct kvdb_kvs *)kvs)->kk_ikvs));
    rmlock_rlock(&tree->ct_lock, &lock);
    cn_tree_foreach_leaf(tn, tree) {
        struct kvset_list_entry *le;

        list_for_each_entry(le, &tn->tn_kvset_list, le_link) {
            if (le->le_kvset->ks_st.kst_kblks) {
                const struct kvset_kblk *kb = &le->le_kvset->ks_kblks[0];

                off = (kb->kb_kblk_desc.mbid & MBID_BLOCK_MASK) * MPOOL_MBLOCK_SIZE_DEFAULT;
                off += kb->kb_wbt_desc.wbd_first_page * PAGE_SIZE;
                break;
            }
        }
        if (off >= 0)
            break;
    }
    rmlock_runlock(lock);
    ASSERT_GE(off, 0);
    ASSERT_EQ(0, hse_kvdb_close(db));
    db = NULL;
    snprintf(path, sizeof(path), "%s/capacity/mblock-data-*", mtf_kvdb_home);
    ASSERT_EQ(0, glob(path, 0, NULL, &files));
    ASSERT_EQ(1, files.gl_pathc);
    fd = open(files.gl_pathv[0], O_RDWR | O_CLOEXEC);
    globfree(&files);
    ASSERT_GE(fd, 0);
    ASSERT_TRUE(flip(fd, off + 32));
    ASSERT_EQ(0, fdatasync(fd));
    ASSERT_EQ(0, close(fd));

    ASSERT_EQ(0, hse_kvdb_open(mtf_kvdb_home, NELEM(params), params, &db));
    ASSERT_EQ(0, hse_kvdb_kvs_open(db, "test", 0, NULL, &kvs));
    tree = cn_get_tree(kvs_cn(((struct kvdb_kvs *)kvs)->kk_ikvs));
    ASSERT_EQ(0, hse_kvs_put(kvs, 0, NULL, "a", 1, "new", 3));
    ASSERT_EQ(0, hse_kvdb_sync(db, 0));
    ASSERT_EQ(0, hse_kvdb_compact(db, HSE_KVDB_COMPACT_FULL));
    for (int i = 0; i < 2000 && !paused; ++i) {
        rmlock_rlock(&tree->ct_lock, &lock);
        cn_tree_foreach_leaf(tn, tree)
            paused |= tn->tn_damage_until_ns != 0;
        rmlock_runlock(lock);
        if (!paused)
            usleep(10000);
    }
    ASSERT_TRUE(paused);
    ASSERT_EQ(0, hse_kvs_put(kvs, 0, NULL, "b", 1, "later", 5));
    ASSERT_EQ(0, hse_kvdb_sync(db, 0));
    for (unsigned char k = 0; k < ROWS; k++) {
        bool found;
        size_t len;
        hse_err_t err = hse_kvs_get(kvs, 0, NULL, &k, 1, &found, buf, sizeof(buf), &len);

        if (err)
            ASSERT_EQ(EBADMSG, hse_err_to_errno(err));
        else
            ASSERT_TRUE(matches(k, found, buf, len));
    }
    ASSERT_EQ(0, hse_kvdb_damage_get(db, &counts));
    ASSERT_GT(counts.checksum, 0);
}

MTF_DEFINE_UTEST_PREPOST(damage_test, footer, setup, teardown)
{
    /* The vblock descriptor must be read before the KVS can serve requests. */
    ASSERT_TRUE(damage_closed_db(FOOTER));
    ASSERT_EQ(EBADMSG, hse_err_to_errno(reopen(false)));
}

MTF_END_UTEST_COLLECTION(damage_test)
