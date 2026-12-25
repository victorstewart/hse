/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2026 The HSE authors
 */

/* iobench - time each of the KVDB's media I/O paths in isolation
 *
 * It uses only the public API, so that the same source can be built against
 * two versions of the library in order to compare them.  Each phase opens and
 * closes the KVDB, and prints one line of JSON.
 *
 *   load     put every key once, in scattered order, with maintenance disabled
 *            (WAL writes and c0 ingest)
 *   compact  spill and compact what was loaded, where mb_s counts the media reads
 *            and writes (use with db:csched_full_compact=true)
 *   get      random gets for the given time (point reads)
 *   scan     cursor reads from random positions for the given time (readahead)
 *   sync     put + hse_kvdb_sync() for the given time (WAL commit latency)
 *
 * Example:
 *
 *   iobench -n 4000000 -l 1000 -j 4 -t 10 -d /mnt/kvdb load compact get scan sync \
 *       db:throttling.init_policy=light
 */

#include <errno.h>
#include <fcntl.h>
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

#define PARAMC_MAX 32
#define THREADS_MAX 512
#define LAT_MAX    (1u << 22)
#define KVS_NAME   "iobench"

struct phase {
    const char *name;
    void *(*worker)(void *);
};

struct worker {
    pthread_t tid;
    uint32_t idx;
    uint64_t ops;
    uint64_t bytes;
    uint32_t latc;
    float *latv; /* usecs */
};

static struct hse_kvdb *kvdb;
static struct hse_kvs *kvs;

static uint64_t keyc = 1000000;
static size_t vlen = 1000;
static uint32_t threads = 4;
static uint32_t secs = 10;
static uint32_t scanlen = 1000;
static bool drop_caches;
static uint64_t stride;
static uint64_t deadline;
static uint64_t last_io;
static atomic_ulong next_key;

static const char *gl_paramv[PARAMC_MAX], *db_paramv[PARAMC_MAX], *kv_paramv[PARAMC_MAX];
static size_t gl_paramc, db_paramc, kv_paramc;

static void
check(hse_err_t err, const char *what)
{
    char buf[256];

    if (!err)
        return;

    hse_strerror(err, buf, sizeof(buf));
    fprintf(stderr, "iobench: %s: %s\n", what, buf);
    exit(EXIT_FAILURE);
}

static uint64_t
now_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);

    return ts.tv_sec * 1000000000ul + ts.tv_nsec;
}

static uint64_t
mix(uint64_t x)
{
    x += 0x9e3779b97f4a7c15ul;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ul;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebul;

    return x ^ (x >> 31);
}

static uint64_t
gcd(uint64_t a, uint64_t b)
{
    return b ? gcd(b, a % b) : a;
}

static void
key_make(uint64_t id, uint64_t *key)
{
    *key = __builtin_bswap64(id);
}

/* The value identifies its key, so that every read can be verified. */
static void
val_make(uint64_t id, char *val)
{
    uint64_t seed = mix(id);

    for (size_t i = 0; i + 8 <= vlen; i += 8) {
        memcpy(val + i, &seed, 8);
        seed = seed * 6364136223846793005ul + 1442695040888963407ul;
    }
}

static void
val_check(uint64_t id, const void *val, size_t len)
{
    uint64_t want = mix(id), got, last;
    size_t words = vlen / 8;

    memcpy(&got, val, 8);
    memcpy(&last, (const char *)val + (words - 1) * 8, 8);

    if (len == vlen && got == want) {
        for (size_t i = 1; i < words; i++)
            want = want * 6364136223846793005ul + 1442695040888963407ul;
        if (last == want)
            return;
    }

    fprintf(stderr, "iobench: key %lu has the wrong value\n", id);
    exit(EXIT_FAILURE);
}

static void
lat_add(struct worker *w, uint64_t start)
{
    if (w->latc < LAT_MAX)
        w->latv[w->latc++] = (now_ns() - start) / 1000.0f;
}

