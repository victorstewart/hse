# Damage handling

**Result — partly done.** 101/101 unit and 24/24 functional tests passed, including all 124 existing tests. Both version round trips and 50 interruptions passed. Real damage affects every value sharing a bad page. Cost measured in seven alternating pairs per value size. The separate XFS run also lost access to 41 untouched rows.

HSE branch `codex/hse-damage`, base `8ff27ebc14ae1ce70a5023cedb0f6bed2117ac00`, last implementation `4cd2c570`. Unchanged comparison `7ff596da`. Disposable Arch Linux ARM guest, 6 virtual CPUs, 24 GiB, virtual disk with 504 GiB ext4 filesystem, 8 GiB shared memory, 4096-byte pages, Linux 7.1.3-appledev aarch64, GCC 16.1.1, Meson 1.11.1, Ninja 1.13.2. Mimalloc 3.5.1 via per-process preload, checked with `LD_PRELOAD="$mi" ldd /usr/bin/true`.

## Steps

1. **Done**, `820d4aea`. Classify EIO and EBADMSG as errors, retain all wrong-data checks. In `lib/cn/kvset.c:2558–2562,2594–2600` a failed buffer read passes its status to `mblk_check_buf`. At `lib/cn/kvs_mblk_desc.c:464–479,323–326` a direct reread can succeed. After a successful merge, the next round may lack input (`lib/cn/csched_sp3_work.c:781` at base). Tracing the base confirmed the retry and the empty second round. Each fault index now starts with identical fresh ingests. Both bounds and post-failure verification remain. The two test regressions trace to `8ff27ebc` on 2026-12-27, which introduced EBADMSG and rereads.
2. **Done**, `bd26f5f6`. Damage in key compaction, key/value compaction and split avoids the global health error. The tree lock protects a ten-minute leaf deadline. Scheduler work still proceeds for promised splits and joins. Spill errors stay fatal. Unsupported spoil becomes EBADMSG. The earlier general health path predates this change. The damaging interaction with EBADMSG and the unsupported-spoil case first appear at `8ff27ebc` on 2026-12-27. A test injects EBADMSG at split, checks the pause, reads, writes and syncs. The additional real leaf fixture also passed.
3. **Done**, `5edb7e29`. Public counters read the five existing per-pool atomics. A combined counter samples logs at 1–100 and multiples of 1024. The registry remembers 256 media pages, so a displaced page can count again. Memory errors count each observation. A poll can straddle increments. These are the semantics of `lib/mpool/lib/damage.c:57–122` and `damage.h:16` at base. Retain bounded storage and document this qualification unless lifetime uniqueness is required.
4. **Partial**, `ef016119`. Added table boundaries, damage counts across reopen, mapped verification and forced cache expiry, disabled checksums, retry and loss decisions, private pages and rollover, clone and punch coverage. The functional fixture alters its own closed files, with separate value, table, key and footer cases. It assumes default block size, one capacity file, a recognizable literal prefix and independent ingests. Footer damage can prevent opening the store (`lib/cn/vblock_reader.c`), so this case checks refusal at open. It cannot run row operations in that state. The key case exercises file damage separately from the injected split. All of these cases passed.
5. **Partial.** Private mounts in an otherwise idle, disposable guest, with a fresh 2 GiB image per build and configuration. Btrfs tools 7.0. The ARM guest lacked XFS. The x86-64 follow-up used XFS. No tests on physical drives.

| Filesystem | 7ff596da, six targets | 8ff27ebc and 4cd2c570, six targets each | Row 7, old / base / candidate | After full compaction, base and candidate |
|---|---|---|---|---|
| Btrfs | 6 SIGBUS (135) | 6 EBADMSG (74) | SIGBUS / EBADMSG / EBADMSG | Write and reopen OK, 47 read errors |
| Btrfs with +C | 6 WRONG BYTES, NO ERROR | 6 EBADMSG (74) | right / EBADMSG / EBADMSG | Write and reopen OK, 47 read errors |
| XFS | 6 WRONG BYTES, NO ERROR | base unrun, candidate 6 EBADMSG (74) | right / unrun / EBADMSG | Candidate write and reopen OK, 47 read errors |

### XFS follow-up, 2027-01-01 UTC

Compared release builds of `7ff596da` and `3cf443fc` (code through
`4cd2c570`) with Clang 23.1.7, io_uring and mimalloc 3.5.1 on Linux
x86-64 in an offline guest with 8 vCPUs and 8 GiB. Each build had a
fresh 2 GiB memory-backed XFS image. After loading 20,000 values,
the helper flipped one bit in each stored copy of rows 11, 222, 3333,
4444, 5555 and 6666 while the filesystem was unmounted.

The unchanged build silently returned wrong bytes at all six targets.
The candidate returned EBADMSG for all six and for untouched control
row 7. Full compaction, a write at key 20000 and sync finished. After
unmount and remount a fresh reader verified that write and all original
keys. It returned 19,953 correct originals, no wrong bytes or missing
keys, and 47 EBADMSG results in ranges 6–13, 218–225, 3331–3338,
4437–4444, 5550–5556 and 6662–6669. The strict check exited 8 because
41 untouched values were unreadable. The one-row requirement remains
open.

### Page sharing

The six-row expectation **failed**. Each bit flip landed on a page shared with intact values. For the packed 600-byte rows, row 7 starts at byte 4200 and the flipped byte of row 11 is at 6609. Both are on page 1. On both builds using checksums, row 0 was right. After compaction every read outside the six pages was byte-exact. All 41 extra failures were EBADMSG, with no incorrect bytes returned. The same 47 errors occurred in all four scans. A page CRC cannot establish which individual bytes are good, and Btrfs can refuse the whole page. Keep failing closed. Recommend specifying page-level loss or separately designing recovery from another copy if single-row isolation is essential. No format change or weaker test.

