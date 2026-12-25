/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2026 The HSE authors
 */

#ifndef HSE_TEST_SUPPORT_IO_FAULT_H
#define HSE_TEST_SUPPORT_IO_FAULT_H

#include <stdint.h>

#include <sys/uio.h>

/* Inject faults into asynchronous I/O and the system calls that write data.
 *
 * A test that uses this adds io_fault_sources to its sources, and io_fault_link_args to its
 * arguments for the linker.
 */

enum io_fault_type {
    IO_FAULT_NONE,
    IO_FAULT_SUBMIT, /* io_uring_submit() returns value, and the kernel gets no request */
    IO_FAULT_RESULT, /* the request does nothing, and completes with value */
    IO_FAULT_SHORT,  /* the request transfers no more than value bytes */
};

struct io_fault {
    enum io_fault_type type;
    int value;
};

/**
 * io_fault_inject() - set the function that decides about each submission
 *
 * @fn: gets the number of the submission since this call.  NULL stops the injection.
 */
void io_fault_inject(struct io_fault (*fn)(uint64_t nr));

/** io_fault_submissions() - number of submissions since the last io_fault_inject() */
uint64_t
io_fault_submissions(void);

/**
 * io_fault_inflight() - number of requests in progress on the last ring that this thread used
 *
 * This regards rings since the last io_fault_inject() of this thread.  The ring must still exist.
 */
unsigned int
io_fault_inflight(void);

/**
 * io_fault_fdatasync() - set the function that is called before each fdatasync()
 *
 * @fn: returns 0 to go on, or the errno to fail with.  NULL stops the injection.
 */
void
io_fault_fdatasync(int (*fn)(int fd));

/**
 * io_fault_pwritev() - set the function that is called before each synchronous write
 *
 * @fn: may sleep, and returns 0 to go on, or the errno to fail with.  NULL stops the injection.
 */
void
io_fault_pwritev(int (*fn)(const struct iovec *iov, int iovc));

/**
 * io_fault_queue_init() - set the function that is called before each creation of an io_uring
 *
 * @fn: returns 0 to go on, or the errno to fail with.  NULL stops the injection.
 */
void
io_fault_queue_init(int (*fn)(unsigned int flags));

/**
 * io_fault_fsync() - set the function that is called before each fsync()
 *
 * @fn: returns 0 to go on, or the errno to fail with.  NULL stops the injection.
 */
void
io_fault_fsync(int (*fn)(int fd));

#endif
