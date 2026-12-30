# Damage handling

**Result — partly done.** 101/101 unit and 24/24 functional tests passed, including all 124 existing tests. Both version round trips and 50 interruptions passed. Real damage affects every value sharing a bad page. XFS was unavailable and cost measurements were deferred.

HSE branch `codex/hse-damage`, base `8ff27ebc14ae1ce70a5023cedb0f6bed2117ac00`, last implementation `4cd2c570`. Unchanged comparison `7ff596da`. Disposable Arch Linux ARM guest, 6 virtual CPUs, 24 GiB, virtual disk with 504 GiB ext4 filesystem, 8 GiB shared memory, 4096-byte pages, Linux 7.1.3-appledev aarch64, GCC 16.1.1, Meson 1.11.1, Ninja 1.13.2. Mimalloc 3.5.1 via per-process preload, checked with `LD_PRELOAD="$mi" ldd /usr/bin/true`.

## Steps

1. **Done**, `820d4aea`. Classify EIO and EBADMSG as errors, retain all wrong-data checks. In `lib/cn/kvset.c:2558–2562,2594–2600` a failed buffer read passes its status to `mblk_check_buf`. At `lib/cn/kvs_mblk_desc.c:464–479,323–326` a direct reread can succeed. After a successful merge, the next round may lack input (`lib/cn/csched_sp3_work.c:781` at base). Tracing the base confirmed the retry and the empty second round. Each fault index now starts with identical fresh ingests. Both bounds and post-failure verification remain. The two test regressions trace to `8ff27ebc` on 2026-12-27, which introduced EBADMSG and rereads.
2. **Done**, `bd26f5f6`. Damage in key compaction, key/value compaction and split avoids the global health error. The tree lock protects a ten-minute leaf deadline. Scheduler work still proceeds for promised splits and joins. Spill errors stay fatal. Unsupported spoil becomes EBADMSG. The earlier general health path predates this change. The damaging interaction with EBADMSG and the unsupported-spoil case first appear at `8ff27ebc` on 2026-12-27. A test injects EBADMSG at split, checks the pause, reads, writes and syncs. The additional real leaf fixture also passed.
3. **Done**, `5edb7e29`. Public counters read the five existing per-pool atomics. A combined counter samples logs at 1–100 and multiples of 1024. The registry remembers 256 media pages, so a displaced page can count again. Memory errors count each observation. A poll can straddle increments. These are the semantics of `lib/mpool/lib/damage.c:57–122` and `damage.h:16` at base. Retain bounded storage and document this qualification unless lifetime uniqueness is required.
4. **Partial**, `ef016119`. Added table boundaries, damage counts across reopen, mapped verification and forced cache expiry, disabled checksums, retry and loss decisions, private pages and rollover, clone and punch coverage. The functional fixture alters its own closed files, with separate value, table, key and footer cases. It assumes default block size, one capacity file, a recognizable literal prefix and independent ingests. Footer damage can prevent opening the store (`lib/cn/vblock_reader.c`), so this case checks refusal at open. It cannot run row operations in that state. The key case exercises file damage separately from the injected split. All of these cases passed.
5. **Partial.** Private mounts in an otherwise idle, disposable guest, with a fresh 2 GiB image per build and configuration. Btrfs tools 7.0. The kernel has Btrfs but no XFS or matching XFS module. No tests on physical drives.

| Filesystem | 7ff596da, six targets | 8ff27ebc and 4cd2c570, six targets each | Row 7, old / base / candidate | After full compaction, base and candidate |
|---|---|---|---|---|
| Btrfs | 6 SIGBUS (135) | 6 EBADMSG (74) | SIGBUS / EBADMSG / EBADMSG | Write and reopen OK, 47 read errors |
| Btrfs with +C | 6 WRONG BYTES, NO ERROR | 6 EBADMSG (74) | right / EBADMSG / EBADMSG | Write and reopen OK, 47 read errors |
| XFS | unrun | unrun | unrun | unrun |

