/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2026 The HSE authors
 */

/* A disk with a volatile write cache, for testing what survives a power failure.
 *
 * powerdisk is a FUSE file system with a single file "disk", which is meant to be the backing
 * file of a loop device.  A write goes to the volatile cache, and a flush makes all writes
 * before it durable, as the block layer defines it.  To simulate a power failure at an arbitrary
 * time without stopping the workload, create the file "cut" with the number of the snapshot as
 * its name's suffix, for instance "touch mnt/cut.3".  This writes to <store>:
 *
 *   ack.3       copy of the file that contains the workload's acknowledged operations
 *   crash.3.K   for K in 0 to 2, the content of the disk after the power failure: all durable
 *               writes, plus none (0), a random subset (1), or a random subset with torn
 *               writes (2) of those in the cache
 *
 * The flushes of the workload leave little in the cache at most times.  Therefore, a snapshot with
 * an odd number is taken right before a flush, and prefers one with many writes in the cache.
 *
 * All requests are processed by one thread.  Hence, all that is acknowledged in ack.3 happened
 * before the power failure.
 */

#define FUSE_USE_VERSION 31

#include <errno.h>
#include <fcntl.h>
#include <fuse.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <linux/fs.h>
#include <sys/ioctl.h>

#define SECTOR 4096

struct pending {
    struct pending *next;
    off_t off;
    size_t len;
    char data[];
};

static const char *store, *ackfile;
static off_t disksz;
static int cachefd, durablefd; /* content of the disk with and without the volatile writes */
static struct pending *head, **tail = &head;
static unsigned long writec, flushc, pendingc;
static char armed[64]; /* snapshot to take before a flush */
static int patience;

static void
die(const char *what)
{
    perror(what);
    exit(EXIT_FAILURE);
}

static int
store_open(const char *name, int flags)
{
    char path[4096];
    int fd;

    snprintf(path, sizeof(path), "%s/%s", store, name);
    fd = open(path, flags | O_CREAT, 0600);
    if (fd == -1)
        die(path);

    return fd;
}

static void
pwrite_all(int fd, const char *buf, size_t len, off_t off)
{
    while (len > 0) {
        const ssize_t cc = pwrite(fd, buf, len, off);

        if (cc <= 0)
            die("pwrite");
        buf += cc;
        off += cc;
        len -= cc;
    }
}

static void
snapshot(const char *id)
{
    char name[128], buf[4096];
    ssize_t cc;
    int ack, fd;

    /* This comes first, see above. */
    ack = open(ackfile, O_RDONLY);
    snprintf(name, sizeof(name), "ack.%s", id);
    fd = store_open(name, O_WRONLY | O_TRUNC);
    while (ack != -1 && (cc = read(ack, buf, sizeof(buf))) > 0) {
        if (write(fd, buf, cc) != cc)
            die("ack");
    }
    close(fd);
    close(ack);

    for (int mode = 0; mode < 3; mode++) {
        unsigned int seed = atoi(id) * 3 + mode;
        unsigned long keptc = 0;
        /* Sometimes lose nearly all of the cache, and sometimes hardly any of it. */
        const int percent = (int[]){ 0, 50, 90, 10 }[mode ? 1 + atoi(id) % 3 : 0];

        snprintf(name, sizeof(name), "crash.%s.%d", id, mode);
        fd = store_open(name, O_RDWR | O_TRUNC);
        if (ioctl(fd, FICLONE, durablefd) == -1)
            die("FICLONE (the store must support reflinks)");

        for (struct pending *p = head; p; p = p->next) {
            const bool keep = rand_r(&seed) % 100 < percent;

            if (mode < 2) {
                if (keep)
                    pwrite_all(fd, p->data, p->len, p->off);
                keptc += keep;
                continue;
            }

            for (size_t done = 0; done < p->len; done += SECTOR) {
                const size_t len = p->len - done < SECTOR ? p->len - done : SECTOR;

                if (rand_r(&seed) % 100 < percent)
                    pwrite_all(fd, p->data + done, len, p->off + done);
            }
        }
        close(fd);

        /* This one is complete. */
        if (mode == 2) {
            snprintf(name, sizeof(name), "done.%s", id);
            close(store_open(name, O_WRONLY));
        }

        if (mode == 1)
            fprintf(
                stderr, "powerdisk: cut %s: %lu writes, %lu flushes, %lu in the cache, %lu kept\n",
                id, writec, flushc, pendingc, keptc);
    }
}

