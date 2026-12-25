#!/usr/bin/env bash

# SPDX-License-Identifier: Apache-2.0 OR MIT
#
# SPDX-FileCopyrightText: Copyright 2026 The HSE authors

# Simulate power failures at random times, and verify that nothing is lost that was acknowledged.
# See powerdisk.c and workload.c.
#
# usage: powercut.sh <powerdisk> <workload> <work directory> <cuts> [kvdb param]...
#
# The environment variable FS selects the file system for the KVDB (ext4 or xfs).
# This needs root, because it uses loop devices and mounts.

set -u

powerdisk=$1 workload=$2 work=$3 cuts=$4
shift 4
fs=${FS:-ext4}

if [ "$(id -u)" -ne 0 ] || [ ! -e /dev/fuse ] || [ ! -e /dev/loop-control ] || ! command -v mkfs.xfs >/dev/null; then
    echo "needs root, FUSE, loop devices and mkfs.xfs"
    exit 77
fi

mkdir -p "$work" && work=$(cd "$work" && mktemp -d "$fs.XXXXXX" -p "$PWD") || exit 2
store=$work/store pdisk=$work/pdisk home=$work/home
mkdir "$store" "$pdisk" "$home"
wpid='' ppid='' loop=''

# The kernel releases the files of a killed process with io_uring only after a moment.
unmount() {
    for _ in {1..100}; do
        umount "$1" 2>/dev/null && return
        sleep 0.1
    done
    umount "$1"
}

cleanup() {
    [ -n "$wpid" ] && kill -9 "$wpid" 2>/dev/null && wait "$wpid" 2>/dev/null
    mountpoint -q "$home" && unmount "$home"
    [ -n "$loop" ] && losetup -d "$loop"
    mountpoint -q "$pdisk" && unmount "$pdisk"
    [ -n "$ppid" ] && wait "$ppid"
    wpid='' ppid='' loop=''
}

# shellcheck disable=SC2329 # see the trap
finish() {
    local mnt

    cleanup
    for mnt in "$work"/m.* "$store"; do
        mountpoint -q "$mnt" && unmount "$mnt"
    done
    rm -rf --one-file-system "$work"
}
trap finish EXIT

fail() {
    echo "FAILED: $*"
    exit 2
}

mount_opts() {
    [ "$fs" = xfs ] && echo nouuid || echo errors=remount-ro
}

# The store has reflinks, such that a snapshot takes no time.
truncate -s 200G "$work/store.img"
mkfs.xfs -q -m reflink=1 "$work/store.img" || fail "mkfs of the store"
mount -o loop "$work/store.img" "$store" || fail "mount of the store"

"$powerdisk" "$pdisk" "$store" 60 "$work/ack" &
ppid=$!
until mountpoint -q "$pdisk"; do sleep 0.1; kill -0 $ppid || fail powerdisk; done

loop=$(losetup -f --show "$pdisk/disk") || fail losetup
grep -q 'write back' "/sys/block/${loop#/dev/}/queue/write_cache" || fail "no flushes from $loop"
mkfs."$fs" -q "$loop" || fail mkfs
mount "$loop" "$home" || fail mount
mkdir "$home/kvdb"
"$workload" create "$home/kvdb" "$work/ack" "$@" || fail create
sync -f "$home"

"$workload" run "$home/kvdb" "$work/ack" "$@" &
wpid=$!
sleep 1
for ((i = 1; i <= cuts; i++)); do
    sleep "0.$((RANDOM % 9))"
    touch "$pdisk/cut.$i" 2>/dev/null
    for _ in {1..300}; do [ -e "$store/done.$i" ] && break; sleep 0.1; done
    [ -e "$store/done.$i" ] || fail "no snapshot"
    kill -0 $wpid || fail "the workload has died"

    # Recover now and then, such that later cuts happen after a replay, or during one.
    if ((i % 10 == 0)); then
        kill -9 $wpid && wait $wpid 2>/dev/null
        "$workload" run "$home/kvdb" "$work/ack" "$@" &
        wpid=$!
    fi
done
cleanup

verify() {
    local id=$1 mnt=$work/m.$1 out rc
    mkdir "$mnt"
    cp "$store/ack.${id%.*}" "$work/ack.$id"
    if ! mount -o "loop,$(mount_opts)" "$store/crash.$id" "$mnt"; then
        echo "cut $id: cannot mount"
        return 1
    fi
    out=$("$workload" verify "$mnt/kvdb" "$work/ack.$id" "${@:2}" 2>&1)
    rc=$?
    echo "cut $id: $(tail -n 4 <<<"$out")"
    unmount "$mnt"
    return $rc
}

rc=0
for ((i = 1; i <= cuts; i++)); do
    pids=()
    for mode in 0 1 2; do
        verify "$i.$mode" "$@" &
        pids+=($!)
    done
    for pid in "${pids[@]}"; do wait "$pid" || rc=1; done
    rm -f "$store/crash.$i."*
done
if [ $rc = 0 ]; then
    echo "PASSED: $cuts cuts, $((3 * cuts)) crash images"
else
    echo "FAILED"
fi
exit $rc
