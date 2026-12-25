#!/usr/bin/env bash

# SPDX-License-Identifier: Apache-2.0 OR MIT
#
# SPDX-FileCopyrightText: Copyright 2026 The HSE authors

# Kill a workload at random times, and verify that nothing is lost that was acknowledged.
# See workload.c.  The KVDB alternates between synchronous and asynchronous I/O.
#
# usage: kill.sh <workload> <rounds> [kvdb param]...

set -u

workload=$1 rounds=$2
shift 2
work=$(mktemp -d) || exit 2
wpid=''
trap '[ -n "$wpid" ] && kill -9 "$wpid" 2>/dev/null; rm -rf "$work"' EXIT

mkdir "$work/kvdb"
"$workload" create "$work/kvdb" "$work/ack" "$@" || exit 2

for ((i = 1; i <= rounds; i++)); do
    io_uring=$([ $((i % 3)) = 0 ] && echo false || echo true)

    "$workload" run "$work/kvdb" "$work/ack" "storage.io_uring.enabled=$io_uring" "$@" &
    wpid=$!
    sleep "$((1 + RANDOM % 2)).$((RANDOM % 10))"
    kill -9 $wpid || { echo "the workload has died"; exit 1; }
    wait $wpid 2>/dev/null
    wpid=''

    # Do the first recovery with either kind of I/O.
    io_uring=$([ $((i % 2)) = 0 ] && echo false || echo true)
    "$workload" verify "$work/kvdb" "$work/ack" "storage.io_uring.enabled=$io_uring" "$@" || exit 1
done
