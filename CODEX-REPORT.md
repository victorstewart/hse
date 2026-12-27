# Damage handling

**Partly done.** Source and tests are ready for Linux review. No claim of a passing build, recovery or measured performance.

Branch `codex/hse-damage`, base `8ff27ebc14ae1ce70a5023cedb0f6bed2117ac00`, last implementation `a85adf17`. Comparison point `7ff596da`. Work was on a shared ARM Mac. The required Linux guest was occupied throughout the changes. There was no isolated drive, idle benchmark machine or disposable loop-device host. No Linux kernel, device, filesystem, allocator or compiler result is available.

## Steps

1. **Partial**, `820d4aea`. Classify EIO and EBADMSG as errors, retain all wrong-data checks. In `lib/cn/kvset.c:2558–2562,2594–2600` a failed buffer read passes its status to `mblk_check_buf`. At `lib/cn/kvs_mblk_desc.c:464–479,323–326` a direct reread can succeed. After a successful merge, the next round may lack input (`lib/cn/csched_sp3_work.c:781` at base). This explains the early exit by code trace only. Each fault index now starts with identical fresh ingests. Both bounds and post-failure verification remain. The two test regressions trace to `8ff27ebc` on 2026-12-27, which introduced EBADMSG and rereads. The exact failing submission was not observed.
2. **Partial**, `bd26f5f6`. Damage in key compaction, key/value compaction and split avoids the global health error. The tree lock protects a ten-minute leaf deadline. Scheduler work still proceeds for promised splits and joins. Spill errors stay fatal. Unsupported spoil becomes EBADMSG. The earlier general health path predates this change. The damaging interaction with EBADMSG and the unsupported-spoil case first appear at `8ff27ebc` on 2026-12-27. A test injects EBADMSG at split, checks the pause, reads, writes and syncs. Real damaged leaf scheduling remains unverified.
3. **Implemented, unrun**, `5edb7e29`. Public counters read the five existing per-pool atomics. A combined counter samples logs at 1–100 and multiples of 1024. The registry remembers 256 media pages, so a displaced page can count again. Memory errors count each observation. A poll can straddle increments. These are the semantics of `lib/mpool/lib/damage.c:57–122` and `damage.h:16` at base. Retain bounded storage and document this qualification unless lifetime uniqueness is required.
4. **Partial**, `ef016119`. Added table boundaries, damage counts across reopen, mapped verification and forced cache expiry, disabled checksums, retry and loss decisions, private pages and rollover, clone and punch coverage. The functional fixture alters its own closed files, with separate value, table, key and footer cases. It assumes default block size, one capacity file, a recognizable literal prefix and independent ingests. Footer damage can prevent opening the store (`lib/cn/vblock_reader.c`), so this case checks refusal at open. It cannot run row operations in that state. The key case exercises file damage separately from the injected split. No real damage result yet.
5. **Skipped.** The shared computer cannot be used for destructive filesystem tests. No mounts, loop devices or external media were used.

| Filesystem | Comparison build | Candidate damaged rows | Intact control | Post-merge writes |
|---|---|---|---|---|
| Btrfs | unrun | unrun | unrun | unrun |
| Btrfs without copy-on-write | unrun | unrun | unrun | unrun |
| XFS | unrun | unrun | unrun | unrun |

6. **Partial**, `a85adf17`. The standalone two-build driver loads each library in a separate child, checks both version orders, replaces an existing key, and verifies all synced rows and candidate damage counters. It requests 25 writer interruptions and 25 interruptions after seeing active full compaction, with seeded delays. A sampled active status cannot guarantee the exact instruction interrupted. No runs, kills, upgrades or downgrades performed. Pending command in a fresh writable scratch directory on a local Linux filesystem:

```sh
python3 "$SOURCE/tests/functional/damage_recovery.py" "$OLD_LIBRARY" "$NEW_LIBRARY"
```

7. **Blocked.** Zero paired runs. For both builds the one-thread and per-core warm gets at 200 and 4096 bytes, cold gets, load and full compaction wall and CPU time, bytes written, fdatasync counts and space used are all unknown. No medians, spread or basis for the 5% decision. Run at least five alternating pairs on an idle drive before deciding on optimization.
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

The index arithmetic is a check of the test inputs only. Neither the 101 unit nor 23 original functional tests ran at the starting, comparison or candidate revisions. No measured base failures. No format-version, checksum algorithm, metadata or WAL changes. No changes beyond the requested work.

## Open risks

Keep the agreed verification window and table fallback for now. A damaged table can also hide a deliberately spoiled checksum, so the combination needs a separate policy for preserving loss markers. The descriptor stores page counts in 16 bits (`lib/cn/kvs_mblk_desc.h:81–82`) and checks narrowing with assertions (`kvs_mblk_desc.c:93–104`). Check large configured blocks separately before relying on the maximum-size arithmetic test as end-to-end coverage.

## Second reading

A fresh reviewer identified two coverage gaps introduced in the tests on 2026-12-27. Both are addressed in `3ab07b60`, the last implementation commit.

- `ef016119` corrupted a root input. A separate test now takes a live leaf block address under the tree lock after compaction, alters the closed fixture and requires a leaf pause plus successful write and sync on the affected open handle. The root case remains.
- `a85adf17` could interrupt an idle scheduler. WAL sync need not create a merge input (`lib/kvdb/ikvdb.c:3049–3052`), and a request sets the active flag immediately. Compatibility and merge tests now sync without WAL to force ingests. Merge interruptions require both active status and a named compaction worker (`lib/cn/csched_sp3.c:1541,1675–1677`). The 25 WAL write and 25 merge interruptions use separate stores. These observations narrow the timing window but still cannot guarantee a specific instruction at kill time. The same Python syntax and diff checks above passed again. No execution of either test.
