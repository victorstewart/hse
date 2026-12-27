/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2026 The HSE authors
 */

#include <errno.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <hse/experimental.h>
#include <hse/hse.h>

#include <hse/util/base.h>
#include <hse/util/page.h>

#include <hse/test/fixtures/kvdb.h>
#include <hse/test/fixtures/kvs.h>
#include <hse/test/mtf/framework.h>
#include <hse/test/support/syscall_fault.h>

/* Reads from the media that fail, or that return less than requested.  Whatever happens, neither a
 * lookup nor a compaction may take anything else than the stored data for a value.
 */

#define KEYC      40
#define LARGE_LEN 600000
#define KVSC      2

enum fault { FAULT_NONE, FAULT_ERROR, FAULT_PARTIAL, FAULT_EOF, FAULT_RARE_ERROR, FAULT_RARE_EOF };

static struct hse_kvdb *kvdb;
static struct hse_kvs *kvsv[KVSC];
static uint32_t genv[KEYC];
static uint32_t gen;
static uint64_t *pattern, *buf;

static enum fault fault;
static atomic_uint faultc, readc;
static unsigned int fault_period;

/* The changes get into kvsets by hse_kvdb_sync(), because there is no WAL. */
static const char *kvdb_paramv[] = { "durability.enabled=false" };
static const char *kvs_paramv[KVSC] = { "value.compression.default=off",
                                        "value.compression.default=on" };
static const char *kvs_namev[KVSC] = { "plain", "compressed" };

static size_t
value_len(int i)
{
    static const size_t lenv[] = { 100, 4096, 5000, 12288, 70000, 270000, 300001, LARGE_LEN };

    return lenv[i % NELEM(lenv)];
}

static const void *
value(int i)
{
    /* The pattern does not repeat, so this differs in every page.  */
    return pattern + (genv[i] * 131 + i * 17) % (LARGE_LEN / 8);
}

static ssize_t
fault_read(int fd, size_t len, off_t off)
{
    const unsigned int n = atomic_fetch_add(&readc, 1);

    switch (fault) {
    case FAULT_NONE:
        return len;

    case FAULT_ERROR:
        atomic_fetch_add(&faultc, 1);
        return -EIO;

    case FAULT_EOF:
        atomic_fetch_add(&faultc, 1);
        return n % 2 && len > PAGE_SIZE ? PAGE_SIZE : 0;

    case FAULT_PARTIAL:
        atomic_fetch_add(&faultc, 1);
        /* Direct I/O transfers whole blocks. */
        return n % 3 ? PAGE_SIZE * (1 + (n * 7919) % (len / PAGE_SIZE)) : -EINTR;

    case FAULT_RARE_ERROR:
    case FAULT_RARE_EOF:
        if (n % fault_period != fault_period - 1)
            return len;
        atomic_fetch_add(&faultc, 1);
        return fault == FAULT_RARE_EOF ? 0 : -EIO;
    }

    return len;
}

static void
fault_set(enum fault f)
{
    fault = f;
    atomic_store(&faultc, 0);
    atomic_store(&readc, 0);
    syscall_fault_preadv(f == FAULT_NONE ? NULL : fault_read);
}

static int
collection_pre(struct mtf_test_info *info)
{
    pattern = malloc(2 * LARGE_LEN + 8);
    buf = malloc(HSE_KVS_VALUE_LEN_MAX);
    if (!pattern || !buf)
        return ENOMEM;

    /* Half of it can be compressed. */
    for (size_t i = 0; i < 2 * LARGE_LEN / 8; i++)
        pattern[i] = i % 8 < 4 ? i : (i + 1) * 0x9e3779b97f4a7c15ul;

    return 0;
}

static int
collection_post(struct mtf_test_info *info)
{
    free(pattern);
    free(buf);

    return 0;
}

static hse_err_t
write_round(int round)
{
    hse_err_t err = 0;

    for (int i = round % 3; i < KEYC && !err; i += 1 + round % 3) {
        genv[i] = ++gen;

        for (int j = 0; j < KVSC && !err; j++)
            err = hse_kvs_put(kvsv[j], 0, NULL, &i, sizeof(i), value(i), value_len(i));
    }

    return err ?: hse_kvdb_sync(kvdb, 0);
}