static void *
load_worker(void *arg)
{
    struct worker *w = arg;
    char *val = calloc(1, vlen + 8);
    uint64_t key, i;

    while ((i = atomic_fetch_add(&next_key, 64)) < keyc) {
        for (uint64_t end = i + 64 < keyc ? i + 64 : keyc; i < end; i++) {
            uint64_t id = (unsigned __int128)i * stride % keyc;

            key_make(id, &key);
            val_make(id, val);
            check(hse_kvs_put(kvs, 0, NULL, &key, sizeof(key), val, vlen), "put");
            w->ops++;
            w->bytes += sizeof(key) + vlen;
        }
    }

    free(val);

    return NULL;
}

/* Bytes that this process has read from and written to media. */
static uint64_t
media_bytes(void)
{
    uint64_t rd = 0, wr = 0;
    char line[128];
    FILE *fp;

    fp = fopen("/proc/self/io", "r");
    if (!fp) {
        perror("iobench: /proc/self/io");
        exit(EXIT_FAILURE);
    }
    while (fgets(line, sizeof(line), fp)) {
        sscanf(line, "read_bytes: %lu", &rd);
        sscanf(line, "write_bytes: %lu", &wr);
    }
    fclose(fp);

    return rd + wr;
}

/* The compaction status is only an estimate that is made every few seconds, so
 * regard compaction as finished once it has been idle for longer than that, and
 * take the time of the last I/O as the end.
 */
static void *
compact_worker(void *arg)
{
    struct worker *w = arg;
    uint64_t start, prev, cur, now;

    if (w->idx > 0)
        return NULL;

    start = prev = media_bytes();
    last_io = now_ns();

    check(hse_kvdb_compact(kvdb, HSE_KVDB_COMPACT_FULL), "compact");
    do {
        usleep(5000);
        now = now_ns();
        cur = media_bytes();
        if (cur != prev)
            last_io = now;
        prev = cur;
    } while (now - last_io < 4 * 1000000000ul);

    w->ops = keyc;
    w->bytes = cur - start;

    return NULL;
}

static void *
get_worker(void *arg)
{
    struct worker *w = arg;
    void *val = aligned_alloc(4096, (vlen + 8191) & ~4095ul);
    uint64_t key, rnd = mix(w->idx + 1);

    while (now_ns() < deadline) {
        uint64_t start, id;
        size_t len;
        bool found;

        rnd = mix(rnd);
        id = rnd % keyc;
        key_make(id, &key);

        start = now_ns();
        check(
            hse_kvs_get(kvs, 0, NULL, &key, sizeof(key), &found, val, vlen, &len), "get");
        lat_add(w, start);

        if (!found) {
            fprintf(stderr, "iobench: key %lu is missing\n", id);
            exit(EXIT_FAILURE);
        }
        val_check(id, val, len);
        w->ops++;
        w->bytes += len;
    }

    free(val);

    return NULL;
}

static void *
scan_worker(void *arg)
{
    struct worker *w = arg;
    uint64_t rnd = mix(w->idx + 1);

    while (now_ns() < deadline) {
        struct hse_kvs_cursor *cur;
        uint64_t key, start, id;
        const void *k, *v;
        size_t klen, len;
        bool eof;

        rnd = mix(rnd);
        id = rnd % keyc;
        key_make(id, &key);

        start = now_ns();
        check(hse_kvs_cursor_create(kvs, 0, NULL, NULL, 0, &cur), "cursor create");
        check(hse_kvs_cursor_seek(cur, 0, &key, sizeof(key), NULL, NULL), "cursor seek");

        for (uint32_t i = 0; i < scanlen; i++, id++) {
            check(hse_kvs_cursor_read(cur, 0, &k, &klen, &v, &len, &eof), "cursor read");
            if (eof)
                break;
            memcpy(&key, k, sizeof(key));
            if (__builtin_bswap64(key) != id) {
                fprintf(stderr, "iobench: scan skipped key %lu\n", id);
                exit(EXIT_FAILURE);
            }
            val_check(id, v, len);
            w->ops++;
            w->bytes += len;
        }
        check(hse_kvs_cursor_destroy(cur), "cursor destroy");
        lat_add(w, start);
    }

    return NULL;
}

