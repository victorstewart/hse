/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2026 The HSE authors
 */

#ifndef HSE_TEST_SUPPORT_SYSCALL_FAULT_H
#define HSE_TEST_SUPPORT_SYSCALL_FAULT_H

#include <stddef.h>

#include <sys/types.h>

/* Inject faults into synchronous system calls.  See io_fault.h for asynchronous I/O.
 *
 * A test that uses this adds syscall_fault_sources to its sources, and syscall_fault_link_args
 * to its arguments for the linker.
 */

/**
 * typedef syscall_fault_fn - decide about a system call that transfers data
 *
 * @fd:  file
 * @len: how many bytes the caller wants to transfer
 * @off: offset in the file
 *
 * Returns the most bytes to transfer, or a negative errno for a failure.  The system call returns
 * 0 if it is not allowed to transfer anything.
 */
typedef ssize_t
syscall_fault_fn(int fd, size_t len, off_t off);

/* Each function stays in effect until it is replaced by another one, or by NULL. */
void
syscall_fault_preadv(syscall_fault_fn *fn);

void
syscall_fault_pwritev(syscall_fault_fn *fn);

/** syscall_fault_copy() - the arguments are those of the file that copy_file_range() writes */
void
syscall_fault_copy(syscall_fault_fn *fn);

/** syscall_fault_fallocate() - any negative number makes posix_fallocate() fail */
void
syscall_fault_fallocate(syscall_fault_fn *fn);

#endif
