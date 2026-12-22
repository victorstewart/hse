/* SPDX-License-Identifier: Apache-2.0 OR MIT */

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include <hse/hse.h>

#include <hse/util/base.h>

#include <hse/test/fixtures/kvdb.h>
#include <hse/test/fixtures/kvs.h>
#include <hse/test/mtf/framework.h>

MTF_BEGIN_UTEST_COLLECTION(crash_recovery_test);

/* A WAL file as an io thread leaves it between creating it and writing its header. A record
 * without its header is damage instead.
 */
static int
wal_file_make(const char *home, unsigned long gen, bool record)
{
    char path[PATH_MAX + 64];
    int fd, rc;

    snprintf(path, sizeof(path), "%s/capacity/wal-%lu-3", home, gen);
    fd = open(path, O_CREAT | O_TRUNC | O_RDWR, 0600);
    if (fd < 0)
        return -1;

    rc = ftruncate(fd, 1ul << 20);
    if (!rc && record)
        rc = pwrite(fd, "x", 1, 4096 + 100) == 1 ? 0 : -1;
    close(fd);

    return rc;
}

/* Copy the live KVDB as a crash would leave it. */
static int
crash(char *home, size_t homesz, const char *name)
{
    char cmd[5 * PATH_MAX];

    snprintf(home, homesz, "%s-%s", mtf_kvdb_home, name);
    snprintf(
        cmd, sizeof(cmd),
        "rm -rf '%s' && cp -R --sparse=always '%s' '%s' && rm -f '%s/kvdb.pid'", home,
        mtf_kvdb_home, home, home);

    return system(cmd);
}

static int
discard(const char *home)
{
    char cmd[PATH_MAX + 32];

    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", home);

    return system(cmd);
}

MTF_DEFINE_UTEST(crash_recovery_test, unwritten_wal_files)
{
    char blank[PATH_MAX + 16], damaged[PATH_MAX + 16], val[8];
    struct hse_kvdb *kvdb;
    struct hse_kvs *kvs;
    hse_err_t err;
    size_t vlen;
    bool found;

    err = fxt_kvdb_setup(mtf_kvdb_home, 0, NULL, 0, NULL, &kvdb);
    ASSERT_EQ(0, hse_err_to_errno(err));
    err = fxt_kvs_setup(kvdb, "kvs", 0, NULL, 0, NULL, &kvs);
    ASSERT_EQ(0, hse_err_to_errno(err));
    err = hse_kvs_put(kvs, 0, NULL, "key", 3, "value", 5);
    ASSERT_EQ(0, hse_err_to_errno(err));
    err = hse_kvdb_sync(kvdb, 0);
    ASSERT_EQ(0, hse_err_to_errno(err));

    ASSERT_EQ(0, crash(blank, sizeof(blank), "blank"));
    ASSERT_EQ(0, crash(damaged, sizeof(damaged), "damaged"));

    err = fxt_kvs_teardown(kvdb, "kvs", kvs);
    ASSERT_EQ(0, hse_err_to_errno(err));
    err = fxt_kvdb_teardown(mtf_kvdb_home, kvdb);
    ASSERT_EQ(0, hse_err_to_errno(err));

    /* Two gens, so that one of the unwritten files is not in the newest. */
    ASSERT_EQ(0, wal_file_make(blank, 1000, false));
    ASSERT_EQ(0, wal_file_make(blank, 1001, false));

    err = hse_kvdb_open(blank, 0, NULL, &kvdb);
    ASSERT_EQ(0, hse_err_to_errno(err));
    err = hse_kvdb_kvs_open(kvdb, "kvs", 0, NULL, &kvs);
    ASSERT_EQ(0, hse_err_to_errno(err));
    err = hse_kvs_get(kvs, 0, NULL, "key", 3, &found, val, sizeof(val), &vlen);
    ASSERT_EQ(0, hse_err_to_errno(err));
    ASSERT_TRUE(found);
    err = hse_kvdb_close(kvdb);
    ASSERT_EQ(0, hse_err_to_errno(err));

    ASSERT_EQ(0, wal_file_make(damaged, 1000, true));
    ASSERT_EQ(0, wal_file_make(damaged, 1001, false));

    err = hse_kvdb_open(damaged, 0, NULL, &kvdb);
    ASSERT_EQ(ENODATA, hse_err_to_errno(err));

    ASSERT_EQ(0, discard(blank));
    ASSERT_EQ(0, discard(damaged));
}

MTF_END_UTEST_COLLECTION(crash_recovery_test)