static hse_err_t
kvses_open(bool compact)
{
    hse_err_t err = 0;

    for (int i = 0; i < KVSC && !err; i++) {
        const char *paramv[] = { kvs_paramv[i], "cn_maint_disable=true" };

        err = hse_kvdb_kvs_open(kvdb, kvs_namev[i], compact ? 1 : 2, paramv, &kvsv[i]);
    }

    return err;
}

static int
test_pre(struct mtf_test_info *info)
{
    hse_err_t err;

    fault_set(FAULT_NONE);
    gen = 0;

    err = fxt_kvdb_setup(mtf_kvdb_home, NELEM(kvdb_paramv), kvdb_paramv, 0, NULL, &kvdb);
    for (int i = 0; i < KVSC && !err; i++)
        err = hse_kvdb_kvs_create(kvdb, kvs_namev[i], 0, NULL);
    if (!err)
        err = kvses_open(false);

    for (int i = 0; i < 4 && !err; i++)
        err = write_round(i);

    return hse_err_to_errno(err);
}

static int
test_post(struct mtf_test_info *info)
{
    fault_set(FAULT_NONE);

    return hse_err_to_errno(fxt_kvdb_teardown(mtf_kvdb_home, kvdb));
}

static hse_err_t
reopen(bool compact)
{
    hse_err_t err;

    err = hse_kvdb_close(kvdb);
    if (!err)
        err = hse_kvdb_open(mtf_kvdb_home, NELEM(kvdb_paramv), kvdb_paramv, &kvdb);

    return err ?: kvses_open(compact);
}

struct result {
    int correct;
    int error; /* EIO or EBADMSG */
    int wrong; /* any other error, or success with wrong data */
};

static void
result_add(struct result *res, hse_err_t err, bool found, const void *val, size_t len, int i)
{
    if (err) {
        const int rc = hse_err_to_errno(err);

        if (rc == EIO || rc == EBADMSG)
            res->error++;
        else
            res->wrong++;
    } else if (found && len == value_len(i) && !memcmp(val, value(i), len))
        res->correct++;
    else
        res->wrong++;
}

static struct result
get_all(size_t align)
{
    struct result res = { 0 };

    for (int i = 0; i < KVSC * KEYC; i++) {
        const int key = i / KVSC;
        void *val = (void *)buf + align;
        hse_err_t err;
        bool found;
        size_t len;

        memset(val, 0xee, value_len(key));
        err = hse_kvs_get(
            kvsv[i % KVSC], 0, NULL, &key, sizeof(key), &found, val, HSE_KVS_VALUE_LEN_MAX - align,
            &len);
        result_add(&res, err, found, val, len, key);
    }

    return res;
}

static struct result
multi_get_all(void)
{
    struct result res = { 0 };

    for (int i = 0; i < KVSC * KEYC; i += 2) {
        struct hse_kvs_multi_get_entry entryv[2] = { 0 };
        const int keyv[2] = { i % KEYC, (i + 1) % KEYC };
        hse_err_t err;

        for (int j = 0; j < 2; j++) {
            entryv[j].entry_key = keyv + j;
            entryv[j].entry_key_len = sizeof(*keyv);
        }

        memset(buf, 0xee, HSE_KVS_VALUE_LEN_MAX);
        err = hse_kvs_multi_get(kvsv[i / KEYC], 0, NULL, entryv, 2, buf, HSE_KVS_VALUE_LEN_MAX);
        if (err != (entryv[0].entry_err ?: entryv[1].entry_err))
            res.wrong++;

        for (int j = 0; j < 2; j++)
            result_add(
                &res, entryv[j].entry_err, entryv[j].entry_found, entryv[j].entry_val,
                entryv[j].entry_val_len, keyv[j]);
    }

    return res;
}

