/* SPDX-License-Identifier: Apache-2.0 OR MIT */

#include <string.h>

#include <hse/hse.h>

#include <hse/util/base.h>

#include <hse/test/fixtures/kvdb.h>
#include <hse/test/fixtures/kvs.h>
#include <hse/test/mtf/framework.h>

struct hse_kvdb *kvdb_handle = NULL;
struct hse_kvs *kvs_handle = NULL;
const char *kvs_name = "kvs";

#define FILTER      "key"
#define FILTER_LEN  (sizeof(FILTER) - 1)
#define PFX         FILTER
#define PFX_LEN     FILTER_LEN
#define NUM_ENTRIES 5
#define KEY_FMT     (PFX "%d")
#define VALUE_FMT   "value%d"

int
test_collection_setup(struct mtf_test_info *lcl_ti)
{
    /* Without a WAL, hse_kvdb_sync() ingests c0. */
    const char *rparamv[] = { "durability.enabled=false" };
    hse_err_t err;

    err = fxt_kvdb_setup(mtf_kvdb_home, NELEM(rparamv), rparamv, 0, NULL, &kvdb_handle);

    return hse_err_to_errno(err);
}

int
test_collection_teardown(struct mtf_test_info *lcl_ti)
{
    hse_err_t err;

    err = fxt_kvdb_teardown(mtf_kvdb_home, kvdb_handle);

    return hse_err_to_errno(err);
}

MTF_BEGIN_UTEST_COLLECTION_PREPOST(
    cursor_reuse_test,
    test_collection_setup,
    test_collection_teardown);

int
kvs_setup(struct mtf_test_info *lcl_ti)
{
    hse_err_t err;

    err = fxt_kvs_setup(kvdb_handle, kvs_name, 0, NULL, 0, NULL, &kvs_handle);

    return hse_err_to_errno(err);
}

int
transactional_kvs_setup(struct mtf_test_info *lcl_ti)
{
    hse_err_t err;
    const char *rparamv[] = { "transactions.enabled=true" };

    err = fxt_kvs_setup(kvdb_handle, kvs_name, NELEM(rparamv), rparamv, 0, NULL, &kvs_handle);

    return hse_err_to_errno(err);
}

int
kvs_setup_with_data(struct mtf_test_info *lcl_ti)
{
    hse_err_t err;
    char key_buf[8], val_buf[8];

    err = fxt_kvs_setup(kvdb_handle, kvs_name, 0, NULL, 0, NULL, &kvs_handle);
    ASSERT_EQ_RET(0, hse_err_to_errno(err), hse_err_to_errno(err));

    for (int i = 0; i < NUM_ENTRIES; i++) {
        int key_len;
        int val_len;

        key_len = snprintf(key_buf, sizeof(key_buf), KEY_FMT, i);
        ASSERT_LT_RET(key_len, sizeof(key_buf) - 1, ENAMETOOLONG);
        ASSERT_GT_RET(key_len, 0, EBADMSG);

        val_len = snprintf(val_buf, sizeof(val_buf), VALUE_FMT, i);
        ASSERT_LT_RET(val_len, sizeof(val_buf) - 1, ENAMETOOLONG);
        ASSERT_GT_RET(val_len, 0, EBADMSG);

        err = hse_kvs_put(kvs_handle, 0, NULL, key_buf, key_len, val_buf, val_len);
        ASSERT_EQ_RET(0, hse_err_to_errno(err), hse_err_to_errno(err));
    }

    return hse_err_to_errno(err);
}

