#!/usr/bin/env bash

# SPDX-License-Identifier: Apache-2.0 OR MIT
#
# SPDX-FileCopyrightText: Copyright 2021 Micron Technology, Inc.

. common.subr

trap cleanup EXIT
kvdb_create

# The message about missing space goes to stderr.
status=0
output=$(hse storage profile --quiet "$home" 2>&1) || status=$?
if [ "$status" -ne 0 ]; then
    if echo "$output" | grep --quiet -P "The profiling test needs \d+ MiB of free space to characterize KVDB performance."; then
        # Skip the test since we don't have enough space to run it.
        exit "$SKIP_STATUS"
    else
        echo "$output" >&2
        exit "$status"
    fi
fi

echo "$output" | cmd grep -P "(medium|heavy|light)"

output=$(cmd hse storage profile "$home")

echo "$output" | cmd grep -P "Recommended throttling\.init_policy: \"(medium|heavy|light)\""
