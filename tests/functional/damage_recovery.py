#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0 OR MIT
#
# SPDX-FileCopyrightText: Copyright 2026 The HSE authors

"""Run with two absolute paths to libhse shared objects, old then new.

Each process loads exactly one build. Run on a local filesystem with enough
space for a disposable KVDB. This test is separate from the one-build suite.
"""

import ctypes as c
import os
from pathlib import Path
import random
import signal
import sys
import tempfile
import time
import traceback


def merging():
    # sp3_comp_slice_cb names a worker immediately before entering cn_compact.
    for path in Path('/proc/self/task').glob('*/comm'):
        try:
            if path.read_text().startswith(('hse_kv_', 'hse_kc_', 'hse_sp_')):
                return True
        except FileNotFoundError:
            continue
    return False


def exercise(library, home, first, generation, phase, ready, wal):
    lib = c.CDLL(str(library))
    if phase in ('write', 'merge', 'verify') and not hasattr(lib, 'hse_kvdb_damage_get'):
        raise RuntimeError('new library has no damage counters')
    db, kvs = c.c_void_p(), c.c_void_p()
    size, ptr, flag = c.c_size_t, c.c_void_p, c.c_uint

    def call(name, types, *args):
        fn = getattr(lib, 'hse_' + name)
        fn.argtypes = types
        fn.restype = c.c_uint64
        err = fn(*args)
        if err:
            raise RuntimeError(f'{name} failed with HSE error {err:#x}')

    def parameters(*items):
        return len(items), (c.c_char_p * len(items))(*items)

    def check_damage():
        if hasattr(lib, 'hse_kvdb_damage_get'):
            counts = (c.c_uint64 * 5)()
            call('kvdb_damage_get', [ptr, ptr], db, counts)
            if any(counts):
                raise RuntimeError(f'damage reported {list(counts)}')

    def record(g, i):
        key = f'{g:04d}/{i:04d}'.encode()
        return key, key * 96

    def verify(stop):
        value = c.create_string_buffer(1024)
        found, length = c.c_bool(), size()

        def check(key, expected):
            call('kvs_get', [ptr, flag, ptr, ptr, size, ptr, ptr, size, ptr],
                 kvs, 0, None, key, len(key), c.byref(found), value, len(value), c.byref(length))
            if not found.value or length.value != len(expected) or value.raw[:length.value] != expected:
                raise RuntimeError(f'wrong or missing synced key {key!r}')

        for g in range(stop):
            for i in range(1024):
                check(*record(g, i))
        if stop:
            check(b'latest', record(stop - 1, 0)[1])
        check_damage()

    def put(key, value):
        call('kvs_put', [ptr, flag, ptr, ptr, size, ptr, size],
             kvs, 0, None, key, len(key), value, len(value))

    call('init', [ptr, size, ptr], None, *parameters(b'rest.enabled=false'))
    if first:
        call('kvdb_create', [ptr, size, ptr], home, 0, None)
    # Without a WAL each sync forces an ingest. Give the scheduler four
    # independent inputs per generation for compatibility and merge runs.
    durability = b'durability.enabled=true' if wal else b'durability.enabled=false'
    call('kvdb_open', [ptr, size, ptr, ptr], home,
         *parameters(durability, b'durability.buffer.size=256'), c.byref(db))
    if first:
        call('kvdb_kvs_create', [ptr, ptr, size, ptr], db, b'rows', 0, None)
    call('kvdb_kvs_open', [ptr, ptr, size, ptr, ptr], db, b'rows', 0, None, c.byref(kvs))
    verify(generation)
    if phase != 'verify':
        put(b'latest', record(generation, 0)[1])
        for i in range(1024):
            put(*record(generation, i))
            if i % 256 == 255:
                call('kvdb_sync', [ptr, flag], db, 0)
        check_damage()
        if phase != 'write':
            call('kvdb_compact', [ptr, flag], db, 1 << 2)  # HSE_KVDB_COMPACT_FULL
            status = (c.c_uint * 5)()
            for _ in range(3000):
                call('kvdb_compact_status_get', [ptr, ptr], db, status)
                if status[4]:
                    raise RuntimeError('compaction canceled')
                if phase == 'merge' and status[3] and merging():
                    os.write(ready, b'M')
                    signal.pause()
                if not status[3]:
                    break
                time.sleep(0.0002 if phase == 'merge' else 0.01)
            else:
                raise TimeoutError('compaction')
            if phase == 'merge':
                raise RuntimeError('no active compaction observed')
        if phase == 'write':
            os.write(ready, b'W')
            for i in range(100000):
                put(f'pending/{i:06d}'.encode(), record(generation, i % 1024)[1])
            raise RuntimeError('writer finished before interruption')
        verify(generation + 1)
    call('kvdb_kvs_close', [ptr], kvs)
    call('kvdb_close', [ptr], db)
    lib.hse_fini.restype = None
    lib.hse_fini()


def run(library, home, generation, phase, rng, wal=False):
    read, write = os.pipe()
    child = os.fork()
    if child == 0:
        os.close(read)
        signal.alarm(180)
        try:
            exercise(library, os.fsencode(home), generation == 0, generation, phase, write, wal)
        except BaseException:
            traceback.print_exc()
            os._exit(1)
        os._exit(0)

    os.close(write)
    crash = phase in ('write', 'merge')
    sent = False
    try:
        if crash and os.read(read, 1):
            time.sleep(rng.uniform(0, 0.0005 if phase == 'merge' else 0.01))
            os.kill(child, signal.SIGKILL)
            sent = True
    finally:
        os.close(read)
        _, status = os.waitpid(child, 0)
    if sent != crash or os.waitstatus_to_exitcode(status) != (-signal.SIGKILL if crash else 0):
        raise RuntimeError(f'generation {generation}, phase {phase}, wait status {status}')


def main(old, new):
    if old.samefile(new):
        raise ValueError('provide distinct libraries')
    rng = random.Random(7241)
    with tempfile.TemporaryDirectory(dir='.') as tmp:
        for n, builds in enumerate(((old, new, old, new), (new, old, new))):
            home = Path(tmp, str(n))
            home.mkdir()
            for generation, lib in enumerate(builds):
                run(lib, home, generation, 'clean', rng)
            run(new, home, len(builds), 'verify', rng)
        print('round trips verified', flush=True)
        for phase in ('write', 'merge'):
            home = Path(tmp, phase)
            home.mkdir()
            for g in range(25):
                run(new, home, g, phase, rng, wal=phase == 'write')
                print(f'interrupted {g + 1} during {phase}', flush=True)
            run(new, home, 25, 'verify', rng, wal=phase == 'write')
        print('50 reopens verified')


if __name__ == '__main__':
    main(*(Path(p).resolve(strict=True) for p in sys.argv[1:]))