int
transactional_kvs_setup_with_data(struct mtf_test_info *lcl_ti)
{
    hse_err_t err;
    char key_buf[8], val_buf[8];
    const char *rparamv[] = { "transactions.enabled=true" };
    struct hse_kvdb_txn *txn;

    err = fxt_kvs_setup(kvdb_handle, kvs_name, NELEM(rparamv), rparamv, 0, NULL, &kvs_handle);
    ASSERT_EQ_RET(0, hse_err_to_errno(err), hse_err_to_errno(err));

    txn = hse_kvdb_txn_alloc(kvdb_handle);
    ASSERT_NE_RET(NULL, txn, EINVAL);

    err = hse_kvdb_txn_begin(kvdb_handle, txn);
    ASSERT_EQ_RET(0, hse_err_to_errno(err), hse_err_to_errno(err));

    for (int i = 0; i < NUM_ENTRIES; i++) {
        int key_len;
        int val_len;

        key_len = snprintf(key_buf, sizeof(key_buf), KEY_FMT, i);
        ASSERT_LT_RET(key_len, sizeof(key_buf) - 1, ENAMETOOLONG);
        ASSERT_GT_RET(key_len, 0, EBADMSG);

        val_len = snprintf(val_buf, sizeof(val_buf), VALUE_FMT, i);
        ASSERT_LT_RET(val_len, sizeof(val_buf) - 1, ENAMETOOLONG);
        ASSERT_GT_RET(val_len, 0, EBADMSG);

        err = hse_kvs_put(kvs_handle, 0, txn, key_buf, key_len, val_buf, val_len);
        ASSERT_EQ_RET(0, hse_err_to_errno(err), hse_err_to_errno(err));
    }

    err = hse_kvdb_txn_commit(kvdb_handle, txn);
    ASSERT_EQ_RET(0, hse_err_to_errno(err), hse_err_to_errno(err));

    return hse_err_to_errno(err);
}

int
kvs_teardown(struct mtf_test_info *lcl_ti)
{
    hse_err_t err;

    err = fxt_kvs_teardown(kvdb_handle, kvs_name, kvs_handle);

    return hse_err_to_errno(err);
}

/* Each test frees a cursor and creates another one, which reuses the first
 * from the cursor cache. The new cursor must see only what it asked for.
 */

static int
count_keys(struct hse_kvs *kvs, struct hse_kvdb_txn *txn, const char *filter, char *first)
{
    struct hse_kvs_cursor *cursor;
    const void *key, *val;
    size_t key_len, val_len;
    bool eof = false;
    int count = 0;
    hse_err_t err;

    err = hse_kvs_cursor_create(kvs, 0, txn, filter, filter ? strlen(filter) : 0, &cursor);
    if (err)
        return -1;

    while (!err) {
        err = hse_kvs_cursor_read(cursor, 0, &key, &key_len, &val, &val_len, &eof);
        if (err || eof)
            break;
        if (count++ == 0 && first)
            *first = *(const char *)key;
    }

    if (hse_kvs_cursor_destroy(cursor) || err)
        return -1;

    return count;
}

/* A cursor of an open transaction, then an unbound one: the second must not
 * return the transaction's uncommitted put.
 */
static void
unbound_after_txn(struct mtf_test_info *lcl_ti, bool in_lc)
{
    struct hse_kvdb_txn *writer, *txn;
    hse_err_t err;
    size_t val_len;
    bool found;
    char buf[8];

    writer = hse_kvdb_txn_alloc(kvdb_handle);
    txn = hse_kvdb_txn_alloc(kvdb_handle);
    ASSERT_NE(NULL, writer);
    ASSERT_NE(NULL, txn);

    err = hse_kvdb_txn_begin(kvdb_handle, writer);
    ASSERT_EQ(0, hse_err_to_errno(err));
    for (int i = 0; i < NUM_ENTRIES; i++) {
        snprintf(buf, sizeof(buf), KEY_FMT, i);
        err = hse_kvs_delete(kvs_handle, 0, writer, buf, strlen(buf));
        ASSERT_EQ(0, hse_err_to_errno(err));
    }
    err = hse_kvdb_txn_commit(kvdb_handle, writer);
    ASSERT_EQ(0, hse_err_to_errno(err));

    err = hse_kvdb_txn_begin(kvdb_handle, txn);
    ASSERT_EQ(0, hse_err_to_errno(err));
    err = hse_kvs_put(kvs_handle, 0, txn, "key2", 4, "dirty", 5);
    ASSERT_EQ(0, hse_err_to_errno(err));

    if (in_lc) {
        /* Ingest c0. The open transaction's put moves to lc. */
        err = hse_kvdb_sync(kvdb_handle, 0);
        ASSERT_EQ(0, hse_err_to_errno(err));
    }

    ASSERT_EQ(1, count_keys(kvs_handle, txn, NULL, NULL));

    err = hse_kvs_get(kvs_handle, 0, NULL, "key2", 4, &found, buf, sizeof(buf), &val_len);
    ASSERT_EQ(0, hse_err_to_errno(err));
    ASSERT_FALSE(found);
    ASSERT_EQ(0, count_keys(kvs_handle, NULL, NULL, NULL));

    err = hse_kvdb_txn_abort(kvdb_handle, txn);
    ASSERT_EQ(0, hse_err_to_errno(err));
    ASSERT_EQ(0, count_keys(kvs_handle, NULL, NULL, NULL));

    hse_kvdb_txn_free(kvdb_handle, txn);
    hse_kvdb_txn_free(kvdb_handle, writer);
}