static struct result
scan_all(void)
{
    struct result res = { 0 };

    for (int i = 0; i < KVSC; i++) {
        struct hse_kvs_cursor *cursor;
        hse_err_t err;

        err = hse_kvs_cursor_create(kvsv[i], 0, NULL, NULL, 0, &cursor);
        if (err) {
            res.error++;
            continue;
        }

        for (int j = 0; j <= KEYC; j++) {
            const void *key, *val;
            size_t klen, vlen;
            int k = 0;
            bool eof;

            err = hse_kvs_cursor_read(cursor, 0, &key, &klen, &val, &vlen, &eof);
            if (err || eof) {
                if (err)
                    res.error++;
                else if (j < KEYC)
                    res.wrong++;
                break;
            }

            /* All these keys are smaller than 256, thus in order. */
            memcpy(&k, key, sizeof(k));
            result_add(&res, 0, k == j, val, vlen, k % KEYC);
        }

        hse_kvs_cursor_destroy(cursor);
    }

    return res;
}

static bool
all_correct(void)
{
    const struct result get = get_all(0), get1 = get_all(1), mget = multi_get_all(),
                        scan = scan_all();

    return get.correct == KVSC * KEYC && get1.correct == KVSC * KEYC &&
        mget.correct == KVSC * KEYC && scan.correct == KVSC * KEYC;
}

/* Compact until there is nothing left to do, or until that has had time to fail. */
static bool
compact(void)
{
    struct hse_kvdb_compact_status status;
    int idle = 0;

    if (hse_kvdb_compact(kvdb, HSE_KVDB_COMPACT_FULL))
        return false;

    for (int i = 0; i < 1000 && idle < 40; i++) {
        usleep(10000);
        if (hse_kvdb_compact_status_get(kvdb, &status))
            return false;
        idle = status.kvcs_active && !atomic_load(&faultc) ? 0 : idle + 1;
    }

    return !hse_kvdb_compact(kvdb, HSE_KVDB_COMPACT_CANCEL);
}

MTF_BEGIN_UTEST_COLLECTION_PREPOST(media_error_test, collection_pre, collection_post)

MTF_DEFINE_UTEST_PREPOST(media_error_test, lookups, test_pre, test_post)
{
    const enum fault faultv[] = { FAULT_ERROR, FAULT_EOF, FAULT_PARTIAL };

    ASSERT_TRUE(all_correct());

    for (int i = 0; i < NELEM(faultv); i++) {
        for (int j = 0; j < 4; j++) {
            const char *whatv[] = { "get", "get, unaligned", "multi_get", "scan" };
            struct result res;
            int faults;

            fault_set(faultv[i]);
            res = j < 2 ? get_all(j) : j == 2 ? multi_get_all() : scan_all();
            faults = atomic_load(&faultc);
            fault_set(FAULT_NONE);

            log_info(
                "fault %d, %s: %d correct, %d errors, %d wrong, %d faults", faultv[i], whatv[j],
                res.correct, res.error, res.wrong, faults);

            ASSERT_EQ(0, res.wrong);
            if (faultv[i] == FAULT_PARTIAL)
                ASSERT_EQ(0, res.error);

            /* Scans use the memory map, other than lookups of large values. */
            if (j < 3) {
                ASSERT_GT(faults, KEYC);
                if (faultv[i] != FAULT_PARTIAL)
                    ASSERT_GT(res.error, KEYC);
            }

            ASSERT_TRUE(all_correct());
        }
    }
}

/* A compaction that cannot read its input must leave that in place. */
MTF_DEFINE_UTEST_PREPOST(media_error_test, compactions, test_pre, test_post)
{
    const enum fault faultv[] = { FAULT_ERROR, FAULT_EOF, FAULT_PARTIAL, FAULT_RARE_ERROR,
                                  FAULT_RARE_EOF };

    for (int i = 0; i < NELEM(faultv); i++) {
        for (int j = 0; j < 6; j++)
            ASSERT_EQ(0, hse_err_to_errno(write_round(j)));

        fault_period = 3 + 2 * i;
        fault_set(faultv[i]);
        ASSERT_EQ(0, hse_err_to_errno(reopen(true)));
        ASSERT_TRUE(compact());

        log_info("fault %d: %u of %u reads", faultv[i], atomic_load(&faultc), atomic_load(&readc));
        ASSERT_GT(atomic_load(&faultc), 0);
        fault_set(FAULT_NONE);

        ASSERT_TRUE(all_correct());
        ASSERT_EQ(0, hse_err_to_errno(reopen(i % 2)));
        ASSERT_TRUE(all_correct());

        /* It works again as soon as the media does. */
        if (i % 2) {
            ASSERT_TRUE(compact());
            ASSERT_TRUE(all_correct());
            /* without compaction for the next rounds */
            ASSERT_EQ(0, hse_err_to_errno(reopen(false)));
        }
    }
}

