# 2026-12-27 — cupid v6 shutdown panic: which `reboot(2)` won the CAS?

Status: diagnostic implemented offline and committed on
`diag/20261227-pager-fail` after independent review; the first real winner is
still **UNKNOWN** until the next boot. No device command, image write, push or
PR was made.

## What v6 shows

- Device repository `/home/goblin/桌面/UniXNU-cupid`, analysis branch
  `diag/20261227-pager-fail` at `906258880d404cfdde711c64b9b49d34f15d13f6`
  (worktree `build/wt-diag`).
- v6 `boot_b` locally: `f01d4497e4cd0e311e648675ceaf41916b32ed38a32217ae957c853c71106167`
  (`build/local-diag/flash-20261227/boot_b-ios27-local-diag-9062588-v6.img`).
  The plan quote for `kernel.macho` was `17ad862e…`; the current
  `out/cupid/ios-27.0.1-24A446/cupid_ios27/kernel/kernel.macho` is
  `20de27f9…`, so do not treat those two numbers as the same file without
  re-extracting the v6 image.
- The panic's `ucaller=…729c` matches launchd's shutdown fallback `+0x16298`,
  but v6 writes `cupid_rb_*` **before** `reboot_kernel()`'s `system_inshutdown`
  CAS. A later `EBUSY` request (including launchd reacting to the init SIGTERM)
  overwrites it. Therefore `rb=` is the **last writer**, not the CAS winner.
- `proc_shutdown()` is the only in-tree source of `SIGTERM` to PID 1 and runs
  only after the CAS winner, so that SIGTERM cannot be the first cause.

## Diagnostic added (patch only)

`patches/xnu/cupid-userfault-pager-diag.patch` (SHA256
`4de9af9ccbe6d61fc7a9effbf2a1c3789fcd7a32e0a457b7f0bbad51ee75b8f3`) now
adds, on top of the existing pager diagnostics:

1. `bsd/kern/kern_xxx.c`: every `reboot(2)` that passes the permission check
   records a per-request entry before calling `reboot_kernel()`: seq, howto,
   pid, comm, user LR/FP/PC, `[fp+8]` (caller) and the second frame's return
   address (`caller2`), plus the current thread pointer.
2. `bsd/kern/kern_shutdown.c`: a 4-slot seqlock ring, an immutable winner
   snapshot written on the `system_inshutdown` CAS success (before
   `lck_mtx_lock`), `busy`/`quick` marks on the losers, and a one-shot
   `proc_shutdown` entry latch plus `init_signaled` set only before the real
   `psignal(p, SIGTERM)`.
3. `bsd/vfs/vfs_subr.c`: the existing `vnode_rele_ext` panic now appends
   `cupid2=` with the winner and up to three newest rejected requests. The old
   `cupid rb=` field stays and is explicitly the last writer.

The `sg` tag is `-` = shutdown not entered, `0` = registered at/before the
shutdown latch, `N` = after the latch but no init SIGTERM (winner is PID 1 or
`proc_find(1)` failed), `1` = init SIGTERM has been posted. `w=1` means the
panic thread is the winner thread; `w=0` prints `win=other` and the ring is
only corroborating evidence. `win=unknown orphan=N` means the winner slot could
not be found at CAS time; no PID is guessed.

## Offline verification (what was actually run)

