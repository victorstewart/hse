/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2021 Micron Technology, Inc.
 */

#ifndef WAL_IO_H
#define WAL_IO_H

struct wal_io;
struct wal_fileset;
struct wal_iocb;
struct wal_file_io;
struct wal_minmax_info;

merr_t
wal_io_enqueue(
    struct wal_io *io,
    char *buf,
    uint64_t len,
    uint64_t gen,
    struct wal_minmax_info *info,
    bool bufwrap);

/* Prepare a write.  The caller must do the write that is described by @fio, and then
 * call wal_io_end(), before it prepares the next write.
 *
 * This is the alternative to wal_io_enqueue() if the wal_io was created without a thread.
 */
merr_t
wal_io_start(
    struct wal_io *io,
    char *buf,
    uint64_t len,
    uint64_t gen,
    struct wal_minmax_info *info,
    bool bufwrap,
    struct wal_file_io *fio);

/* Account for a write, and notify those who wait for it. */
void
wal_io_end(struct wal_io *io, merr_t err);

/* Prepare for further writes if the last one was small.  Call this after wal_io_end(). */
void
wal_io_zero_ahead(struct wal_io *io);

struct wal_io *
wal_io_create(
    struct wal_fileset *wfset,
    uint32_t index,
    atomic_ulong *doff,
    struct wal_iocb *iocb,
    bool threaded);

void
wal_io_destroy(struct wal_io *io);

merr_t
wal_io_init(uint32_t threads);

void
wal_io_fini();

#endif /* WAL_IO_H */
