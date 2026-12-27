# SPDX-License-Identifier: Apache-2.0 OR MIT
#
# SPDX-FileCopyrightText: Copyright 2021 Micron Technology, Inc.

tests = {
    'crash_recovery_test': {},
    'cursor_api_test': {},
    'cursor_concurrency_test': {},
    'cursor_reuse_test': {},
    'cursor_view_test': {},
    'damage_test': {
        'include_directories': include_directories('../../../lib'),
    },
    'error_api_test': {},
    'hse_api_test': {},
    'io_uring_test': {
        'sources': io_fault_sources,
        'dependencies': [
            hse_test_support_dep,
        ],
        'link_args': io_fault_link_args,
        'enabled': liburing_dep.found(),
    },
    'kvdb_api_test': {},
    'kvs_api_test': {},
    'multi_get_test': {
        'link_args': [
            '-Wl,--wrap=c0_get',
            '-Wl,--wrap=kvdb_ctxn_set_wait_commits',
            '-Wl,--wrap=viewset_insert',
        ],
    },
    'large_value_test': {},
    'media_error_test': {
        'sources': syscall_fault_sources,
        'dependencies': [
            hse_test_support_dep,
        ],
        'link_args': syscall_fault_link_args,
    },
    'multi_kvdb_test': {},
    'node_test': {
        'include_directories': include_directories('../../../lib'),
        'link_args': [
            '-Wl,--wrap=cn_split',
            '-Wl,--wrap=kvset_iter_create',
            '-Wl,--wrap=route_map_lookup',
            '-Wl,--wrap=route_map_lookupGT',
            '-Wl,--wrap=sp3_work',
        ],
    },
    'prefix_delete_test': {},
    'read_model_test': {
        'include_directories': include_directories('../../../lib'),
        'link_args': [
            '-Wl,--wrap=sp3_work',
        ],
    },
    'transaction_api_test': {},
    'txn_cursor_test': {},
    'wal_full_test': {
        'sources': syscall_fault_sources,
        'dependencies': [
            hse_test_support_dep,
        ],
        'link_args': syscall_fault_link_args,
    },
}

foreach t, params : tests
    if not params.get('enabled', true)
        continue
    endif

    t_exe = executable(
        t,
        '@0@.c'.format(t),
        params.get('sources', []),
        c_args: params.get('c_args', []),
        link_args: params.get('link_args', []),
        include_directories: [
            hse_include_directories,
            tools_includes,
            params.get('include_directories', []),
        ],
        dependencies: [
            hse_internal_dep,
            hse_test_fixtures_dep,
            hse_test_framework_dep,
            params.get('dependencies', [])
        ],
    )

    test(
        t,
        t_exe,
        args: params.get('args', []),
        env: params.get('env', environment()),
        is_parallel: params.get('is_parallel', true),
        suite: ['functional', 'api'] + params.get('suites', []),
        timeout: 300,
    )
endforeach
