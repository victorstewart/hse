/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2026 The HSE authors
 */

/* A workload whose result can be verified after a crash at any time.
 *
 * Each thread does a sequence of numbered operations, of which all details follow from the
 * number.  After a sync it stores the number of the last operation in the ack file, which is a
 * shared mapping, and hence survives when the process is killed.
 */

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/mman.h>

#include <hse/hse.h>

#define THREADS   6
#define TXN       4 /* thread that puts pairs of keys in transactions */
#define OVERWRITE 5 /* thread that overwrites and deletes a few keys again and again */
#define SLOTS     300
#define BATCH_MAX 8
#define VLEN_MAX  65536

static struct hse_kvdb *kvdb;
static struct hse_kvs *kvs_plain, *kvs_txn; /* either all or no puts are in transactions */
static volatile uint64_t *ackv;
static unsigned long badc;

static void
check(hse_err_t err, const char *what)
{
    char buf[256];

    if (!err)
        return;

    hse_strerror(err, buf, sizeof(buf));
    fprintf(stderr, "workload: %s: %s\n", what, buf);
    exit(2);
}

#define BAD(...)                         \
    do {                                 \
        if (badc++ < 10) {               \
            printf("BAD: " __VA_ARGS__); \
            printf("\n");                \
        }                                \
    } while (0)

static struct hse_kvs *
kvs_of(int thread)
{
    return thread == TXN ? kvs_txn : kvs_plain;
}

static uint64_t
mix(uint64_t x)
{
    x = (x ^ (x >> 31)) * 0x7fb5d329728ea185ul;
    x = (x ^ (x >> 27)) * 0x81dadef4bc2dd44dul;

    return x ^ (x >> 33);
}

/* The second key of a transaction has sub 1. */
static size_t
key_make(char *key, int thread, uint64_t op, int sub)
{
    return sprintf(key, "%d.%08lx.%d", thread, thread == OVERWRITE ? op % SLOTS : op, sub);
}

static bool
op_is_delete(int thread, uint64_t op)
{
    return thread == OVERWRITE && mix(op) % 5 == 0;
}

static size_t
val_make(uint64_t *val, int thread, uint64_t op, int sub)
{
    const size_t maxv[THREADS] = { 60000, 9000, 1200, 200, 3000, 5000 };
    uint64_t seed = mix(op * 64 + thread * 2 + sub);
    const size_t len = 16 + seed % maxv[thread];

    for (size_t i = 0; i < (len + 7) / 8; i++)
        val[i] = seed + i * 0x9e3779b97f4a7c15ul;
    val[0] = op;

    return len;
}

static void *
worker(void *arg)
{
    const int thread = (intptr_t)arg;
    struct hse_kvdb_txn *txn = thread == TXN ? hse_kvdb_txn_alloc(kvdb) : NULL;
    uint64_t *val = malloc(VLEN_MAX);
    uint64_t op = ackv[thread];
    char key[64];

    /* The operations after the last acknowledged one may exist or not.  Do them again. */
    while (true) {
        const int batch = 1 + mix(op) % (BATCH_MAX - 1);

        for (int i = 0; i < batch; i++) {
            op++;

            if (txn)
                check(hse_kvdb_txn_begin(kvdb, txn), "txn_begin");

            for (int sub = 0; sub < (txn ? 2 : 1); sub++) {
                const size_t klen = key_make(key, thread, op, sub);

                if (op_is_delete(thread, op))
                    check(hse_kvs_delete(kvs_of(thread), 0, NULL, key, klen), "delete");
                else
                    check(
                        hse_kvs_put(
                            kvs_of(thread), 0, txn, key, klen, val, val_make(val, thread, op, sub)),
                        "put");
            }

            if (txn)
                check(hse_kvdb_txn_commit(kvdb, txn), "txn_commit");
        }

        check(hse_kvdb_sync(kvdb, 0), "sync");
        __atomic_store_n(&ackv[thread], op, __ATOMIC_SEQ_CST);
    }

    return NULL;
}

/* Return whether the key exists, and get the number of the operation that put it.  Its value
 * must be exactly what that operation put.
 */
static bool
get(int thread, uint64_t op, int sub, uint64_t *valop)
{
    static uint64_t val[VLEN_MAX / 8], expect[VLEN_MAX / 8];
    size_t len, klen;
    char key[64];
    bool found;

    klen = key_make(key, thread, op, sub);
    check(hse_kvs_get(kvs_of(thread), 0, NULL, key, klen, &found, val, sizeof(val), &len), "get");
    if (!found)
        return false;

    *valop = val[0];
    if (len < 16 || (thread == OVERWRITE ? val[0] % SLOTS != op % SLOTS : val[0] != op) ||
        val_make(expect, thread, val[0], sub) != len || memcmp(val, expect, len))
        BAD("%s has a wrong value (op %lu, %zu bytes)", key, val[0], len);

    return true;
}