The six-row expectation **failed**. Each bit flip landed on a page shared with intact values. For the packed 600-byte rows, row 7 starts at byte 4200 and the flipped byte of row 11 is at 6609. Both are on page 1. On both builds using checksums, row 0 was right. After compaction every read outside the six pages was byte-exact. All 41 extra failures were EBADMSG, with no incorrect bytes returned. The same 47 errors occurred in all four scans. A page CRC cannot establish which individual bytes are good, and Btrfs can refuse the whole page. Keep failing closed. Recommend specifying page-level loss or separately designing recovery from another copy if single-row isolation is essential. No format change or weaker test.

6. **Done**, `a85adf17` and `3ab07b60`. Separate child processes read, updated and compacted both version orders, including reopening with the candidate after an old writer. Synced rows survived and all five counters were zero on candidate recovery. Seeded SIGKILL during 25 writes and 25 merges. Observing active work cannot guarantee the exact instruction interrupted.

```text
$ LD_PRELOAD="$mi" python3 "$SRC/tests/functional/damage_recovery.py" "$PWD/hse-old/lib/libhse-3.so" "$B/lib/libhse-3.so"
round trips verified
interrupted 25 during write
interrupted 25 during merge
50 reopens verified
```

7. **Deferred by request.** Zero paired runs. For both builds the one-thread and per-core warm gets at 200 and 4096 bytes, cold gets, load and full compaction wall and CPU time, bytes written, fdatasync counts and space used are all unknown. No medians, spread or basis for the 5% decision. Run at least five alternating pairs on an idle drive before deciding on optimization.
8. **Read only, code trace.** A nonempty record with a bad CRC after unclean shutdown can return ENOMSG in `lib/mpool/lib/omf.c:225–238`. `mdc_file.c:303–309` accepts that as end of log and sets the write offset there without checking for later records. For a fixed mblock record `omf.c:569–576` also returns ENOMSG. `mblock_file.c:522–549` skips that slot, zeros it on writable open and continues to later slots. In `lib/wal/wal_replay.c:380–383,415–444` validation stops on the first invalid record. A known end gives an error (assertion in debug), while a missing end accepts the last complete record group. Later data can be excluded from replay in the latter case. Higher-level consistency checks could still refuse recovery. No reproduction or changes. Recommend testing a middle-record fault with a later synced marker before changing torn-tail handling.

## Observed checks

```text
$ uname -sm
Darwin arm64
$ git diff --check 8ff27ebc HEAD
$ git diff --quiet 8ff27ebc -- lib/mpool/lib/omf.c lib/mpool/lib/mblock.c && echo format-files-unchanged
format-files-unchanged
$ python3 -c 'import ast,pathlib; ast.parse(pathlib.Path("tests/functional/damage_recovery.py").read_text());print("syntax OK")'
syntax OK
$ python3 - <<'PY'
for n in (1,1023,1024,262144-256):
 t=(n+1022)//1023
 indexes={i//1023*1024+i%1023 for i in range(n)}
 assert len(indexes)==n and max(indexes)<1024*t and all((i+1)%1024 for i in indexes)
 print(n,t)
PY
1 1
1023 1
1024 2
261888 256
```

The index arithmetic checks test inputs only. No format-version, checksum algorithm, metadata or WAL changes. The new failures led to the two fixture repairs and the prefix fix below.

## Open risks

Keep the agreed verification window and table fallback for now. A damaged table can also hide a deliberately spoiled checksum, so the combination needs a separate policy for preserving loss markers. The descriptor stores page counts in 16 bits (`lib/cn/kvs_mblk_desc.h:81–82`) and checks narrowing with assertions (`kvs_mblk_desc.c:93–104`). Check large configured blocks separately before relying on the maximum-size arithmetic test as end-to-end coverage.

## Second reading

A fresh reviewer identified two coverage gaps introduced in the tests on 2026-12-27. Both are addressed in `3ab07b60`.

- `ef016119` corrupted a root input. A separate test now takes a live leaf block address under the tree lock after compaction, alters the closed fixture and requires a leaf pause plus successful write and sync on the affected open handle. The root case remains.
- `a85adf17` could interrupt an idle scheduler. WAL sync need not create a merge input (`lib/kvdb/ikvdb.c:3049–3052`), and a request sets the active flag immediately. Compatibility and merge tests now sync without WAL to force ingests. Merge interruptions require both active status and a named compaction worker (`lib/cn/csched_sp3.c:1541,1675–1677`). The 25 WAL write and 25 merge interruptions use separate stores. These observations narrow the timing window but still cannot guarantee a specific instruction at kill time. The same Python syntax and diff checks above passed again. Both tests have since passed on Linux.