static int
pd_getattr(const char *path, struct stat *st, struct fuse_file_info *fi)
{
    memset(st, 0, sizeof(*st));
    st->st_nlink = 1;

    if (!strcmp(path, "/")) {
        st->st_mode = S_IFDIR | 0700;
        return 0;
    }
    if (strcmp(path, "/disk"))
        return -ENOENT;

    st->st_mode = S_IFREG | 0600;
    st->st_size = disksz;

    return 0;
}

static int
pd_readdir(
    const char *path,
    void *buf,
    fuse_fill_dir_t fill,
    off_t off,
    struct fuse_file_info *fi,
    enum fuse_readdir_flags flags)
{
    fill(buf, "disk", NULL, 0, 0);

    return 0;
}

static int
pd_mknod(const char *path, mode_t mode, dev_t dev)
{
    if (strncmp(path, "/cut.", 5))
        return -EPERM;

    if (atoi(path + 5) % 2) {
        snprintf(armed, sizeof(armed), "%s", path + 5);
        patience = 2000;
    } else {
        snapshot(path + 5);
    }

    /* There is no such file. */
    return -ECANCELED;
}

static int
pd_open(const char *path, struct fuse_file_info *fi)
{
    return strcmp(path, "/disk") ? -ENOENT : 0;
}

static int
pd_read(const char *path, char *buf, size_t len, off_t off, struct fuse_file_info *fi)
{
    const ssize_t cc = pread(cachefd, buf, len, off);

    return cc == -1 ? -errno : cc;
}

static int
pd_write(const char *path, const char *buf, size_t len, off_t off, struct fuse_file_info *fi)
{
    struct pending *p = malloc(sizeof(*p) + len);

    if (!p)
        return -ENOMEM;

    p->next = NULL;
    p->off = off;
    p->len = len;
    memcpy(p->data, buf, len);
    *tail = p;
    tail = &p->next;

    pwrite_all(cachefd, buf, len, off);
    writec++;
    pendingc++;

    return len;
}

static int
pd_fsync(const char *path, int datasync, struct fuse_file_info *fi)
{
    struct pending *p, *next;

    if (armed[0]) {
        const unsigned long want[] = { 2, 8, 32, 128 };

        if (pendingc >= want[atoi(armed) / 2 % 4] || --patience < 0) {
            snapshot(armed);
            armed[0] = 0;
        }
    }

    for (p = head; p; p = next) {
        next = p->next;
        pwrite_all(durablefd, p->data, p->len, p->off);
        free(p);
    }
    head = NULL;
    tail = &head;
    flushc++;
    pendingc = 0;

    return 0;
}

static int
pd_fallocate(const char *path, int mode, off_t off, off_t len, struct fuse_file_info *fi)
{
    /* Without discards, there is one kind of request less that can be reordered. */
    return -EOPNOTSUPP;
}

static const struct fuse_operations ops = {
    .getattr = pd_getattr,
    .readdir = pd_readdir,
    .mknod = pd_mknod,
    .open = pd_open,
    .read = pd_read,
    .write = pd_write,
    .fsync = pd_fsync,
    .fallocate = pd_fallocate,
};

int
main(int argc, char **argv)
{
    char *fargv[] = { argv[0], "-f", "-s", NULL, NULL };

    if (argc != 5) {
        fprintf(stderr, "usage: %s <mountpoint> <store> <size in GiB> <ack file>\n", argv[0]);
        return EXIT_FAILURE;
    }

    store = argv[2];
    disksz = atol(argv[3]) << 30;
    ackfile = argv[4];
    fargv[3] = argv[1];

    cachefd = store_open("cache", O_RDWR | O_TRUNC);
    durablefd = store_open("durable", O_RDWR | O_TRUNC);
    if (ftruncate(cachefd, disksz) || ftruncate(durablefd, disksz))
        die("ftruncate");

    return fuse_main(4, fargv, &ops, NULL);
}