MTF_DEFINE_UTEST_PREPOST(
    cursor_reuse_test,
    reuse_unbound_after_txn_c0,
    transactional_kvs_setup_with_data,
    kvs_teardown)
{
    unbound_after_txn(lcl_ti, false);
}

MTF_DEFINE_UTEST_PREPOST(
    cursor_reuse_test,
    reuse_unbound_after_txn_lc,
    transactional_kvs_setup_with_data,
    kvs_teardown)
{
    unbound_after_txn(lcl_ti, true);
}

/* A cursor of one transaction, then a cursor of the next: the second must see
 * its own transaction's uncommitted put once that put is in lc.
 */
MTF_DEFINE_UTEST_PREPOST(
    cursor_reuse_test,
    reuse_txn_after_unbound_lc,
    transactional_kvs_setup_with_data,
    kvs_teardown)
{
    struct hse_kvdb_txn *txn;
    hse_err_t err;

    txn = hse_kvdb_txn_alloc(kvdb_handle);
    ASSERT_NE(NULL, txn);
    err = hse_kvdb_txn_begin(kvdb_handle, txn);
    ASSERT_EQ(0, hse_err_to_errno(err));
    err = hse_kvs_put(kvs_handle, 0, txn, "key9", 4, "mine", 4);
    ASSERT_EQ(0, hse_err_to_errno(err));
    err = hse_kvdb_sync(kvdb_handle, 0);
    ASSERT_EQ(0, hse_err_to_errno(err));

    ASSERT_EQ(NUM_ENTRIES, count_keys(kvs_handle, NULL, NULL, NULL));
    ASSERT_EQ(NUM_ENTRIES + 1, count_keys(kvs_handle, txn, NULL, NULL));

    err = hse_kvdb_txn_abort(kvdb_handle, txn);
    ASSERT_EQ(0, hse_err_to_errno(err));
    hse_kvdb_txn_free(kvdb_handle, txn);
}

MTF_DEFINE_UTEST_PREPOST(cursor_reuse_test, reuse_across_kvs, kvs_setup, kvs_teardown)
{
    static const char * const names[] = { "other0", "other1" };
    struct hse_kvs *others[NELEM(names)];
    hse_err_t err;
    char first;

    err = hse_kvs_put(kvs_handle, 0, NULL, "a", 1, "a", 1);
    ASSERT_EQ(0, hse_err_to_errno(err));
    for (int i = 0; i < NELEM(names); i++) {
        err = fxt_kvs_setup(kvdb_handle, names[i], 0, NULL, 0, NULL, &others[i]);
        ASSERT_EQ(0, hse_err_to_errno(err));
        err = hse_kvs_put(others[i], 0, NULL, i ? "c" : "b", 1, "v", 1);
        ASSERT_EQ(0, hse_err_to_errno(err));
    }

    for (int i = 0; i < NELEM(names); i++) {
        ASSERT_EQ(1, count_keys(kvs_handle, NULL, NULL, &first));
        ASSERT_EQ('a', first);
        ASSERT_EQ(1, count_keys(others[i], NULL, NULL, &first));
        ASSERT_EQ('b' + i, first);
    }

    for (int i = 0; i < NELEM(names); i++) {
        err = fxt_kvs_teardown(kvdb_handle, names[i], others[i]);
        ASSERT_EQ(0, hse_err_to_errno(err));
    }
}

MTF_DEFINE_UTEST_PREPOST(
    cursor_reuse_test,
    reuse_unfiltered_after_filter,
    kvs_setup_with_data,
    kvs_teardown)
{
    ASSERT_EQ(1, count_keys(kvs_handle, NULL, "key2", NULL));
    ASSERT_EQ(NUM_ENTRIES, count_keys(kvs_handle, NULL, NULL, NULL));
    ASSERT_EQ(1, count_keys(kvs_handle, NULL, "key2", NULL));
}

MTF_END_UTEST_COLLECTION(cursor_reuse_test)
