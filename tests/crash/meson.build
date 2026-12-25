# SPDX-License-Identifier: Apache-2.0 OR MIT
#
# SPDX-FileCopyrightText: Copyright 2026 The HSE authors

crash_workload = executable(
    'crash_workload',
    'workload.c',
    include_directories: hse_include_directories,
    dependencies: [
        hse_internal_dep,
        dependency('threads'),
    ],
)

foreach crash_name, crash_params : {
    'wal': [],
    'nowal': ['durability.enabled=false'],
}
    test(
        'crash_kill[@0@]'.format(crash_name),
        files('kill.sh'),
        args: [crash_workload, '8'] + crash_params,
        suite: ['functional', 'crash'],
        timeout: 300,
    )
endforeach

# Needs root, FUSE and loop devices.  Hence, it is not a part of the default tests:
#
#   meson test -C build --setup=all --suite=powercut
fuse3_dep = dependency('fuse3', required: false)
if fuse3_dep.found()
    powerdisk = executable(
        'powerdisk',
        'powerdisk.c',
        dependencies: fuse3_dep,
    )

    foreach crash_fs : ['ext4', 'xfs']
        foreach crash_name, crash_params : {
            'wal': [],
            'nowal': ['durability.enabled=false'],
        }
            foreach crash_io_uring : ['true', 'false']
                test(
                    'powercut[@0@,@1@,io_uring=@2@]'.format(crash_fs, crash_name, crash_io_uring),
                    files('powercut.sh'),
                    args: [
                        powerdisk,
                        crash_workload,
                        meson.current_build_dir(),
                        '20',
                        'storage.io_uring.enabled=@0@'.format(crash_io_uring),
                    ] + crash_params,
                    env: ['FS=@0@'.format(crash_fs)],
                    is_parallel: false,
                    suite: ['powercut'],
                    timeout: 900,
                )
            endforeach
        endforeach
    endforeach
endif