static void *
sync_worker(void *arg)
{
    struct worker *w = arg;
    char *val = calloc(1, vlen + 8);
    uint64_t key, rnd = mix(w->idx + 1);

    while (now_ns() < deadline) {
        uint64_t start, id;

        rnd = mix(rnd);
        id = rnd % keyc;
        key_make(id, &key);
        val_make(id, val);

        start = now_ns();
        check(hse_kvs_put(kvs, 0, NULL, &key, sizeof(key), val, vlen), "put");
        check(hse_kvdb_sync(kvdb, 0), "sync");
        lat_add(w, start);
        w->ops++;
        w->bytes += sizeof(key) + vlen;
    }

    free(val);

    return NULL;
}

static const struct phase phasev[] = {
    { "load", load_worker }, { "compact", compact_worker }, { "get", get_worker },
    { "scan", scan_worker }, { "sync", sync_worker },
};

static int
float_cmp(const void *a, const void *b)
{
    float x = *(const float *)a, y = *(const float *)b;

    return (x > y) - (x < y);
}

static double
tv_secs(struct timeval tv)
{
    return tv.tv_sec + tv.tv_usec / 1e6;
}

static void
phase_run(const char *home, const struct phase *phase)
{
    static struct worker workerv[THREADS_MAX];
    const bool maint = phase->worker == compact_worker;
    struct rusage ru0, ru1;
    uint64_t topen, t0, t1, t2, tend, ops = 0, bytes = 0, latc = 0;
    float *latv;

    if (drop_caches) {
        int fd;

        sync();
        fd = open("/proc/sys/vm/drop_caches", O_WRONLY);
        if (fd == -1 || write(fd, "3", 1) != 1) {
            perror("iobench: drop_caches");
            exit(EXIT_FAILURE);
        }
        close(fd);
    }

    kv_paramv[kv_paramc] = maint ? "cn_maint_disable=false" : "cn_maint_disable=true";

    topen = now_ns();
    check(hse_kvdb_open(home, db_paramc, db_paramv, &kvdb), "kvdb open");
    check(hse_kvdb_kvs_open(kvdb, KVS_NAME, kv_paramc + 1, kv_paramv, &kvs), "kvs open");

    memset(workerv, 0, sizeof(workerv));
    atomic_store(&next_key, 0);
    getrusage(RUSAGE_SELF, &ru0);
    t0 = now_ns();
    deadline = t0 + secs * 1000000000ul;

    for (uint32_t i = 0; i < threads; i++) {
        workerv[i].idx = i;
        workerv[i].latv = malloc(sizeof(float) * LAT_MAX);
        if (!workerv[i].latv ||
            pthread_create(&workerv[i].tid, NULL, phase->worker, &workerv[i])) {
            fprintf(stderr, "iobench: cannot start thread %u\n", i);
            exit(EXIT_FAILURE);
        }
    }
    for (uint32_t i = 0; i < threads; i++)
        pthread_join(workerv[i].tid, NULL);
    t1 = tend = now_ns();

    check(hse_kvdb_kvs_close(kvs), "kvs close");
    check(hse_kvdb_close(kvdb), "kvdb close");
    t2 = now_ns();
    getrusage(RUSAGE_SELF, &ru1);

    for (uint32_t i = 0; i < threads; i++) {
        ops += workerv[i].ops;
        bytes += workerv[i].bytes;
        latc += workerv[i].latc;
    }

    latv = malloc(sizeof(float) * (latc + 1));
    latc = 0;
    for (uint32_t i = 0; i < threads; i++) {
        memcpy(latv + latc, workerv[i].latv, sizeof(float) * workerv[i].latc);
        latc += workerv[i].latc;
        free(workerv[i].latv);
    }
    latv[latc] = 0;
    qsort(latv, latc, sizeof(float), float_cmp);

    /* A load is not on media until the close has ingested it. */
    if (phase->worker == load_worker)
        t1 = t2;
    else if (maint)
        t1 = last_io;

    printf(
        "{\"phase\":\"%s\",\"secs\":%.3f,\"ops_s\":%.0f,\"mb_s\":%.1f,\"p50_us\":%.1f,"
        "\"p99_us\":%.1f,\"p999_us\":%.1f,\"user_s\":%.2f,\"sys_s\":%.2f,\"nvcsw\":%ld,"
        "\"open_s\":%.2f,\"close_s\":%.2f}\n",
        phase->name, (t1 - t0) / 1e9, ops / ((t1 - t0) / 1e9), bytes / 1e6 / ((t1 - t0) / 1e9),
        latv[latc / 2], latv[(uint64_t)(latc * 0.99)], latv[(uint64_t)(latc * 0.999)],
        tv_secs(ru1.ru_utime) - tv_secs(ru0.ru_utime),
        tv_secs(ru1.ru_stime) - tv_secs(ru0.ru_stime), ru1.ru_nvcsw - ru0.ru_nvcsw,
        (t0 - topen) / 1e9, (t2 - tend) / 1e9);
    fflush(stdout);
    free(latv);
}