6. **Done**, `a85adf17` and `3ab07b60`. Separate child processes read, updated and compacted both version orders, including reopening with the candidate after an old writer. Synced rows survived and all five counters were zero on candidate recovery. Seeded SIGKILL during 25 writes and 25 merges. Observing active work cannot guarantee the exact instruction interrupted.

```text
$ LD_PRELOAD="$mi" python3 "$SRC/tests/functional/damage_recovery.py" "$PWD/hse-old/lib/libhse-3.so" "$B/lib/libhse-3.so"
round trips verified
interrupted 25 during write
interrupted 25 during merge
50 reopens verified
```

7. **Done.** Compared release builds in seven alternating pairs per size. See [cost of damage checks](#step-7-cost-of-damage-checks) for the medians, ranges, individual runs and investigation of sync counts.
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

A separate reviewer checked the step 7 driver, timings and sync analysis against the guest logs. The raw results, medians and spreads matched. The 127-call run remains unassigned to specific jobs.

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

## Step 7. Cost of damage checks

**Setup.** Apple M2 Max, one Arch Linux ARM guest, 6 vCPUs, 24 GiB, Linux `7.1.3-appledev`, 4 KiB pages. Both revisions used the same guest ext4 filesystem on the same virtual block device (`/dev/vdb`, 504 GiB). The data lived on that disk, outside the shared source mount. The container inventory was empty before launch. Only this guest appeared during the runs. GCC 16.1.1 release builds used separate build directories and independent subprojects. Each test process checked that `malloc` resolved to mimalloc 3.5.1.

The host showed 97.63% and 97.60% idle CPU in consecutive samples before timing. During the 200-byte series I observed only brief host background activity. A macOS service then occupied roughly one core for several samples during the first 4 KiB series. I retained that series below and excluded it from the summary. After fresh samples at 96.44% and 97.10% idle I repeated the 4 KiB pairs with a host activity check. The host checks used `container list --quiet`, `top -l 3 -s 3 -n 0` and `ps -A -o %cpu,comm`. The first top sample was discarded.

**Workload.** Seven old/new pairs per value size, alternating revisions in each series. Each run started with an empty database and one capacity data file. The first generation inserted 262,144 keys at 200 bytes or 65,536 keys at 4,096 bytes. The second overwrote every key. Each generation used eight interleaved stripes with a sync per stripe. The 8-byte keys are big-endian ordinals. Values contain a generation and key tag followed by fixed seeded bytes, with compression disabled.

* As in the recovery tests, the WAL was off so each sync forced an ingest. Maintenance was off during load. The next process reopened with maintenance enabled, requested `HSE_KVDB_COMPACT_FULL` and polled every millisecond until completion. Load and compaction times include HSE initialization through shutdown. CPU includes all process threads. Bytes written are Linux process `write_bytes` deltas. Disk space sums allocated 512-byte blocks after close, both for the whole database and separately for the mblock data file. These figures cover the guest filesystem. Physical flash writes are unknown.
* A separate series on fresh databases counted successful `fdatasync` calls with strace 7.4. It did not contribute to timings. Tracing ended before any read phase. The read-only override below was added after tracing and does not affect either traced phase.
* For both readers, `cn_mcache_vmax=8192` keeps 4 KiB values on the mapped path. Both releases default to direct reads at 4096 (`lib/kvs/kvs_rparams.c:424–435`). After closing the database, the driver requested eviction of the mblock data file with `POSIX_FADV_DONTNEED` and reopened the database for cold probes. Of 4,096 random gets, only those with a positive process `read_bytes` delta enter the cold mean. The clock covered the get and result check, excluding counter sampling. This measures reads charged to the process by Linux. Readahead can change the number of bytes charged. The host can cache the backing disk, so physical SSD latency is unknown.
* The reader then checked every key and every value byte to warm the cache. It issued 1,500,000 random gets with one thread and 1,000,000 per thread with six threads, checking length and tag on each hit. Each warm interval required zero additional `read_bytes`. Reported ns/get divides elapsed wall time by total operations. At six threads it measures reciprocal aggregate throughput.

Each cell gives the median of seven runs and [minimum–maximum]. Change compares medians against `7ff596da`. Lower is better for elapsed time and space. The count and bytes of reads with I/O describe the cold sample.

**Result.** Median warm get times stayed within 5% at both widths and thread counts. The largest median increase was 2.41% for one thread reading 200 bytes. For gets with guest disk I/O, the median of the run averages rose 13.70% at 200 bytes and 7.09% at 4 KiB. The compacted mblock data file grew 0.11% and 0.10%, respectively.

**Write cost.** With 4 KiB values, loading used 46.0% more CPU and full compaction used 3.26 times as much CPU. Full compaction elapsed time rose from 950 to 1,524 ms, despite 22.63% fewer guest bytes written. With 200-byte values, compaction used 27.0% more CPU but finished sooner at the median. The scheduler can choose different intermediate merges on identical input. The ranges overlap for compaction wall time at both sizes. These figures describe whole operations and cannot isolate the cost of the CRC alone.

The activity check flagged one pair during the second 4 KiB series. I reran that pair in full. Its numbers are included with the excluded runs. No timing was excluded based on its result.

### 200-byte values

| Measure | 7ff596da | 9741c203 | Change |
|---|---:|---:|---:|
| 1 thread, ns/get | 339.67 [333.1–345.42] | 347.84 [338.91–393.14] | +2.41% |
| 6 threads, wall ns/get | 100.56 [97.9–105.79] | 102.01 [95.42–104.99] | +1.44% |
| Reads with I/O, ns/get | 53,118.7 [51,044.7–79,929.2] | 60,395.6 [48,381.2–84,499.6] | +13.70% |
| Reads with I/O, count | 3,510 [3,510–3,510] | 3,510 [3,510–3,510] | +0.00% |
| Guest bytes read on those gets | 19,673,088 [19,673,088–19,673,088] | 19,730,432 [19,730,432–19,730,432] | +0.29% |
| Load, elapsed ms | 3,735.809 [3,695.071–3,816.235] | 3,742.992 [3,657.866–3,787.258] | +0.19% |
| Load, CPU ms | 823.086 [716.493–845.945] | 824.042 [804.611–846.266] | +0.12% |
| Load, bytes written | 115,859,456 [115,847,168–115,904,512] | 116,117,504 [116,109,312–116,129,792] | +0.22% |
| Load, fdatasync calls | 53 [53–53] | 53 [53–53] | +0.00% |
| Load, KVDB bytes on disk | 285,323,264 [285,323,264–285,323,264] | 285,585,408 [285,585,408–285,585,408] | +0.09% |
| Load, mblock data file bytes | 115,412,992 [115,412,992–115,412,992] | 115,675,136 [115,675,136–115,675,136] | +0.23% |
| Full compaction, elapsed ms | 1,055.554 [682.574–1,403.604] | 770.536 [757.059–1,377.511] | -27.00% |
| Full compaction, CPU ms | 369.902 [340.891–529.91] | 469.737 [466.367–482.282] | +26.99% |
| Full compaction, bytes written | 366,395,392 [309,010,432–595,894,272] | 201,670,656 [201,670,656–201,682,944] | -44.96% |
| Full compaction, fdatasync calls | 100 [100–100] | 84 [84–84] | -16.00% |
| Full compaction, KVDB bytes on disk | 227,241,984 [227,241,984–227,241,984] | 227,307,520 [227,307,520–227,307,520] | +0.03% |
| Full compaction, mblock data file bytes | 57,327,616 [57,327,616–57,327,616] | 57,393,152 [57,393,152–57,393,152] | +0.11% |

### 4,096-byte values

| Measure | 7ff596da | 9741c203 | Change |
|---|---:|---:|---:|
| 1 thread, ns/get | 853.09 [836.5–875.59] | 849.13 [845.2–871.55] | -0.46% |
| 6 threads, wall ns/get | 312.37 [310.46–334.6] | 312.24 [311.22–313.84] | -0.04% |
| Reads with I/O, ns/get | 42,966.0 [40,047.5–44,911.1] | 46,011.1 [45,239.2–49,393.1] | +7.09% |
| Reads with I/O, count | 3,975 [3,975–3,975] | 3,975 [3,975–3,975] | +0.00% |
| Guest bytes read on those gets | 17,494,016 [17,494,016–17,494,016] | 17,723,392 [17,723,392–17,723,392] | +1.31% |
| Load, elapsed ms | 8,072.436 [8,010.516–8,148.837] | 7,958.228 [7,912.969–8,036.989] | -1.41% |
| Load, CPU ms | 796.508 [773.67–826.704] | 1,162.792 [1,124.644–1,185.185] | +45.99% |
| Load, bytes written | 540,856,320 [540,852,224–540,868,608] | 541,532,160 [541,532,160–541,544,448] | +0.12% |
| Load, fdatasync calls | 69 [69–69] | 69 [69–69] | +0.00% |
| Load, KVDB bytes on disk | 710,193,152 [710,193,152–710,193,152] | 710,914,048 [710,914,048–710,914,048] | +0.10% |
| Load, mblock data file bytes | 540,282,880 [540,282,880–540,282,880] | 541,003,776 [541,003,776–541,003,776] | +0.13% |
| Full compaction, elapsed ms | 950.131 [751.035–1,471.199] | 1,523.565 [1,163.982–1,546.64] | +60.35% |
| Full compaction, CPU ms | 229.101 [216.159–315.868] | 746.281 [727.026–751.751] | +225.74% |
| Full compaction, bytes written | 742,768,640 [742,764,544–1,012,609,024] | 574,652,416 [574,652,416–574,656,512] | -22.63% |
| Full compaction, fdatasync calls | 111 [111–111] | 97 [97–127] | -12.61% |
| Full compaction, KVDB bytes on disk | 439,648,256 [439,648,256–439,648,256] | 439,922,688 [439,922,688–439,922,688] | +0.06% |
| Full compaction, mblock data file bytes | 269,733,888 [269,733,888–269,733,888] | 270,008,320 [270,008,320–270,008,320] | +0.10% |

### Why some 4 KiB compactions synced more often

In the seven trace pairs, each load had the same sync count on both revisions. The median full compaction count fell from 100 to 84 at 200 bytes and from 111 to 97 at 4 KiB. In three 4 KiB pairs the branch exceeded 111 (119, 119, 127). A second diagnostic traced file names and enabled final compaction statistics. The four fresh databases each logged 16 zero-copy spills. **Every traced sync in that diagnostic went to `mblock-meta-1`.**

| Revision | Value blocks allocated by each key/value compaction, in job order | Metadata syncs |
|---|---|---:|
| 7ff596da | 3, 4, 5, 9 | 111 |
| 9741c203 | 3, 4, 9 | 97 |
| 9741c203 | 3, 4, 9, 9 | 119 |
| 9741c203 | 3, 4, 9, 9 | 119 |

The scheduler can merge different groups of inputs while the spills finish. Each intervening output has one header block and one key block in addition to its value blocks. Commit and subsequent deletion each sync metadata (`lib/mpool/lib/mblock_fset.c:669–717`). Relative to 97 calls, the extra five-value-block output adds 2 × (5 + 2) = 14 calls. The extra nine-value-block output adds 2 × (9 + 2) = 22. The counts match 111 and 119 exactly. The aggregate trace that recorded 127 has no job log, so its precise breakdown is unknown. The branch seals the output list before committing blocks (`lib/cn/cn.c:388–422`). I found no evidence of an additional sync per checksum table. I left the checks and scheduler unchanged.

<details>
<summary>Diagnostic commands and counts</summary>

With the same driver and flags below, the diagnostic changed only logging and the scheduler debug mask. Use `rev` in order `old new new new`, each time with a fresh empty `home`, and set `S`, `B` and library paths as in the release build.

```sh
sed -e 's/"logging.enabled=false"/"logging.destination=stderr","logging.level=7"/' \
    -e 's/hse_init(nullptr,2/hse_init(nullptr,3/' \
    -e 's/"csched_full_compact=true"/"csched_full_compact=true","csched_debug_mask=4"/' \
    -e 's/hse_kvdb_open(home,2/hse_kvdb_open(home,3/' "$W/cost.cpp" > explain.cpp
g++ -std=c++20 -O2 -pthread -I"$S/include" -I"$B/include" explain.cpp -L"$B/lib" -Wl,-rpath,"$B/lib" -Wl,-rpath-link,"$LD_LIBRARY_PATH" -lhse-3 -o "$B/explain"
LD_PRELOAD="$mi" "$B/cost" load "$home" 4096
strace -f -yy --seccomp-bpf -e trace=fdatasync -o syncs.log env LD_PRELOAD="$mi" "$B/explain" compact "$home" 4096 2>debug.log
grep -c 'fdatasync(' syncs.log
grep 'fdatasync(' syncs.log | sed -E 's@.*/([^>]+)>.*@\1@' | sort | uniq -c
grep 'type=final' debug.log
```

```text
111
    111 mblock-meta-1
97
     97 mblock-meta-1
119
    119 mblock-meta-1
119
    119 mblock-meta-1
```

</details>

<details>
<summary>Raw results for all seven pairs</summary>

Joined by run, value length and revision. Only call counts come from the separate trace pass. The first 4 KiB timing series is retained separately below.

```csv
run,bytes,rev,one_ns,six_ns,io_ns,io_gets,read,load_wall_ms,load_cpu_ms,load_written,load_calls,load_allocated,load_mblock,compact_wall_ms,compact_cpu_ms,compact_written,compact_calls,compact_allocated,compact_mblock
1,200,old,340.21,105.79,53118.7,3510,19673088,3726.849,823.086,115900416,53,285323264,115412992,1403.604,393.03,366395392,100,227241984,57327616
1,200,new,338.91,99.27,60395.6,3510,19730432,3771.158,831.991,116129792,53,285585408,115675136,768.772,468.274,201670656,84,227307520,57393152
2,200,old,339.67,97.9,52502.1,3510,19673088,3807.567,845.945,115863552,53,285323264,115412992,1050.137,375.483,366399488,100,227241984,57327616
2,200,new,347.84,99.31,48381.2,3510,19730432,3787.258,820.798,116117504,53,285585408,115675136,757.059,468.831,201670656,84,227307520,57393152
3,200,old,336.87,99.99,52865.6,3510,19673088,3816.235,819.396,115847168,53,285323264,115412992,682.574,369.902,366395392,100,227241984,57327616
3,200,new,362.72,95.42,55525.1,3510,19730432,3757.426,846.266,116109312,53,285585408,115675136,1372.598,482.282,201682944,84,227307520,57393152
4,200,old,345.42,98.81,79929.2,3510,19673088,3735.809,716.493,115904512,53,285323264,115412992,1367.692,344.865,309051392,100,227241984,57327616
4,200,new,346.37,102.01,84299.6,3510,19730432,3742.992,830.367,116121600,53,285585408,115675136,767.778,469.737,201674752,84,227307520,57393152
5,200,old,334.55,102.08,51044.7,3510,19673088,3759.315,835.016,115855360,53,285323264,115412992,1055.554,529.91,595894272,100,227241984,57327616
5,200,new,370.76,102.91,83729.2,3510,19730432,3734.968,815.817,116117504,53,285585408,115675136,770.536,466.367,201670656,84,227307520,57393152
6,200,old,344.75,102.51,53721.4,3510,19673088,3709.165,830.029,115851264,53,285323264,115412992,1055.015,340.891,309010432,100,227241984,57327616
6,200,new,393.14,104.99,84499.6,3510,19730432,3657.866,804.611,116129792,53,285585408,115675136,1172.559,471.82,201678848,84,227307520,57393152
7,200,old,333.1,100.56,79565.3,3510,19673088,3695.071,750.784,115859456,53,285323264,115412992,1063.474,350.155,309018624,100,227241984,57327616
7,200,new,345.16,103.39,49836.5,3510,19730432,3723.634,824.042,116117504,53,285585408,115675136,1377.511,476.273,201670656,84,227307520,57393152
1,4096,old,853.09,310.46,40653.2,3975,17494016,8148.837,798.092,540864512,69,710193152,540282880,890.428,217.006,742768640,111,439648256,269733888
1,4096,new,859.0,312.3,45239.2,3975,17723392,8036.989,1124.644,541536256,69,710914048,541003776,1546.64,746.281,574652416,97,439922688,270008320
2,4096,old,858.25,312.37,41432.2,3975,17494016,8042.245,773.67,540852224,69,710193152,540282880,885.576,216.159,742764544,111,439648256,269733888
2,4096,new,871.55,311.74,46709.1,3975,17723392,7960.803,1167.848,541532160,69,710914048,541003776,1508.254,737.65,574652416,97,439922688,270008320
3,4096,old,875.59,315.07,43708.9,3975,17494016,8071.522,814.461,540856320,69,710193152,540282880,751.035,221.278,742768640,111,439648256,269733888
3,4096,new,845.2,311.89,45741.5,3975,17723392,7937.813,1162.792,541532160,69,710914048,541003776,1508.603,734.21,574652416,119,439922688,270008320
4,4096,old,836.5,312.36,42966.0,3975,17494016,8072.436,796.508,540868608,69,710193152,540282880,1471.199,238.377,742764544,111,439648256,269733888
4,4096,new,849.13,313.26,46011.1,3975,17723392,7912.969,1181.852,541544448,69,710914048,541003776,1163.982,727.026,574652416,119,439922688,270008320
5,4096,old,870.09,317.05,40047.5,3975,17494016,8142.308,826.704,540856320,69,710193152,540282880,950.131,315.868,1012609024,111,439648256,269733888
5,4096,new,846.87,311.22,45778.2,3975,17723392,7958.228,1162.017,541532160,69,710914048,541003776,1525.231,751.537,574652416,97,439922688,270008320
6,4096,old,847.02,334.6,44911.1,3975,17494016,8010.516,789.371,540864512,69,710193152,540282880,1376.918,229.101,742768640,111,439648256,269733888
6,4096,new,858.77,313.84,48392.1,3975,17723392,7974.329,1185.185,541532160,69,710914048,541003776,1523.565,751.751,574652416,97,439922688,270008320
7,4096,old,846.72,311.67,44255.0,3975,17494016,8104.555,792.171,540852224,69,710193152,540282880,1373.073,256.913,843902976,111,439648256,269733888
7,4096,new,846.97,312.24,49393.1,3975,17723392,7948.047,1131.196,541532160,69,710914048,541003776,1544.417,748.585,574656512,127,439922688,270008320
```

Initial 4 KiB timings with background activity, excluded from the medians above. Identical columns, with counts from the one trace pass.

```csv
run,bytes,rev,one_ns,six_ns,io_ns,io_gets,read,load_wall_ms,load_cpu_ms,load_written,load_calls,load_allocated,load_mblock,compact_wall_ms,compact_cpu_ms,compact_written,compact_calls,compact_allocated,compact_mblock
1,4096,old,843.51,313.83,46235.9,3975,17494016,8070.532,758.749,540807168,69,710193152,540282880,1412.012,250.731,742768640,111,439648256,269733888
1,4096,new,856.16,334.16,61493.8,3975,17723392,7915.67,1182.809,541523968,69,710914048,541003776,1553.989,763.932,574644224,97,439922688,270008320
2,4096,old,855.55,313.27,43845.4,3975,17494016,8109.83,828.933,540839936,69,710193152,540282880,1395.571,237.902,742805504,111,439648256,269733888
2,4096,new,838.45,308.71,50141.0,3975,17723392,7928.627,1028.418,541528064,69,710914048,541003776,1548.029,744.744,574652416,97,439922688,270008320
3,4096,old,842.62,311.42,42276.1,3975,17494016,8120.723,778.077,540860416,69,710193152,540282880,1456.202,238.644,742793216,111,439648256,269733888
3,4096,new,950.26,319.21,46715.1,3975,17723392,7937.65,1136.594,541532160,69,710914048,541003776,1526.739,732.318,574656512,119,439922688,270008320
4,4096,old,834.54,316.05,41670.2,3975,17494016,7950.461,671.799,540860416,69,710193152,540282880,881.161,236.108,742785024,111,439648256,269733888
4,4096,new,847.82,315.62,38428.8,3975,17723392,7964.577,1078.201,541536256,69,710914048,541003776,1568.35,750.697,574656512,119,439922688,270008320
5,4096,old,835.53,311.86,43544.1,3975,17494016,7889.41,647.662,540807168,69,710193152,540282880,1372.763,198.625,574083072,111,439648256,269733888
5,4096,new,850.35,314.36,44261.8,3975,17723392,7965.032,1009.709,541532160,69,710914048,541003776,1224.313,741.821,574656512,97,439922688,270008320
6,4096,old,838.85,313.86,40218.1,3975,17494016,8139.934,765.139,540807168,69,710193152,540282880,1069.625,271.55,843923456,111,439648256,269733888
6,4096,new,857.5,317.35,47267.4,3975,17723392,7972.26,1171.782,541528064,69,710914048,541003776,1552.78,755.163,574656512,97,439922688,270008320
7,4096,old,855.62,311.82,42478.4,3975,17494016,8073.514,795.729,540811264,69,710193152,540282880,1470.548,243.918,742772736,111,439648256,269733888
7,4096,new,845.0,328.3,42488.1,3975,17723392,8004.131,1157.492,541532160,69,710914048,541003776,1236.351,766.25,574656512,127,439922688,270008320
```

Repeat pairs flagged for competing host activity and excluded before computing medians

```csv
pass,run,bytes,rev,stage,wall_ms,cpu_ms,written,allocated,mblock,calls,io_gets,read,io_ns,one_ns,six_ns
interference,7,4096,old,load,8122.244,910.098,540864512,710193152,540282880,,,,,,
interference,7,4096,old,compact,1416.631,231.456,742772736,439648256,269733888,,,,,,
interference,7,4096,old,read,,,,,,,3975,17494016,44912.4,857.14,313.46
interference,7,4096,new,load,7994.614,1137.722,541536256,710914048,541003776,,,,,,
interference,7,4096,new,compact,1234.818,734.379,574652416,439922688,270008320,,,,,,
interference,7,4096,new,read,,,,,,,3975,17723392,45326.3,852.73,332.35
```

Terminal records from each pass

```text
$ python3 "$W/run.py" 7 trace
trace,7,4096,new,load,,,,,,69,,,,,
trace,7,4096,new,compact,,,,,,127,,,,,
$ python3 "$W/run.py" 7 timed
timed,7,4096,new,compact,1236.351,766.250,574656512,439922688,270008320,,,,,,
timed,7,4096,new,read,,,,,,,3975,17723392,42488.1,845.00,328.30
$ python3 "$W/retry.py"
timed,7,4096,new,compact,1544.417,748.585,574656512,439922688,270008320,,,,,,
timed,7,4096,new,read,,,,,,,3975,17723392,49393.1,846.97,312.24
```

</details>

<details>
<summary>Reproduction commands and driver</summary>

Use the source exports of the two clean revisions, each from its own worktree. The following uses the same prerequisites as the Linux checks above. Set `D` to a fresh directory on the disk under test, `W` to the directory holding the driver files below, and `mi` to the mimalloc shared library. The two names in the output are `old` for `7ff596da` and `new` for `9741c203`.

```sh
git worktree add --detach "$W/hse-old" 7ff596da
mkdir -p "$D/src-old" "$D/src-new"
git -C "$W/hse-old" archive 7ff596da | tar -x -C "$D/src-old"
git archive 9741c203 | tar -x -C "$D/src-new"
export mi LIBRARY_PATH="$bsd/lib" MAKEFLAGS=-j6
for rev in old new; do
    S="$D/src-$rev"
    B="$D/hse-$rev"
    cd "$S"
    export C_INCLUDE_PATH="$S/subprojects/libbsd-0.9.0/include"
    export LD_LIBRARY_PATH="$B/subprojects/userspace-rcu-0.10.3/dist/opt/hse/lib"
    CC=gcc meson setup "$B" "$PWD" --buildtype=release -Dcli=false -Dtools=disabled -Dbindings=none -Ddocs=disabled -Dpmem=disabled -Dio-uring=enabled -Dtests=false -Dc_args="-include sys/sysinfo.h"
    ninja -C "$B" -j6 -k0
    g++ -std=c++20 -O2 -pthread -I"$S/include" -I"$B/include" "$W/cost.cpp" -L"$B/lib" -Wl,-rpath,"$B/lib" -Wl,-rpath-link,"$LD_LIBRARY_PATH" -lhse-3 -o "$B/cost"
    LD_PRELOAD="$mi" ldd "$B/cost" | grep -E 'mimalloc|libhse|not found'
done
cd "$D"
python3 "$W/run.py" 7 trace
python3 "$W/run.py" 7 timed
```

The release builds ended at `[154/154] Linking target lib/libhse-3.so.3.1.0` and `[157/157] Linking target lib/libhse-3.so.3.1.0`. Both driver links resolved the matching libhse and shared mimalloc. The guest lacked strace. The first package download into a private directory gave `Permission denied`, and the stale package index gave `404` for 7.0. Refreshing the guest index and downloading with `pacman -Syw --noconfirm strace` passed package validation. The extracted executable reported `strace -- version 7.4`.

`cost.cpp`

```cpp
#include <hse/hse.h>
#include <hse/experimental.h>
#include <hse/flags.h>
#include <barrier>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <endian.h>
#include <fstream>
#include <random>
#include <thread>
#include <vector>
using namespace std;
using Clock = chrono::steady_clock;
static double ns(Clock::time_point start) {
    return chrono::duration<double,nano>(Clock::now()-start).count();
}
static void check(hse_err_t e) {
    if (e) { char msg[512]; hse_strerror(e,msg,sizeof msg); fprintf(stderr,"%s\n",msg); exit(1); }
}
static uint64_t io(const char *field) {
    ifstream f("/proc/self/io");
    string key; uint64_t value;
    while (f >> key >> value) if (key == field) return value;
    abort();
}
static double cpu() {
    timespec t; clock_gettime(CLOCK_PROCESS_CPUTIME_ID,&t);
    return t.tv_sec*1000. + t.tv_nsec*1e-6;
}
int main(int argc, char **argv) {
    if (argc != 4) return 1;
    Dl_info info;
    if (!dladdr((void *)malloc,&info) || !strstr(info.dli_fname,"mimalloc")) abort();
    string phase=argv[1];
    const char *home=argv[2];
    int len=atoi(argv[3]), n=len==200 ? 262144 : 65536;
    bool load=phase=="load", compact=phase=="compact";
    const char *init[]={"rest.enabled=false","logging.enabled=false"};
    const char *create[]={"storage.capacity.file.count=1"};
    const char *open[]={"durability.enabled=false","csched_full_compact=true"};
    const char *hold[]={"cn_maint_disable=true","cn_mcache_vmax=8192"};
    hse_kvdb *db; hse_kvs *kvs;
    char data[4096]; mt19937 rng(123);
    for (auto& c:data) c=rng()>>24;
    auto writes=io("write_bytes:");
    auto start=Clock::now(); double base=cpu();
    check(hse_init(nullptr,2,init));
    if (load) check(hse_kvdb_create(home,1,create));
    check(hse_kvdb_open(home,2,open,&db));
    if (load) check(hse_kvdb_kvs_create(db,"rows",0,nullptr));
    check(hse_kvdb_kvs_open(db,"rows",compact?0:(load?1:2),hold,&kvs));
    if (load) {
        for (int g=0;g<2;++g) for (int stripe=0;stripe<8;++stripe) {
            for (int i=stripe;i<n;i+=8) {
                auto key=htobe64(uint64_t(i));
                uint64_t tag=g*n+i; memcpy(data,&tag,8);
                check(hse_kvs_put(kvs,HSE_KVS_PUT_VCOMP_OFF,nullptr,&key,8,data,len));
            }
            check(hse_kvdb_sync(db,0));
        }
    } else if (compact) {
        check(hse_kvdb_compact(db,HSE_KVDB_COMPACT_FULL));
        for (;;) {
            hse_kvdb_compact_status s{};
            check(hse_kvdb_compact_status_get(db,&s));
            if (s.kvcs_canceled || ns(start)>120e9) abort();
            if (!s.kvcs_active) break;
            this_thread::sleep_for(chrono::milliseconds(1));
        }
    } else {
        auto get=[&](int i, bool all=false) {
            char out[4096]; size_t got; bool found; auto key=htobe64(uint64_t(i));
            check(hse_kvs_get(kvs,0,nullptr,&key,8,&found,out,len,&got));
            uint64_t tag; memcpy(&tag,out,8);
            if (!found || got!=size_t(len) || tag!=uint64_t(n+i) ||
                (all && memcmp(out+8,data+8,len-8))) abort();
        };
        uint64_t bytes=0; double elapsed=0; int misses=0;
        for (int j=0;j<4096;j++) {
            int i=rng()&(n-1);
            auto before=io("read_bytes:");
            auto t=Clock::now(); get(i); auto dt=ns(t);
            auto delta=io("read_bytes:")-before;
            if (delta) { bytes+=delta; elapsed+=dt; misses++; }
        }
        if (!misses) abort();
        printf("%d,%lu,%.1f",misses,bytes,elapsed/misses);
        for (int i=0;i<n;++i) get(i,true);
        for (int nt:{1,6}) {
            int count=nt==1?1500000:1000000;
            vector<thread> workers;
            barrier ready(nt+1);
            for (int k=0;k<nt;++k) workers.emplace_back([&,k] {
                mt19937 keys(42+k);
                ready.arrive_and_wait();
                for (int i=0;i<count;++i) get(keys()&(n-1));
            });
            auto before=io("read_bytes:");
            auto t=Clock::now();
            ready.arrive_and_wait();
            for (auto& w:workers) w.join();
            auto dt=ns(t);
            if (io("read_bytes:")!=before) abort();
            printf(",%.2f",dt/(nt*count));
        }
        puts("");
    }
    check(hse_kvdb_kvs_close(kvs)); check(hse_kvdb_close(db)); hse_fini();
    if (load || compact)
        printf("%.3f,%.3f,%lu\n",ns(start)/1e6,cpu()-base,io("write_bytes:")-writes);
}
```

`run.py`

```python
import os, pathlib, subprocess, sys, tempfile
from pathlib import Path
root = Path.cwd()
print("pass,run,bytes,rev,stage,wall_ms,cpu_ms,written,allocated,mblock,calls,io_gets,read,io_ns,one_ns,six_ns", flush=True)
for mode in sys.argv[2:]:
    for size in (200,4096):
        for i in range(1,int(sys.argv[1])+1):
            for rev in ("old","new"):
                b = root / ("hse-" + rev)
                with tempfile.TemporaryDirectory(dir=root) as folder:
                    db = Path(folder)
                    for phase in ("load","compact","read"):
                        cmd = ["env","LD_PRELOAD="+os.environ["mi"],
                               "LD_LIBRARY_PATH="+str(b/"subprojects/userspace-rcu-0.10.3/dist/opt/hse/lib"),
                               str(b/"cost"),phase,folder,str(size)]
                        if mode == "trace":
                            if phase == "read":
                                break
                            trace = root/"sync.log"
                            cmd = ["strace","-c","-f","--seccomp-bpf","-e","trace=fdatasync","-o",str(trace)] + cmd
                        if phase == "read":
                            for p in db.rglob("mblock-data-*"):
                                with p.open("rb") as f:
                                    os.posix_fadvise(f.fileno(),0,0,os.POSIX_FADV_DONTNEED)
                        result = subprocess.check_output(cmd,text=True,timeout=180).strip()
                        if phase == "read":
                            row = ",,,,,," + result
                        elif mode == "trace":
                            line, = [s.split() for s in trace.read_text().splitlines() if s.endswith("fdatasync")]
                            assert len(line)==5, line
                            row = ",,,,," + line[3] + ",,,,,"
                        else:
                            disk = sum(p.stat().st_blocks*512 for p in [db,*db.rglob("*")])
                            data = sum(p.stat().st_blocks*512 for p in db.rglob("mblock-data-*"))
                            row = f"{result},{disk},{data},,,,,,"
                        print(mode,i,size,rev,phase,row,sep=",",flush=True)
```

`retry.py` for the 4 KiB repeat. The host creates `busy` beside this file before starting. Every four seconds it checks the container inventory and host processes. It updates that file on an extra container or after two consecutive samples with a non-VM process at or above half a core.

```python
import os,subprocess,time
from pathlib import Path
root=Path(__file__).parent
runner=(root/"run.py").read_text().replace("for size in (200,4096):","for size in (4096,):")
busy=root/"busy"
print("pass,run,bytes,rev,stage,wall_ms,cpu_ms,written,allocated,mblock,calls,io_gets,read,io_ns,one_ns,six_ns",flush=True)
start=time.time()
def recent():
    return time.time()-busy.stat().st_mtime < 14
n=0
while n<7:
    while recent():
        time.sleep(3)
        if time.time()-start>1200: raise RuntimeError("busy")
    t=busy.stat().st_mtime
    print(time.strftime("%T"),"start",n+1,flush=True)
    result=subprocess.check_output(["python3","-c",runner,"1","timed"],text=True)
    clean=t==busy.stat().st_mtime
    tag="timed" if clean else "interference"
    for line in result.splitlines()[1:]:
        print(line.replace("timed,1,",f"{tag},{n+1},"),flush=True)
    if clean: n+=1
    if time.time()-start>1200: break
```

</details>

## packed value recovery limits · 2027-01-01

An offline array model reproduced the observed packed layout. Six pages
intersected 47 rows, including 21,480 bytes from 41 other values. With six
independent 4 KiB parity pages the model recovered all 20,001 values,
including the six targets. It cannot identify precisely which six rows
should return errors when only page failures are known. Modeled metadata
and redundancy cost 0.307% of this block versus 0.102% for its checksum
table. This exceeds the approximate space target. Legacy offsets worked
in memory. No stored format, production code or hardware changed.

## Mapping large page counts · 2027-01-01

On HSE `33fa2d38`, the checksum table test already fills and reads the largest table. A separate offline test of `mblk_mmap()` with assertions disabled found three failures in six synthetic property sets. All counts below use 4 KiB pages. The fixture supplies the allocation and write lengths and assigns the table position to the real property field in the same way as the writer. It substitutes the mapping operations and never opens a database.

| Allocated / written | Descriptor returned | Table pages observed / expected |
| --- | --- | --- |
| 8184 / 8184 | 8184 / 8184 | 8 / 8 |
| 65472 / 65472 | 65472 / 65472 | 64 / 64 |
| 65536 / 65472 | 0 / 65472 | 64 / 64 |
| 65535 / 65535 | 65535 / 65535 | 65 / 65 |
| 65536 / 65536 | 0 / 0 | 0 / 65 |
| 261888 / 261888 | 65280 / 65280 | 64 / 256 |

Preallocating 256 MiB can require 65,536 allocation pages even when the written pages and table fit. The descriptor's 16-bit lengths date to `1b9fede9` (2022-10-24). The 16-bit checksum table position was added in `8ff27ebc` (2026-12-27). Widening only the descriptor would leave the table position unresolved. Large-block support remains unverified through the storage path. No format or production change was made.

An expanded test compared twelve mappings. Eight failed on the control.
Widening both in-memory lengths and refusing a table inside the written
data passed all twelve with and without assertions. The check allowed
a later table for shortened blocks. It did not exercise actual disk I/O.

The persistent first-page field is still 16 bits. Deriving it from
current length is ambiguous after a tail punch. A sweep across 261,633
page-aligned sizes showed the first unrepresentable data length at
65,601 total pages. At 1 GiB a cap of 65,535 data pages would leave
196,353 usable pages unavailable. Withhold the mapping patch pending
a compatible writer and recovery solution. No layout or capacity change.

## Real preallocated blocks on XFS · 2027-01-02

The allocation count can be fixed independently of the writer's table
position. A preallocated 256 MiB mblock needs 65,536 allocation pages,
even with just two data pages and a representable table. The original
asserting build stopped at kvs_mblk_desc.c:102. The release test read
zero bytes of allocation instead of 268,435,456. Widen only alen_pages
in the internal descriptor. The regression checks the allocation and
written lengths, mapped content and damage behavior with checksums both
enabled and disabled. All nine cases in cn_mblock_test then passed with
and without assertions.

The separate sparse-file test expected the filesystem to refuse
SSIZE_MAX. XFS accepted that size with zero blocks allocated. Limiting
the file size in the test process provoked a real EFBIG. Restore the
original limit and signal disposition before checking the error and the
removal of the failed file. All six io_sync_test cases passed.

Linux x86_64 7.4.0-6-cachyos-server, XFS, 4 KiB pages, GCC 16.2.1,
Meson 1.13.1, pinned subprojects from the wrap cache and mimalloc 3.5.1.
Run from the parent of src with mi pointing to the absolute path of
libmimalloc.so. Scratch and source were unprivileged.

~~~sh
export HSE_TEST_RUNNER_DIR="$PWD/final-tests"
mkdir -p "$HSE_TEST_RUNNER_DIR"
OPTS="-Dcli=false -Dtools=disabled -Dbindings=none -Ddocs=disabled -Dpmem=disabled -Dio-uring=enabled -Dtests=true"
CC=gcc meson setup b src --buildtype=debugoptimized $OPTS -Dc_args="-include sys/sysinfo.h" --wrap-mode=nodownload
ninja -C b -j8
meson test -C b --no-rebuild --wrapper "env LD_PRELOAD=$mi MIMALLOC_SHOW_STATS=1" --verbose io_sync_test cn_mblock_test
# Ok 2, Fail 0
CC=gcc meson setup r src --buildtype=release $OPTS -Dc_args="-include sys/sysinfo.h" --wrap-mode=nodownload
ninja -C r -j4 tests/unit/cn_mblock_test
meson test -C r --no-rebuild --wrapper "env LD_PRELOAD=$mi MIMALLOC_SHOW_STATS=1" --verbose cn_mblock_test
# Ok 1, Fail 0
meson test -C b --no-rebuild --wrapper "env LD_PRELOAD=$mi" --no-suite unit --num-processes 3
# Ok 24, Fail 0
meson test -C b --no-rebuild --wrapper "env LD_PRELOAD=$mi" --suite unit --num-processes 4
# Ok 101, Fail 0
~~~

Before fixing the size test the unit run passed 100 of 101. The first
functional run passed 23 of 24. In read_model_test.nodes1 the scheduler
asserted that the leaf allocation was nonnegative at csched_sp3.c:1038.
The isolated unmodified control passed and the final full run passed.
The size-test change touches another executable. The initial accounting
failure remains unexplained. No scheduler change is included.

The 16-bit written length and on-disk checksum position remain separate
limits. No change to the file format, writer or recovery, and no claim
of general large-block support. Isolation of damaged rows in a shared
page and the earlier hardware and performance gaps remain open.