| Level | Check | Result |
| --- | --- | --- |
| L0 | worktree clean at step start; HEAD `9062588`; old patch `830a79d6…`; v6 boot_b `f01d4497…` | recorded |
| L1 | `python3 -m unittest -v tests.test_cupid_reboot_ring_model` | 17 tests, OK |
| L1 | `python3 -m unittest discover -s tests -v` | 17 tests, OK (the repository previously had no importable tests) |
| L1 | `bash scripts/check-reboot-ring.sh <out>` | rc=0, 17 tests + all model scenarios |
| L1 | reused-slot trace on `ring` vs `ring-single-read` | ring drops the copy (no `rej`), single-read prints the stale `rej s=2`; the patch-hook test also fails if the second `seq` load is removed |
| L1 | baseline patch rejection: `git show 9062588…:patches/...` fails the hook assertions while the working-tree patch passes | OK (pinned, so it survives this commit) |
| L0 | extended patch's `kern_shutdown`/`kern_xxx`/`vfs_subr` hunks apply on ac9718f / ac9718f+0041 and reproduce the sources byte for byte | OK |
| L2a | per-TU compile with the v6 toolchain and the recorded arm64e compile command (`clang-24 -fsyntax-only`) for `kern_shutdown.c`, `kern_xxx.c`, `vfs_subr.c` | rc=0 each |
| L2 | `unixnu build kernel` in a fresh `build/compile-check/out` with the v6 feed copy | **PASS** rc=0; `kernel.macho` `b58202c9…`, 21,800,248 B; new `win`/`rej` strings present |
| L0 | `python3 scripts/porting-record.py check --device build/wt-diag` | rc=0, 13 areas |
| L0 | `python3 scripts/porting-record.py check --device build/wt-diag --base origin/main` | rc=0 (blind to uncommitted files) |
| L0 | in-memory `check_changes` with the uncommitted patch/tools/tests/scripts list | PASS |

The pager hunks were not replayed on a bare ac9718f tree: the full device
series depends on generated `boot_progress.h` and on patches that only apply
after other patches (`pac-srkey` needs the 4k shim context), so those hunks are
kept byte-identical to the patch that CI already applied. The new apply check
covers the three reboot hunks on their exact bases.

### L2 build details

- Fresh root `build/compile-check/out` (feeds copied from the v6 local tree,
  not fetched), `unixnu defconfig cupid_ios27_defconfig`, then
  `unixnu build kernel --out … -D build/wt-diag --skip-prelink -j 8`.
- The driver's first pass in an earlier attempt linked without the archive
  builders by design and stopped at the expected undefined archive symbols; it
  left the compile records, and the later invocation built the archives and the
  final kernel.
- Two fresh-tree prerequisites were fixed locally, not in the patch:
  `SETUP/config/doconf` in the feed/clone has `#!/bin/csh -f`, which does not
  exist on this host; the local tcsh path was substituted before the final
  make, and `build/xnu/fileset-reference/` was created for the prebuilt
  reference copy. These are build-host fixes.
- Result: rc=0, `kernel.macho` `b58202c9…` (21,800,248 bytes), the tree's patch
  SHA is `4de9af9c…`, the built source contains the mark fix, and `strings`
  shows `win=unknown orphan=%u` and ` rej s=%llu h=%llx p=%llu c=%s t=%c g=%c`.
  This is a Linux local compile+link, not a macOS CI build and not a prelinked
  image.

## What is still UNKNOWN

- The real first CAS winner (`win s=…`), its howto/PID/comm/caller/caller2 and
  whether the panic thread is the winner thread. Only the next boot answers.
- Whether the winner is the XPC request (`+0x34d2c → +0x2e698 → +0x15bb8`) or
  another pre-shutdown launchd path. `caller2` is the discriminator; if it
  still lands on the shared fallback, record UNKNOWN and do not add a
  user-space origin probe.
- Whether the next panic is the vnode path at all. The uabort path does not
  print the ring, so an EL0 IABT keeps the winner UNKNOWN.
- The exact mapping of the v6 `kernel.macho` hashes noted above.

## How to read the next panic

```text
cupid rb=0x<howto>/<pid>/<comm>                 # last writer (old field)
cupid2=win s=<seq> h=<howto> p=<pid> c=<comm> l=<lr> a=<caller> a2=<caller2> g=<sg> w=<1|0>
       rej s=<seq> h=<howto> p=<pid> c=<comm> t=<b|q> g=<sg>
```

`win` is the CAS winner. `rej` rows are newer-to-older rejected requests
(`b` = EBUSY, `q` = RB_QUICK). `g=1` on a reject is the launchd-SIGTERM
reaction candidate, not proof of cause.

## Red lines kept

No `adb`/`fastboot`, no `boot_a`/`boot_b` or `userdata` write, no push or PR,
and no Apple input copied into Git or a CI artifact. The only committed
artifacts are source, tests, the diagnostic patch and this note.