/* A cursor takes a different path to the data than get(). */
static unsigned long
scan(struct hse_kvs *kvs)
{
    struct hse_kvs_cursor *cur;
    unsigned long scanc = 0;
    bool eof = false;

    check(hse_kvs_cursor_create(kvs, 0, NULL, NULL, 0, &cur), "cursor_create");
    while (true) {
        static uint64_t expect[VLEN_MAX / 8];
        const void *key, *val;
        size_t klen, vlen;
        unsigned long op;
        int thread, sub;
        char buf[64];

        check(hse_kvs_cursor_read(cur, 0, &key, &klen, &val, &vlen, &eof), "cursor_read");
        if (eof)
            break;

        scanc++;
        snprintf(buf, sizeof(buf), "%.*s", (int)klen, (const char *)key);
        if (sscanf(buf, "%d.%lx.%d", &thread, &op, &sub) != 3 || thread < 0 || thread >= THREADS ||
            vlen < 16)
        {
            BAD("the cursor found '%s'", buf);
            continue;
        }
        if (val_make(expect, thread, *(const uint64_t *)val, sub) != vlen ||
            memcmp(expect, val, vlen))
            BAD("the cursor found a wrong value of %s", buf);
    }
    check(hse_kvs_cursor_destroy(cur), "cursor_destroy");

    return scanc;
}

static void
verify(void)
{
    unsigned long opc = 0, laterc = 0, scanc = 0, foundc = 0;
    for (int thread = 0; thread < THREADS; thread++) {
        const uint64_t ack = ackv[thread];
        uint64_t valop;

        if (thread == OVERWRITE)
            continue;

        for (uint64_t op = 1; op <= ack + BATCH_MAX; op++) {
            const bool found = get(thread, op, 0, &valop);

            if (op <= ack && !found)
                BAD("thread %d op %lu of %lu is lost", thread, op, ack);
            if (thread == TXN && get(thread, op, 1, &valop) != found)
                BAD("thread %d op %lu of %lu: the transaction is torn", thread, op, ack);

            opc += op <= ack;
            laterc += op > ack && found;
            foundc += (thread == TXN ? 2 : 1) * found;
        }
    }

    for (uint64_t slot = 0; slot < SLOTS; slot++) {
        const uint64_t ack = ackv[OVERWRITE];
        uint64_t last, valop = 0;
        bool found, ok;

        found = get(OVERWRITE, slot, 0, &valop);
        foundc += found;

        /* Last acknowledged operation on the slot */
        if (ack < SLOTS)
            continue;
        last = ack - (ack + SLOTS - slot) % SLOTS;

        if (found) {
            ok = valop == last || (valop > last && valop <= ack + BATCH_MAX);
        } else {
            ok = op_is_delete(OVERWRITE, last) ||
                (last + SLOTS <= ack + BATCH_MAX && op_is_delete(OVERWRITE, last + SLOTS));
        }
        if (!ok)
            BAD("slot %lu has %s %lu instead of op %lu", slot, found ? "op" : "nothing", valop,
                last);
    }
    opc += ackv[OVERWRITE];

    scanc = scan(kvs_plain) + scan(kvs_txn);
    if (scanc != foundc)
        BAD("the cursor found %lu keys instead of %lu", scanc, foundc);

    printf("%lu acknowledged ops, %lu later ones, %lu keys, %lu bad\n", opc, laterc, scanc, badc);
}

int
main(int argc, char **argv)
{
    /* Ingest often. */
    const char *gparamv[] = { "c0kvs_cheap_sz=16777216", "rest.enabled=false" };
    const char *paramv[32] = { "c0_ingest_width=8" };
    const char *txnv[] = { "transactions.enabled=true" };
    size_t paramc = 1;
    pthread_t tid;
    int fd;

    if (argc < 4 || argc > 30) {
        fprintf(stderr, "usage: %s create|run|verify <home> <ack file> [kvdb param]...\n", argv[0]);
        return 2;
    }
    for (int i = 4; i < argc; i++)
        paramv[paramc++] = argv[i];

    fd = open(argv[3], O_RDWR | O_CREAT, 0600);
    if (fd == -1 || ftruncate(fd, 4096)) {
        perror(argv[3]);
        return 2;
    }
    ackv = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (ackv == MAP_FAILED)
        return 2;

    check(hse_init(NULL, 2, gparamv), "init");
    if (!strcmp(argv[1], "create")) {
        check(hse_kvdb_create(argv[2], 0, NULL), "kvdb_create");
        check(hse_kvdb_open(argv[2], paramc, paramv, &kvdb), "kvdb_open");
        check(hse_kvdb_kvs_create(kvdb, "plain", 0, NULL), "kvs_create");
        check(hse_kvdb_kvs_create(kvdb, "txn", 0, NULL), "kvs_create");
    } else {
        check(hse_kvdb_open(argv[2], paramc, paramv, &kvdb), "kvdb_open");
        check(hse_kvdb_kvs_open(kvdb, "plain", 0, NULL, &kvs_plain), "kvs_open");
        check(hse_kvdb_kvs_open(kvdb, "txn", 1, txnv, &kvs_txn), "kvs_open");

        if (!strcmp(argv[1], "run")) {
            for (intptr_t i = 0; i < THREADS; i++)
                pthread_create(&tid, NULL, worker, (void *)i);
            while (true)
                pause();
        }
        verify();
    }

    check(hse_kvdb_close(kvdb), "kvdb_close");
    hse_fini();

    return badc ? 1 : 0;
}