static ssize_t
fault_write(int fd, size_t len, off_t off)
{
    atomic_fetch_add(&faultc, 1);

    return -ENOSPC;
}

/* Data that cannot be written must not vanish.  If it is not available, then that is an error. */
MTF_DEFINE_UTEST_PREPOST(media_error_test, ingest, test_pre, test_post)
{
    struct hse_kvs_cursor *cursor;
    const void *key, *val;
    size_t klen, vlen;
    hse_err_t err;
    int errors = 0;
    bool eof;

    err = hse_kvs_cursor_create(kvsv[0], 0, NULL, NULL, 0, &cursor);
    ASSERT_EQ(0, hse_err_to_errno(err));

    syscall_fault_pwritev(fault_write);
    err = write_round(0);
    ASSERT_EQ(ENOSPC, hse_err_to_errno(err));
    syscall_fault_pwritev(NULL);
    ASSERT_GT(atomic_load(&faultc), 0);

    for (int i = 0; i < KEYC; i++) {
        struct hse_kvs_multi_get_entry entry = { .entry_key = &i, .entry_key_len = sizeof(i) };
        enum hse_kvs_pfx_probe_cnt cnt;
        bool found;

        err = hse_kvs_get(kvsv[0], 0, NULL, &i, sizeof(i), &found, buf, value_len(i), &vlen);
        if (!err) {
            ASSERT_TRUE(found);
            ASSERT_EQ(value_len(i), vlen);
            ASSERT_EQ(0, memcmp(buf, value(i), vlen));
        }
        errors += !!err;

        err = hse_kvs_multi_get(kvsv[0], 0, NULL, &entry, 1, buf, HSE_KVS_VALUE_LEN_MAX);
        if (!err) {
            ASSERT_TRUE(entry.entry_found);
            ASSERT_EQ(0, memcmp(entry.entry_val, value(i), value_len(i)));
        }
        errors += !!err;

        err = hse_kvs_prefix_probe(
            kvsv[0], 0, NULL, &i, sizeof(i), &cnt, buf, HSE_KVS_KEY_LEN_MAX, &klen,
            buf + HSE_KVS_KEY_LEN_MAX, value_len(i), &vlen);
        if (!err) {
            ASSERT_EQ(HSE_KVS_PFX_FOUND_ONE, cnt);
            ASSERT_EQ(0, memcmp(buf + HSE_KVS_KEY_LEN_MAX, value(i), vlen));
        }
        errors += !!err;
    }
    ASSERT_EQ(3 * KEYC, errors);

    /* The view of this cursor is older than the lost data. */
    err = hse_kvs_cursor_read(cursor, 0, &key, &klen, &val, &vlen, &eof);
    ASSERT_EQ(0, hse_err_to_errno(err));
    ASSERT_FALSE(eof);
    err = hse_kvs_cursor_update_view(cursor, 0);
    ASSERT_EQ(ENOSPC, hse_err_to_errno(err));
    err = hse_kvs_cursor_destroy(cursor);
    ASSERT_EQ(0, hse_err_to_errno(err));

    err = hse_kvs_cursor_create(kvsv[0], 0, NULL, NULL, 0, &cursor);
    ASSERT_EQ(ENOSPC, hse_err_to_errno(err));

    /* The KVDB goes back to the last sync without an error, for there is no WAL. */
    ASSERT_EQ(0, hse_err_to_errno(reopen(false)));
    ASSERT_EQ(0, hse_err_to_errno(write_round(0)));
    ASSERT_TRUE(all_correct());
}

MTF_END_UTEST_COLLECTION(media_error_test)