static void
usage(void)
{
    printf("usage: iobench [options] <kvdb_home> <phase>... [gl|db|kv:<param>=<value>]...\n"
           "-d        drop the page cache before each phase (needs root)\n"
           "-h        print this help list\n"
           "-j count  number of threads (default 4)\n"
           "-l len    value length (default 1000)\n"
           "-n count  number of keys (default 1000000)\n"
           "-s count  number of keys that each scan reads (default 1000)\n"
           "-t secs   duration of get, scan and sync (default 10)\n"
           "phases: load compact get scan sync\n"
           "The load phase creates the KVDB in <kvdb_home>, which must exist.\n");
}

int
main(int argc, char **argv)
{
    const struct phase *runv[64];
    const char *home;
    int runc = 0, c;
    bool create = false;

    while ((c = getopt(argc, argv, "dhj:l:n:s:t:")) != -1) {
        switch (c) {
        case 'd':
            drop_caches = true;
            break;
        case 'h':
            usage();
            return EXIT_SUCCESS;
        case 'j':
            threads = strtoul(optarg, NULL, 0);
            break;
        case 'l':
            vlen = strtoul(optarg, NULL, 0);
            break;
        case 'n':
            keyc = strtoull(optarg, NULL, 0);
            break;
        case 's':
            scanlen = strtoul(optarg, NULL, 0);
            break;
        case 't':
            secs = strtoul(optarg, NULL, 0);
            break;
        default:
            usage();
            return EXIT_FAILURE;
        }
    }

    if (argc - optind < 2 || threads < 1 || threads > THREADS_MAX || vlen < 16 ||
        vlen > HSE_KVS_VALUE_LEN_MAX || keyc < 1)
    {
        usage();
        return EXIT_FAILURE;
    }

    home = argv[optind++];

    for (; optind < argc; optind++) {
        const char *arg = argv[optind];
        size_t i;

        if (!strncmp(arg, "gl:", 3) && gl_paramc < PARAMC_MAX) {
            gl_paramv[gl_paramc++] = arg + 3;
        } else if (!strncmp(arg, "db:", 3) && db_paramc < PARAMC_MAX) {
            db_paramv[db_paramc++] = arg + 3;
        } else if (!strncmp(arg, "kv:", 3) && kv_paramc < PARAMC_MAX - 1) {
            kv_paramv[kv_paramc++] = arg + 3;
        } else {
            for (i = 0; i < sizeof(phasev) / sizeof(phasev[0]); i++) {
                if (!strcmp(arg, phasev[i].name))
                    break;
            }
            if (i == sizeof(phasev) / sizeof(phasev[0]) || runc == 64) {
                fprintf(stderr, "iobench: bad argument: %s\n", arg);
                return EXIT_FAILURE;
            }
            runv[runc++] = &phasev[i];
            create |= phasev[i].worker == load_worker;
        }
    }

    /* A stride near the golden ratio scatters the load order over the key space. */
    stride = keyc * 0.6180339887498949;
    while (stride < 1 || gcd(stride, keyc) != 1)
        stride++;

    check(hse_init(NULL, gl_paramc, gl_paramv), "init");

    if (create) {
        check(hse_kvdb_create(home, 0, NULL), "kvdb create");
        check(hse_kvdb_open(home, 0, NULL, &kvdb), "kvdb open");
        check(hse_kvdb_kvs_create(kvdb, KVS_NAME, 0, NULL), "kvs create");
        check(hse_kvdb_close(kvdb), "kvdb close");
    }

    for (int i = 0; i < runc; i++)
        phase_run(home, runv[i]);

    hse_fini();

    return EXIT_SUCCESS;
}
