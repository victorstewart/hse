/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2021 Micron Technology, Inc.
 */

#ifndef MPOOL_INTERNAL_H
#define MPOOL_INTERNAL_H

#include <hse/error/merr.h>
#include <hse/mpool/mpool_structs.h>

struct damage;
struct media_class;
struct mpool_file;
struct mpool;

/**
 * mpool_file_async_fd() - return the file descriptor to use for asynchronous I/O
 *
 * Return: -1 if the file is not accessed through system calls
 */
int
mpool_file_async_fd(const struct mpool_file *file);

/**
 * mpool_mclass_handle - return media class handle
 *
 * @mp:     mpool handle
 * @mclass: media class
 */
struct media_class *
mpool_mclass_handle(struct mpool *mp, enum hse_mclass mclass);

/**
 * mpool_mclass_dirfd - return media class directory fd
 *
 * @mp:     mpool handle
 * @mclass: media class
 */
merr_t
mpool_mclass_dirfd(struct mpool *mp, enum hse_mclass mclass, int *dirfd);

/**
 * mpool_damage_handle - return the damaged pages of an mpool
 *
 * @mp: mpool handle
 */
struct damage *
mpool_damage_handle(struct mpool *mp);

/**
 * mpool_mbio_enabled - check whether asynchronous mblock I/O is available
 *
 * @mp: mpool handle
 */
bool
mpool_mbio_enabled(const struct mpool *mp);

/**
 * mbio_supported - check whether the kernel lets this process use io_uring
 */
bool
mbio_supported(void);

#endif /* MPOOL_INTERNAL_H */
