/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2026 The HSE authors
 */

#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/resource.h>

#include <hse/hse.h>

#include <hse/util/base.h>
#include <hse/util/minmax.h>
#include <hse/util/page.h>

#include <hse/test/mtf/framework.h>

/* Values that are larger than a page, from media: read directly, or through the memory map */

static const size_t sizev[] = {
    1,          PAGE_SIZE - 1,         PAGE_SIZE, PAGE_SIZE + 1,   2 * PAGE_SIZE,
    12345,      (128 << 10) - 1,       128 << 10, (128 << 10) + 1, 300000,
    1000 << 10, HSE_KVS_VALUE_LEN_MAX,
};

static uint8_t want[HSE_KVS_VALUE_LEN_MAX];
static uint8_t have[HSE_KVS_VALUE_LEN_MAX + 1];

/* The even ones can be compressed. */
static void
value_make(uint32_t key, size_t len)
{
    uint64_t x = key + 1;

    for (size_t i = 0; i < len; i++) {
        x = x * 6364136223846793005ul + 1442695040888963407ul;
        want[i] = key % 2 ? x >> 56 : i / 100 + key;
    }
}

static int
evict(const char *path, const struct stat *st, int type, struct FTW *ftw)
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

static long
major_faults(void)
{
    struct rusage ru;

    return getrusage(RUSAGE_THREAD, &ru) ? -1 : ru.ru_majflt;
}

static hse_err_t
db_open(const char *kvs_param, struct hse_kvdb **kvdb, struct hse_kvs **kvs)
{
    const char *paramv[] = { "cn_maint_disable=true", kvs_param };
    hse_err_t err;

    err = hse_kvdb_open(mtf_kvdb_home, 0, NULL, kvdb);

    return err ?: hse_kvdb_kvs_open(*kvdb, "kvs", NELEM(paramv), paramv, kvs);
}

static void
get_all(struct mtf_test_info *lcl_ti, const char *vmax, bool mapped)
{
    struct hse_kvdb *kvdb;
    struct hse_kvs *kvs;

    ASSERT_EQ(0, nftw(mtf_kvdb_home, evict, 16, FTW_PHYS));
    ASSERT_EQ(0, hse_err_to_errno(db_open(vmax, &kvdb, &kvs)));

    for (uint32_t key = 0; key < 4 * NELEM(sizev); key++) {
        const size_t len = sizev[key / 4];
        const size_t bufszv[] = { HSE_KVS_VALUE_LEN_MAX, len, len / 2, PAGE_SIZE, 100, 0 };

        value_make(key, len);

        for (int i = 0; i < NELEM(bufszv); i++) {
            const size_t bufsz = bufszv[i], copied = min(len, bufsz);
            long faults;
            hse_err_t err;
            size_t vlen;
            bool found;

            memset(have, 0xee, sizeof(have));
            faults = major_faults();
            err = hse_kvs_get(
                kvs, 0, NULL, &key, sizeof(key), &found, bufsz ? have : NULL, bufsz, &vlen);
            faults = major_faults() - faults;

            ASSERT_EQ(0, hse_err_to_errno(err));
            ASSERT_TRUE(found);
            ASSERT_EQ(len, vlen);
            ASSERT_EQ(0, memcmp(want, have, copied));
            for (size_t j = copied; j < sizeof(have); j++)
                ASSERT_EQ(0xee, have[j]);

            /* It was not read page by page.  Others are in the way of small ones: the index, and
             * values that share a page.
             */
            if (mapped && len >= 128 << 10)
                ASSERT_LT(faults, 16);
        }
    }

    ASSERT_EQ(0, hse_err_to_errno(hse_kvdb_close(kvdb)));
}

static void
test(struct mtf_test_info *lcl_ti, const char *compression)
{
    struct hse_kvdb *kvdb;
    struct hse_kvs *kvs;

    ASSERT_EQ(0, hse_err_to_errno(hse_kvdb_create(mtf_kvdb_home, 0, NULL)));
    ASSERT_EQ(0, hse_err_to_errno(hse_kvdb_open(mtf_kvdb_home, 0, NULL, &kvdb)));
    ASSERT_EQ(0, hse_err_to_errno(hse_kvdb_kvs_create(kvdb, "kvs", 0, NULL)));
    ASSERT_EQ(0, hse_err_to_errno(hse_kvdb_close(kvdb)));

    ASSERT_EQ(0, hse_err_to_errno(db_open(compression, &kvdb, &kvs)));
    for (uint32_t key = 0; key < 4 * NELEM(sizev); key++) {
        const size_t len = sizev[key / 4];
        hse_err_t err;

        value_make(key, len);
        err = hse_kvs_put(kvs, 0, NULL, &key, sizeof(key), want, len);
        ASSERT_EQ(0, hse_err_to_errno(err));
    }
    /* This moves everything to media. */
    ASSERT_EQ(0, hse_err_to_errno(hse_kvdb_close(kvdb)));

    get_all(lcl_ti, "cn_mcache_vmax=4096", false);
    get_all(lcl_ti, "cn_mcache_vmax=1048577", true);
    get_all(lcl_ti, "cn_mcache_vmax=0", false);

    ASSERT_EQ(0, hse_err_to_errno(hse_kvdb_drop(mtf_kvdb_home)));
}

MTF_BEGIN_UTEST_COLLECTION(large_value_test)

MTF_DEFINE_UTEST(large_value_test, plain)
{
    test(lcl_ti, "value.compression.default=off");
}

MTF_DEFINE_UTEST(large_value_test, compressed)
{
    test(lcl_ti, "value.compression.default=on");
}

MTF_END_UTEST_COLLECTION(large_value_test)
