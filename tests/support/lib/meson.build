# SPDX-License-Identifier: Apache-2.0 OR MIT
#
# SPDX-FileCopyrightText: Copyright 2020 Micron Technology, Inc.

test_support_sources = files(
    'random_buffer.c',
    'ref_tree.c'
)

# For single tests, because the linker replaces functions
io_fault_sources = files('io_fault.c')
io_fault_link_args = [
    '-Wl,--wrap=io_uring_submit',
    '-Wl,--wrap=io_uring_queue_init',
    '-Wl,--wrap=fdatasync',
    '-Wl,--wrap=fsync',
    '-Wl,--wrap=pwritev64',
]