## Linux commands and results

Use a separate source and build directory per revision. Paths below use variables to omit local directories. `bsd` is a static libbsd 0.9.0 installation, `mi` the shared mimalloc library. The unchanged release used its own detached worktree and independently extracted subprojects. The base also had a release build for the disk check. Tests and candidate disk checks used debugoptimized.

```sh
export C_INCLUDE_PATH="$PWD/subprojects/libbsd-0.9.0/include" LIBRARY_PATH="$bsd/lib"
export LD_LIBRARY_PATH="$B/subprojects/userspace-rcu-0.10.3/dist/opt/hse/lib"
CC=gcc meson setup "$B" "$PWD" --buildtype=debugoptimized -Dcli=false -Dtools=disabled -Dbindings=none -Ddocs=disabled -Dpmem=disabled -Dio-uring=enabled -Dtests=true -Dc_args="-include sys/sysinfo.h"
# For the two release builds substitute --buildtype=release and -Dtests=false.
ninja -C "$B" -j6 -k0
meson test -C "$B" --no-rebuild --suite unit --num-processes 4 --print-errorlogs --wrapper "env LD_PRELOAD=$mi"
meson test -C "$B" --no-rebuild --no-suite unit --num-processes 3 --print-errorlogs --wrapper "env LD_PRELOAD=$mi"
```

Guest setup failures before the above environment was complete included `target not found: userspace-rcu`, package retrieval failures for libmicrohttpd and libmd, missing `bsd/{sys/tree,string,stdlib,libutil}.h`, `implicit declaration of function ‘get_nprocs_conf’`, `cannot find -lbsd`, missing liburcu-common and undefined RCU symbols. Used Meson wraps, the include and library paths above and the forced system header. These were build environment issues on the base. No source workaround.

```text
8ff27ebc
Ok:                100
Fail:              1
tests/unit/mpool/mblock_test.c:433: Failure (22) == (merr_errno(err))
22 == 0 --> false
Ok:                21
Fail:              2
tests/functional/api/media_error_test.c:363: Failure (0) == (res.wrong)
0 == 70 --> false
tests/functional/api/io_uring_test.c:490: Failure (fault_nr) == (10)
2 > 10 --> false

d9bca29d
Ok:                99
Fail:              2
tests/unit/mpool/mblock_test.c:434: Failure (22) == (merr_errno(err))
22 == 0 --> false
tests/unit/mpool/mpool_test.c:201: Failure (0) == (err)
0 == -27302604589498366 --> false
Ok:                23
Fail:              1
tests/functional/api/damage_test.c:236: Failure (expected) == (hse_err_to_errno(err))
0 == 74 --> false

4cd2c570
[721/721] Linking target tests/stress/stress_reverse_cursor
Ok:                101
Fail:              0
Ok:                24
Fail:              0
```

An earlier run stopped during functional tests when host storage pressure ended the guest. The last two totals are from the complete rerun on a fresh guest. The unchanged release was used for compatibility and damage comparisons only.

### Failure isolation

On a temporary base copy, printed the last retry result in `mblk_check_buf` and per-round submission counts before clearing the injection. Separately added just the new key_page case and its build entry to the base with a trace at the cursor assertion. Both diagnostics retained the original failures.

```text
$ meson test -C "$B" --no-rebuild --wrapper "env LD_PRELOAD=$mi" --print-errorlogs --test-args='-1 compaction_error_each' io_uring_test
input=5 last-page retry=0
index=0 submitted=21 fault=1
index=1 submitted=0 fault=0
Ok:                0
Fail:              1
$ meson test -C "$B" --no-rebuild --wrapper "env LD_PRELOAD=$mi" --print-errorlogs damage_test
k=0 expected=0 actual=0
k=0 expected=0 actual=74
Ok:                0
Fail:              1
```

- Pre-existing mblock fixture, `18cf3f45` authored 2021-04-07, committed 2021-06-22 → `43d53bc4`. A malloc result could be page aligned. The test now offsets an aligned buffer by one byte so EINVAL is required.
- New staging fixture failure, `ef016119` on 2026-12-27 → `3284e7bf`. Registry teardown removed a directory the next lifecycle test assumed existed. Restore it at setup.
- Eager cursor seeks from `6dbdb7c9` on 2022-05-02 became a damage regression with checked reads in `8ff27ebc` on 2026-12-27 → `4cd2c570`. The new test exposed an EBADMSG from an unrelated higher key range. Skip only disjoint higher sets using the cached minimum including prefix tombstones. Keep generation bookkeeping. Review also caught the need to stop forward traversal at a strictly greater edge. Equal prefixes may continue across leaves.

```text
$ meson test -C "$B" --no-rebuild --wrapper "env LD_PRELOAD=$mi" --print-errorlogs mblock_test
Ok:                1
Fail:              0
$ meson test -C "$B" --no-rebuild --wrapper "env LD_PRELOAD=$mi" --print-errorlogs mpool_test
Ok:                1
Fail:              0
$ meson test -C "$B" --no-rebuild --wrapper "env LD_PRELOAD=$mi" --print-errorlogs --num-processes 1 damage_test cn_tree_cursor_test
Ok:                2
Fail:              0
$ meson test -C "$B" --no-rebuild --wrapper "env LD_PRELOAD=$mi" --print-errorlogs --num-processes 1 damage_test cn_tree_cursor_test cursor_api_test
Ok:                3
Fail:              0
```

### Disk check details

Used the supplied rot and needle programs inside `unshare --mount --fork --propagation private`, after checking the mount namespace and that no loops were in use. The temporary post helper used the same values, requested full compaction, checked completion, committed and synced a new key, then reopened and compared all 20,000 rows. Run once per fresh image, with the extra row 0 and detailed scan on the base/candidate repeat. The old build received only the supplied reads.

```sh
g++ -std=c++20 -O2 -I"$src/include" -I"$dir/include" "$T/.run/rot/$file.cpp" -L"$dir/lib" -Wl,-rpath,"$dir/lib" -Wl,-rpath-link,"$libs" -lhse-3 -o "$file-$rev"
run_hse(){ LD_PRELOAD="$mi" LD_LIBRARY_PATH="$libs" "$@"; }
truncate -s 2G "$image"
mkfs.btrfs -d single -m single "$image"
mount -o loop "$image" "$here/mnt"
mkdir mnt/data
if [ "$fs" = nocow ]; then chattr +C mnt/data; fi
run_hse ./rot-$rev make "$here/mnt/data"
umount "$here/mnt"
python3 "$T/.run/rot/needle.py" "$image" 11 222 3333 4444 5555 6666
mount -o loop "$image" "$here/mnt"
for row in 11 222 3333 4444 5555 6666 7 0; do run_hse ./rot-$rev get "$here/mnt/data" "$row" || echo "rc=$?"; done
run_hse ./post-$rev compact "$here/mnt/data" && run_hse ./post-$rev verify "$here/mnt/data" || echo "post merge RC=$?"
umount "$here/mnt"
```

```text
11 copies damaged 2
222 copies damaged 2
3333 copies damaged 2
4444 copies damaged 2
5555 copies damaged 2
6666 copies damaged 2
ERROR lib/cn/kvs_mblk_desc.c:339: Bad message (74)
rc=5
compact and write done
reopened write=right intact=19953 EBADMSG=6 wrong=41
post merge RC=8
XFS unsupported
```

The strict helper counts any extra read error in `wrong`. Matched its full error list against the set of rows intersecting damaged pages, with no exceptions or exclusions. Images and build directories were removed.

```text
$ python3 .run/rot/check.py "$repeat_log"
btrfs rev=base 47 EBADMSG, exact page overlap
btrfs rev=damage 47 EBADMSG, exact page overlap
nocow rev=base 47 EBADMSG, exact page overlap
nocow rev=damage 47 EBADMSG, exact page overlap
```
