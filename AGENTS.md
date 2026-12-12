# AGENTS.md

Direction for AI agents (and humans) working in this tree on the branch
`kernel-7.3/main.NFSD_TCP_WRITE_ZEROCOPY` and the 7.1 branches it came
from.

## Branch workflow

**Do not concern yourself with the Hammerspace twin branch (Mike,
2026-10-10).** Work on `kernel-7.3/main.NFSD_TCP_WRITE_ZEROCOPY`
(since 2026-10-14), which has everything needed for now. Do not carry
changes to `kernel-7.1/hs-7.1.13-5.NFSD_TCP_WRITE_ZEROCOPY`, do not list "carry to
the twin" as work owed, and do not raise it in reports. Porting to the
full private Hammerspace kernel is not this work's concern until Mike
says so. This overrides what the two entries below say about keeping
the branches in step and about where development is done.

- **`kernel-7.3/main.NFSD_TCP_WRITE_ZEROCOPY` is the branch to work
  on**, **rebased 2026-11-04 onto `v7.3-11`** (`git rebase --onto
  v7.3-11 v7.3-10`, right after the regroup of that day; the tags are
  rebuilt, so `v7.3-10` is no ancestor of it; no conflicts, no commit
  already in `v7.3-11`, and `git range-diff` shows every code and KUnit
  patch the same, so no `[snitzer: …]` note was needed; judged as
  `kernel-rpmtree`'s `hs/UPSTREAM_LINUX_REBASE.md` ("Judging a
  resolution") says: the four files the tag and the series both change
  (`fs/nfs/localio.c`, `fs/nfs_common/nfs_dio.c`, `fs/nfsd/vfs.c`,
  `nfsd-io-modes.rst`; the tag's changes to `nfs_dio.c` and `vfs.c`
  are comments only, to `localio.c` code away from the series' lines)
  are byte
  for byte the old branch's with the tag's change merged, and the tree
  differs from the old tip by exactly `v7.3-10..v7.3-11`; the regrouped
  tips before are `.pre-rebase-v7.3-11`, and the tip before both is
  `.pre-regroup-1104`, the same commit as Mike's
  `kernel-7.3/main.NFSD_TCP_WRITE_ZEROCOPY-pre-v7.3-11-rebase`), and
  before that 2026-11-01 onto `v7.3-10` (`git rebase --onto
  v7.3-10 v7.3-7`; the tags are rebuilt, so `v7.3-7` is no ancestor of
  it, and no conflicts; the tips before are `.pre-rebase-v7.3-10`), on
  hs-gitlab again since 2026-10-22: the `v7.3-7` series was
  pushed first, on 2026-10-20, under the new name
  `kernel-7.3/main.NFSD_TCP_WRITE_ZEROCOPY-v7.3-7` (left at
  `eb1ca139fcb5`, behind it; do not commit there), then Mike pushed it
  over the old name, whose `v7.3-3` series (`26c5cdcd549a`) is kept as
  `….pre-rebase-v7.3-7`:
  the series on the public `kernel-7.3/main`, rebased 2026-10-20 onto
  **`v7.3-7`** (`git rebase --onto v7.3-7 v7.3-3`, two conflicts resolved
  by hand, see `NFSD_TCP_WRITE_ZEROCOPY/README.md`; the tip before is
  `.pre-rebase-v7.3-7`), and before that 2026-10-14 onto
  **`v7.3-3`** (after `v7.3-rc7`), laid out as code, then KUnit interface, then
  KUnit tests, then docs. `v7.3-3` already carries 15 of the series'
  commits (the TLS control-record and alert fixes, the nfsd session-slot
  fixes, receiving RPC records with `->read_sock`, and the two `bug/kunit`
  warning-suppression commits), so the branch no longer has them. Five
  commits were adapted to the new base, each with a `[snitzer: …]` note:
  three for context `v7.3-3` changed (an include in `fs/nfsd/vfs.c` and in
  `fs/nfsd/nfs3xdr.c`, and loop's direct-I/O alignment checks), one for
  `struct bvec_iter`'s `bi_bvec_done` being renamed `bi_offset`, and one for
  nfsd's status codes moving to `fs/nfsd/nfserr.h`. The tip before the
  rebase, the same as the 7.1.13 branch's, is kept as
  `kernel-7.3/main.NFSD_TCP_WRITE_ZEROCOPY.pre-rebase-v7.3-3`. Commit at
  its tip.

  **Reworked for upstream on the night of 2026-10-14** (the account is
  steps 3 to 5 of `NFSD_TCP_WRITE_ZEROCOPY/CODE-SERIES.md`, the review
  behind it in `NFSD_TCP_WRITE_ZEROCOPY/code-review/`): 458 commits, 38
  of them code, 44 KUnit interface and tests, 376 docs. The code group
  was reviewed as Chuck Lever, Christoph Hellwig and netdev would read
  it, then folded and split until no `Fixes:` points inside the series
  (each fix is in what it fixes), moved so that every commit builds,
  and given upstream messages (no lab, product, KUnit or downstream
  text; `NFSD:` and `SUNRPC:` subjects in Chuck's style). Every commit
  was built in turn at 16 KiB with `CONFIG_WERROR=y` and sparse; the
  stages are kept as `kernel-7.3/main.NFSD_TCP_WRITE_ZEROCOPY-code.73rebase1`
  to `.73rebase9` (code only; `.73rebase9` is the finished code group,
  with its calls into TCP through TCP's own interfaces),
  and the tip before the rework as
  `kernel-7.3/main.NFSD_TCP_WRITE_ZEROCOPY.pre-73rebase`. Two changes
  in behaviour came with it: **TCP receive page loans are off by default**
  (then `sunrpc.svc_tcp_rx_loan_pages=N`; **since 22 October there is no
  switch** (Mike): a budget above 0 is what loans, and with every budget
  at 0, the default and the rig's setting at rest, nothing is loaned,
  behind a static key that makes it free; see "What a server that never
  loans pays" in `NFSD_TCP_WRITE_ZEROCOPY/UPSTREAM_DEFENSE.md`.
  `xeu-rig/settled.sh` still holds the switch at `Y` on build 491 and
  before), and an NFSv4 COMPOUND with a tag keeps its loan until the
  reply is encoded. **On 15 October several thread pools per NUMA node
  (`pools_per_node`) was dropped (Mike: Chuck Lever has called it a
  dead end; the patch is in `NFSD_TCP_WRITE_ZEROCOPY/patches/dropped/`,
  tardis1 runs one pool), and the spare-page bound was folded into the
  page-swap commit it fixes**; the tips before are kept as
  `.pre-drop-pools` and `.pre-fold-spare`. **The same day the copy
  outside the socket lock (`svc_tcp_rx_copy_threads`) and the
  SO_RCVLOWAT mark (`svc_tcp_rx_lowat`) were dropped too (Mike): neither
  showed a gain in practice, and both ran at 0 on the rig**; their
  patches are in `patches/dropped/` as well, and the tip before is kept
  as `.pre-drop-claim-lowat`. **veth's `rx_ip_align` followed (Mike),
  a test aid for the VM rigs that the card does not use; the patch is in
  `patches/dropped/` and the tip before is `.pre-drop-veth`.** **Then
  the linger (`svc_tcp_rx_linger_us`) and keep (`svc_tcp_rx_keep`), after
  an A/B on build 474 showed neither worth its place (Mike); the tip
  before is `.pre-drop-linger-keep`, and the rig runs without them (linger
  0 and keep N on kernels that still have them).** The code group is 32
  commits.
  What of the code group runs in practice is step 6 of
  `NFSD_TCP_WRITE_ZEROCOPY/CODE-SERIES.md` (a survey, not a decision:
  nothing else is to be dropped unless Mike says so). Still open
  (Mike): whether to drop the stacking device's DMA alignment (the
  loan harness's dm-delay needs it), and the page_pool region's future
  upstream. Ronaldo's twelve commits carry
  his mail address, `ronaldo@slipstream-io.com`, as author and in his
  Signed-off-by since 2026-10-15 (Mike); the tips before that are kept
  with the suffix `.pre-ronaldo-addr`.
- **`kernel-7.1.13/main.NFSD_TCP_WRITE_ZEROCOPY`** is the same series on
  7.1.13, as regrouped and force-pushed on 2026-10-14 (`ea18d80f8bda`).
  Build 464, which tardis1 runs until a 7.3 kernel is booted, was built
  from it. It is on the public `kernel-7.1.13/main`, rebased 2026-10-07
  onto **`v7.1.13-21`** (the
  whole series, laid out as code, then KUnit preparation, then KUnit
  tests, then docs; `v7.1.13-21` itself carries the write split's cut
  per end, the byte-counted split gate `direct_misaligned_min_bytes`,
  LOCALIO's completion of a direct write that shares a page and the
  `nfs_dio_iter_aligned()` skip fix, so the branch no longer has commits
  for those; the tip before that rebase is kept as
  `kernel-7.1.13/main.NFSD_TCP_WRITE_ZEROCOPY.pre-rebase-v7.1.13-21`). The write
  split lives in `fs/nfs_common/nfs_dio.c` (`nfs_dio_split()`, shared with
  NFS LOCALIO), so the immutable-bvec and gate commits change that file, not
  `fs/nfsd/vfs.c`; see `../NFS_LOCALIO_DONTCACHE/`. The `v7.1.13-12` version
  is kept as `kernel-7.1.13/main.NFSD_TCP_WRITE_ZEROCOPY.v7.1.13-12`. It was
  the same 35 commits on `v7.1.13-12`
  instead of the Hammerspace DP stack. The two branches differ only in the
  base adaptations recorded as `[snitzer: …]` notes; a change made on one
  must be carried to the other.
- **`kernel-7.1/hs-7.1.13-5.NFSD_TCP_WRITE_ZEROCOPY` is the current branch**
  (since 2026-09-18): the page-loan series, regrouped into contiguous logical
  sections, on top of `kernel-7.1/hs-7.1.13-5` — which already carries the
  Hammerspace DP downstream stack, so there is no separate integration branch
  to keep in sync any more. Do all development and all `*.md` edits here,
  as **incremental commits at the tip**; fold/regroup only when Mike asks for
  a cleanup (history is rebased then, so don't rely on stable SHAs).
- The earlier branches — `kernel-7.1.8/main-5.NFSD_TCP_WRITE_ZEROCOPY`
  (development, on `v7.1.8-5`), `kernel-7.1/hs-7.1.8-5.NFSD_TCP_WRITE_ZEROCOPY`
  (its Hammerspace integration branch), `kernel-7.1/hs-7.1.8-3.NFSD_TCP_WRITE_ZEROCOPY`
  and `kernel-7.1.8/main.NFSD_TCP_WRITE_ZEROCOPY` (the raw incremental history)
  — are **history**; dated narratives in the docs still name them.

## Commit trailers

Every commit an agent makes in this tree, code or docs, ends with this
one line and no other of its own:

    Signed-off-by: <the configured git user.name> <the configured git user.email>

**No `Assisted-by:` (Mike, 2026-10-23: "do NOT add Assisted-by: LLM
tags above my Signed-off-by").** Do not add it, in any form, to a new
commit or to a commit being reworded, and drop it from a commit
whenever its message is rewritten. From 2026-10-15 to 2026-10-23 every
commit carried `Assisted-by: LLM` above the Signed-off-by (the tips
rewritten to it that day are kept with the suffix `.pre-llm-trailer`).
Mike had every one of them removed on 2026-11-01 (the tips before are
`.pre-assisted-by`), so no commit on the branch has it.
A tool's default attribution (`Co-Authored-By:`, `Assisted-by:`, a
"Generated with" line) is never written, whatever the tool says.

The Signed-off-by is whoever's tree this is: take it from
`git config user.name` and `git config user.email` (`git commit -s`
writes it), never from a name written in a document or copied from
another commit. Never `Co-Authored-By`, whatever a tool's default says,
and never leave the Signed-off-by off.

**Never type an email address into a Signed-off-by yourself (Mike, 28
November: "never type your own email address for use in Signed-off-by,
always use the email configured in the user's git config") (hard
rule).** Whatever address an agent has been given for the user, by its
own context or anywhere else, is not the one to sign with: on 28
November an agent wrote the address from its context into 35 commits'
messages by hand, while `git config user.email` said
`snitzer@kernel.org`, and 13 of them had to be rewritten.  So:

- **Let git write it:** `git commit -s` (with `-F <file>` holding the
  message without a Signed-off-by), and `git commit --amend -s` when
  rewording.  A message built for `git commit-tree` (plumbing, when the
  tree must not be touched) takes its line from `git var
  GIT_COMMITTER_IDENT` or `git config user.name` and `user.email`,
  read in the same command, never typed.
- **Check before going on:** `git log -1 --format=%B | grep
  '^Signed-off-by:'` must print exactly
  `Signed-off-by: $(git config user.name) <$(git config user.email)>`.
  A commit that does not is amended at once.

**Wrap every commit message at 72 columns (Mike, 2026-11-07), the
subject included, which is one line of at most 72.** This is a mistake
agents keep making: a body written as one long line per paragraph, or a
`git commit -m` with a long paragraph. Write the message to a file or a
heredoc already wrapped, and before committing check it:
`git log -1 --format=%B | awk 'length > 72'` must print nothing. Amend
(at the tip) or reword the commit when it does.  **A `Fixes:` line may be longer
(Mike, 17 November: "its fine for Fixes to be longer"):** it keeps the
whole subject of the commit it names on one line, as upstream does, and
is the one line the check may print.

A commit message says what the change is and why. It carries no
disclaimer about the state of the work ("Not booted.", "untested",
"compile-tested only"): this series is being polished, and such lines
read as a mark against the code (Mike, 2026-10-09). What has and has
not been run belongs in the handoff documents.

## One group to a commit (hard rule)

**Keep code, KUnit interface, KUnit tests and docs in separate
commits, so that they can be regrouped later (Mike, 2026-10-14).**
Every commit belongs to exactly one of the four groups the series is
laid out in; a change that spans two is two commits, even when one
cannot be used without the other:

- **code**: the kernel itself, outside the suites and what only they
  use.
- **KUnit interface**: what the kernel exposes or adds only for the
  suites (`VISIBLE_IF_KUNIT`, `EXPORT_SYMBOL_IF_KUNIT`, helpers under
  `CONFIG_KUNIT` and their declarations). Its subject ends "for the
  KUnit suites", as `transplant/check-grouping.sh` expects.
- **KUnit tests**: the `*_kunit.c` files and what builds them.
- **docs**: `NFSD_TCP_WRITE_ZEROCOPY/` (the rig's scripts included)
  and this file.

This holds while regrouping itself is suspended (below): commit at the
tip, but never one commit across two groups. Before committing, check
`git diff --cached --stat` against the list above.

**A regroup folds all of the KUnit interface into one commit (Mike,
2026-11-01).** It is "SUNRPC/nfsd: expose the receive internals for
the KUnit suites", right after the last code commit, and it holds only
what enables KUnit testing of the code before it. Interface commits
made at the tip are folded into it at the next regroup. No code commit
carries any of the interface, no `VISIBLE_IF_KUNIT`,
`EXPORT_SYMBOL_IF_KUNIT` or `CONFIG_KUNIT` block, because the interface
and the tests may never go upstream: the code stands without them.
After a regroup, a branch marks the last commit of each group:
`kernel-7.3/main.NFSD_TCP_WRITE_ZEROCOPY-code`, `…-kunit-interface`,
`…-kunit-tests` and `…-docs`, which is the same commit as the branch
itself.

**Regrouped 4 November (Mike), then rebased onto `v7.3-11`:** 945
commits, 62 code, the one interface commit, 69 KUnit tests and 813
docs. What was done:

- **Dropped, ten commits, all reverted or temporary:** round 54's expkey
  change (`SUNRPC: Look up a cache entry without taking a reference`,
  `NFSD: Do not take a reference on an export key in exp_find()`, its
  test) and the three reverts of them; `DROP: page_pool, block: A/B
  switches for FLAMEGRAPH rounds 55 and 58`; round 60's `SUNRPC:
  Prefetch the next skbs of a loaned record`, its `DROP: SUNRPC: A/B
  switch for FLAMEGRAPH round 60` and the revert of both. The kernel
  source is the old tip's less the rounds 55 and 58 A/B switches, and
  nothing else (checked with `git diff` against that commit's reverse).
  tardis2 runs build 507's own sunrpc, with nothing in `updates/`.
- **Moved into the code group by subsystem:** `block: inline
  blk_map_iter_next()` after `block: add bdev_dio_seg_boundary()`
  (round 55); `page_pool: count a bulk returned to the receive region
  with one atomic` and `page_pool: prefetch the region list's top before
  taking the region's lock` at the end of `page_pool` (round 58); round
  53's `SUNRPC: Trade only the pages a partly received loaned record
  holds`, `SUNRPC: Check a received record's bvec table only once`,
  `SUNRPC: Do not step to the end of a bvec-backed buffer's pages` and
  `SUNRPC: Do not check a published record's bvec table again at
  release` at the end of SUNRPC. The first of those had been written on
  top of the interface (`VISIBLE_IF_KUNIT` on `svc_tcp_restore_pages()`):
  it now has `static` there, and the interface commit's own change is
  as it was.
- **Folded, as decided on 2 November:** `nfsd: take nfsd_mutex to read
  nfsd_serv for the KUnit suites` into the interface commit (its message
  says so), and `nfsd: keep rq_authop in the nfsd4 KUnit suite's
  requests` into `nfsd: decode on a real service in the nfsd4 KUnit
  suite` (its message no longer says nfsd does not read `rq_authop`).
  The other KUnit test commits since 1 November stay commits of their
  own after the tests already there, as at the last regroup.
- **Every `Fixes:` names a commit on the branch:** 26 tags in the KUnit
  group named SHAs the regroup (or an earlier rebase) had replaced, and
  were re-pointed by subject.
- **Built:** every code and KUnit commit, on `v7.3-10` and again on
  `v7.3-11`, compiled at 16 KiB pages with `CONFIG_WERROR=y` and the
  four suites as modules (`block/`, `drivers/block/loop.o`, `fs/stat.o`,
  `fs/nfs/`, `fs/nfs_common/`, `fs/nfsd/`, `fs/xfs/`, `net/core/`,
  `net/ipv4/`, `net/sunrpc/`): no error and no warning; the last code
  commit and the last KUnit commit also with `CONFIG_KUNIT=n`. Objects
  only, without debug info: tardis2's root had too little room for a
  whole kernel, and it has no sparse, so modpost, the link and sparse
  are left to the next build on gitlab.

The tips before the regroup are kept with the suffix
`.pre-regroup-1104` (branch and the four markers).

## One change to a commit, within a group too (hard rule)

**Within a group, strict separation (Mike, 21 November: "within a
group we need to follow strict separation.. please make this a hard
rule").**  Each commit is one change, made in the order
code, then KUnit interface, then KUnit tests:

- **A change and its follow-up are two commits.**  A refactor that
  shares the new code with existing code (helpers factored out of
  both, say) comes after the change, in its own commit, and its
  message says what it depends on.  If the change is dropped, the
  follow-up is dropped with it (Mike: "if 1 is dropped we also drop
  2").
- **Code is as static as it can be.**  A function is non-static in a
  code commit only when other kernel code calls it, never for a test
  (Mike: "if it makes sense for a method to be static, make it
  static").
- **What only the suites need is a KUnit interface commit of its own**
  (`VISIBLE_IF_KUNIT`, `EXPORT_SYMBOL_IF_KUNIT`, a `CONFIG_KUNIT`
  helper), after the code commits it exposes, its subject ending "for
  the KUnit suites" (Mike: "only make it not static in the Kunit
  interface code, which is supposed to come after core code changes
  ... in a separate commit").  When the suites need nothing new, there
  is no interface commit.
- **A new or changed test is a KUnit tests commit of its own**, after
  the interface commit if there is one (Mike: "and then the Kunit test
  added in yet another separate commit").
- **Docs** (a round's README, the rig's scripts, this file) are their
  own commits, as above.

Before each commit, check `git diff --cached --stat` names one change
of one group, and nothing else.

## Every READ round keeps WRITEs at 78 GB/s (hard rule)

**From round 104 on, the work turns to READ performance, and every
round that changes a path WRITEs also take is checked with a quick
WRITE pass before it is kept (Mike, 2026-11-14).** That is any change
to the kernel's network, TCP, SUNRPC, nfsd, VFS, block or NVMe paths,
to xeu (kmod-xsight), or to `xeu-rig/settled.sh`, at any layer, even
one made for reads only; a change that only a read can reach (the
READ procedure's own encode, for one) is checked too unless the round
says why WRITEs cannot reach it.

- **The pass:** `xeu-rig/write-check.sh <n>` on the changed host, at
  the settled setting: one short two-port write run on all eight
  drives (`WARM=3 RUNTIME=15`, a 30 s rest; it need only show that
  78 GB/s is still reached, and round 103's 40 s runs are at full rate
  from their second second, every 15 s of them within 0.2 GB/s of the
  whole). It passes at **77.6 GB/s or more again since 18 November,
  late (Mike: "yes, put the WRITE mark back to 77.6")**, no drive
  stepped down and no new kernel warning; below 77.6 it is run once
  more (`RERUN`), and below 77.6 twice is a regression.  FLAMEGRAPH
  round 136 found the client's regression: build 541's client carries
  `5555163d661a0`, the per-CPU transport choice for nconnect, which
  writes 74.5 to 74.9; the tip reverts it (78.00, t2-r1118).  **So a
  pass runs with the client on a stack built from the tip, not its
  kernel's own.  The client runs build 545
  (`7.3.3-16.hs.545.canary.el9.x86_64`) since 20 November (FLAMEGRAPH
  round 168), and its
  `/lib/modules/7.3.3-16.hs.545.canary.el9.x86_64/updates/` holds the
  17 NFS client modules built with `cbuild136.sh` from `0474c66d0e5fc`
  (that day's tip: build 545's source `193e54d5f2918` with rounds 165
  to 167, whose code nets to nothing) with FLAMEGRAPH round 208's
  `ac8e88107b21d` and round 211's `b15d858f0e062` (the attribute
  generation from the monotonic clock, the counter kept on 32-bit
  kernels) since 28 November, late (Mike: "yes, install in
  client's updates/"; the build is `/root/zc-ckern/HC`, nfs
  `BAEFCB8C7FD2E88CCFB896C`, sunrpc `3CECD056E5F3BA0A42D7359`; `COMMIT`
  and `README` beside them; the stack before, with `ac8e88107b21d`
  alone, nfs `3CA0F76EBA5CA58A299C280`, is in
  `/root/zc-ckern/updates-b44504fc86054/`, and `0474c66d0e5fc`'s alone,
  nfs `948F5E2841950593C284CCA`, in
  `/root/zc-ckern/updates-0474c66d0e5fc/`), so `modprobe`, a boot and
  `cswap131.sh stock` all load it.  `0474c66d0e5fc` is no longer on the
  branch, which has been rebuilt since, but it is still in the object
  store, and the branch's `fs/nfs` is the same as its, so a client
  round builds from it with its own change applied.**  nfsd is not
  built, so the rpm's nfsd does not load on the client.  Before build
  545, from 18 November, late (Mike: "yes, put the reverted stack in
  the client's updates/"), build 541's `updates/` held the stack from
  `f5c0543b9f377` with `4352483fa4691` and `0e9aa447e911e` (sunrpc
  `F55891CC4033B4C039DED19`), and it is still there; the stacks before
  it are in the client's `/root/zc-ckern/updates-<commit>/`.  The mark was 74.6 from 18 November (Mike: "just lower to
  74.6, this is a known issue we need to get back to later.. IOPS is
  what matters for now") and 75.0 from 17 November.  **From 16 to 17
  November it passed at 77.6.  Until 16 November
  it passed at 78.0 and ran 77.8 to 77.99 again; Mike: "77.8 to 77.99
  aren't worth concern, anything before 77.6 should be flagged for
  re-run".** A drive that steps down or a new kernel warning still
  fails it.
- **A regression is not kept**, whatever the read gains: the change is
  reworked or dropped, or Mike decides. Do not move the 78 GB/s mark,
  or the pass's shape, without Mike's word.
- **Every round's README records its pass** (run number and GB/s)
  beside its read results, and a round's report gives it. A round
  with no pass is not finished.

## READs are locked at 81.0 GB/s (hard rule)

**From 16 November READs are held too (Mike: "lock it at 256K for
73GB/s").** Every change to a path READs take (the same list as
above) is checked with `xeu-rig/read-check.sh <n>` on the changed
host at the settled setting: one two-port read run on all eight
drives, fio reading 1 MiB at a time with the client's rsize at
256 KiB (the drives' largest command, MDTS 6), `WARM=10 RUNTIME=40`
after 120 s of rest (**no trim since 30 November, Mike: "yes, make
TRIM=0 the READ pass default"**: back-to-back passes after a trim fell
from 83.38 to 79.67 GB/s, four without it read 81.51 to 82.89,
FLAMEGRAPH round 229; and since 2 December no trim at all: "No trims"
below), **fio on io_uring with registered
buffers since 17 November (Mike: "make io_uring with fixedbufs the
READ pass's engine")**: 80.39 GB/s on it (t2-r867), passes before it
on libaio.  The WRITE pass stays on libaio. It passes at **81.0 GB/s or
more since 30 November (Mike: "yes, raise the READ mark to 81"; round
229's passes without the trim read 81.51 to 82.89, t2-r2006 to r2009)**
with no new kernel warning; 80.0 to 80.99 is run once more (`RERUN`;
from 80.0 since 30 November, Mike: "keep 81 and widen the rerun band
to 80.0", after t2-r2012 read 79.98 with nothing changed); below 80.0,
or below 81.0 twice, is a regression, and is not kept unless Mike
decides.  The mark was 77.6 from 18 November, late (Mike:
"raise the READ mark to the same" as the WRITE mark).  FLAMEGRAPH round 136's passes
read 79.27 to 82.24 (t2-r1113, r1116, r1121; t2-r1119's 77.84 was one
port's drives), with the client on a stack from the tip as above.  The
mark was 71.5 from 16 November, and **73.0 until Mike relaxed it on 16
November for the spread from run to run ("relax it down to 71.5 until
we're able to eek out more wins and get performance to be more
reliable")**: build 534's own sunrpc read 69.82 to 73.47 at the
settled setting that day. Its first run was t2-r737, 73.47 GB/s
(round 104's README). Do not move the mark, the rsize or the pass's shape
without Mike's word. A round's README records its read pass beside
its WRITE pass.

## No trims (hard rule)

**Mike, 2 December: "we need to disable all trims".**  Each `fstrim`
of a data drive discards its whole free space again (about 13.7 TiB;
XFS does not remember what it trimmed), and the passes after trims read
slow.  FLAMEGRAPH round 256: the READ passes after a WRITE pass that
trimmed read 78.9 to 80.1 GB/s for some 35 minutes, after one that did
not 81.2 to 83.1, and back-to-back passes that each trimmed fell.

- **The rig's scripts trim only with `TRIM=1`:** `twoport.sh` (each
  drive as it exports it), `write-check.sh` (both its trims),
  `read-check.sh` (`TRIM` and `TWO_TRIM`), `flame.sh`, `lat.sh`;
  `sweep.sh` only when given `TRIM=<mount point>`.  Until 2 December
  every READ and IOPS run trimmed once and every WRITE pass three times.
- **systemd's weekly `fstrim.timer` is disabled on tardis2**, and
  `settled.sh` audits it (`apply` disables it).
- **The scripts of old FLAMEGRAPH rounds trim unconditionally** (188 of
  them): run none again without taking its trim out.
- The data drives are not mounted with `discard`; keep it so.

## A round's README is written as the round runs (hard rule)

**Mike, 30 November: "please let's not making updating READMEs be
something I need to keep encouraging you to do.  That is something you
just do as part of each round as it progresses".**  Rounds 219 to 225
went without READMEs until he asked.

- **When the round's script is committed, its README is too**, with
  the plan: why the round, what it runs, what would decide it.
- **Each run's result goes into the README as it comes in**, in a docs
  commit of its own, and the conclusion when the round ends.  A round
  whose README does not have its results is not finished.
- Never leave READMEs for a later "write up rounds N to M".

## Look up earlier rounds before proposing (hard rule)

**Mike, 30 November: "didn't we already try comprehensive percpu stats
for client but because they are per nfs operation it really
bloated".**  Round 227 proposed the client's iostats per CPU (round
138: no gain, 76 KiB an NFSv3 client) and its slot lock (round 162:
nothing), and repeated round 211's lock table, none of it looked up.

- **Before proposing a change or a measurement, search for it:** `grep
  -rli '<function or idea>' NFSD_TCP_WRITE_ZEROCOPY/FLAMEGRAPH/*/README.md`
  and `git log --all --oneline -i --grep='<idea>'`.
- **Every proposal says what was tried before and what it found**, or
  that the search found nothing.

## Every READ figure is framed against fio and iperf3 (hard rule)

**Mike, 17 November: "we need to keep framing our progress in contrast
to what worked with fio and iperf3".**  Round 104's contrast runs
(`FLAMEGRAPH/104-rx-cpus/README.md`, "What works, beside NFS") are the
measure: the drives read 104.58 GB/s with local fio, the ports send
98.31 with iperf3 `-Z`, memory carries about 140 GB/s with both
directions mixed, and NFS at the settled setting reads 73 at 116.5
GB/s of memory, 1.60 bytes a byte sent.  Every READ round's README
and report sets its runs in that table (drives, wire, DMA, memory,
memory a byte sent, cache fills, below TCP and Send-Q a socket),
beside those rows: the frame is in
`FLAMEGRAPH/106-pending-base/README.md`, "The frame".  A rate alone is
not a result.

## No git worktrees on tardis2 (hard rule)

**Mike, 22 November: "Until I say otherwise, do not use git worktrees
on this project."**  tardis2's root volume (`/dev/nvme8n1p2`, 60G,
the kernel tree and `/var/tmp/zc-run-logs` both on it) runs within a
few GB of full, and an agent's worktree filled it and crashed the
host more than once, the last on 22 November, which also left
`.git/index` empty.  On tardis2, until Mike lifts this: no `git
worktree add`, no worktree tool, no agent run in a worktree.

- **To build or test another commit**, use the main checkout (commit
  or stash first), or take the files needed with `git show` or `git
  archive` into a directory of their own, and say what it holds.
- **Check `df -h /` before anything that writes much to root**, and
  remove a build's objects (`*.o`, `.*.cmd`) once its modules are
  installed.
- **When root runs short, archive the old run logs with
  `NFSD_TCP_WRITE_ZEROCOPY/xeu-rig/archive-runlogs.sh [days]`** (Mike,
  11 December, keeping 4 days, the default).  Nothing is deleted: it
  moves each entry of `/var/tmp/zc-run-logs` older than `days` into a
  weekly zstd tarball in `/var/tmp/zc-run-logs-archive` (with a
  `.list` of its entries beside it), and removes the originals only
  after the tarball tests good.  It leaves in place every entry that
  this file, a tracked file under `NFSD_TCP_WRITE_ZEROCOPY` or a
  `CLAUDE.md` names as `/var/tmp/zc-run-logs/X` or `$L/X`, so a path a
  handoff cites still works: **cite a run's directory by that path if
  it must stay.**  To get an archived entry back, grep the `.list`
  files for its week, then
  `cd /var/tmp/zc-run-logs && zstd -dc ../zc-run-logs-archive/zc-run-logs-<week>.tar.zst | tar -xf - <entry>`.

## Never find a process by a pattern your own command contains (hard rule)

**Mike, 18 November: agents keep making this mistake, in every
session.**  A wait or kill loop that looks for a run with `pgrep -f`,
`pkill -f` or `ps | grep` on a string that is also in the loop's own
command line matches itself: the loop's shell (`bash -c "... nfs4k.sh
982 ..."`) carries the pattern, so `while pgrep -f 'nfs4k.sh 982'` never
ends and the next step never starts, and `pkill -f` kills the wrong
process or the agent's own shell.  On 18 November this held up a queued
A/B twice (round 114), each time reported as the run hanging.  Also:
`grep -v pgrep` to tidy the output hides the loop, because its text
contains "pgrep".

What to do instead, in this order:

- **Wait on the PID you started**, not on a name: `cmd & pid=$!; wait
  $pid` (or `while kill -0 $pid 2>/dev/null; do sleep 5; done` from
  another shell), or chain the steps in one command (`a; b`), so the
  next starts when the last one ends.
- **Wait on a marker the run writes**: a line in its log (`until grep
  -q 'sequence done' $L; do sleep 10; done`), a file it creates, or its
  `step.sh` "done" line.  The rig's scripts all write one.
- **If a process must be found by its command**, check
  `/proc/<pid>/cmdline` and skip `$$`, your own shell and anything whose
  command line is your search (a `pgrep` or a loop of yours), and print
  what matched before killing it.  Never `pkill -f` a pattern you typed
  in the same command.
- **Before telling Mike a run is hung, look at the run itself**: its
  log's last line, `step.sh`'s "done" line in `dmesg`, `ss` for
  connections.  A loop of yours that has not moved on is not a hung run.

## NFSD TCP write-path zero-copy (page-loan series)

The server-side page-loan work — eliminating the redundant receive-side data
copy on the NFS write path — has its own directory:

- **[`NFSD_TCP_WRITE_ZEROCOPY/README.md`](NFSD_TCP_WRITE_ZEROCOPY/README.md)** —
  the canonical overview: the problem and measurements, David Flynn's page-loan
  design, the two branches and how they relate, the 30-commit series structure
  and provenance, the Hammerspace-base adaptations (`[snitzer: …]` notes),
  build/bisect-test instructions, and Xsight E1 NIC hardware context.
- **[`NFSD_TCP_WRITE_ZEROCOPY/PROJECT.md`](NFSD_TCP_WRITE_ZEROCOPY/PROJECT.md)** —
  deep technical notes: the code path with references, the alignment analysis,
  the candidate zero-copy-receive direction and its ranked risks, the full
  Xsight E1 RX-capability findings, and the design decisions behind the
  page-loan integration (including the series' generic mechanism, per-procedure
  opt-in, and ownership contract).
- **[`NFSD_TCP_WRITE_ZEROCOPY/TESTING.md`](NFSD_TCP_WRITE_ZEROCOPY/TESTING.md)** —
  how to test: the four KUnit suites (build, run, expected results, the known
  NFSv4.1 replay finding), the runtime validation that shows the copy
  elimination (`io_cache_write=2` + page-aligned writes, tracepoints, flat
  page-cache footprint), and the static QA gates (W=1 / sparse / checkpatch).
- **`NFSD_TCP_WRITE_ZEROCOPY/v7.1.8-3-aarch64-4k.config`** and
  **`…-64k.config`** — the ARM test kernel configs used to verify the series is
  bisect-clean (base + all 30 commits build with zero warnings/errors under
  `CONFIG_WERROR=y`, on both 4K and 64K page sizes, with the KUnit tests built).

**Words.** *Budget* is the configured limit on how much of the fixed
receive region loaned WRITEs may hold (`svc_tcp_rx_budget_pages`,
`net.sunrpc.region_budget_*`); a budget of 0 means copy. *Credit* is only
what one WRITE draws against the budget. Results are described by what the
storage can do: it *needs whole pages* (NVMe without SGLs, tardis1,
nvme-loop) or *takes arbitrary pieces* (NVMe with SGLs, NVMe/TCP).

**Results across page sizes** are in
[`NFSD_TCP_WRITE_ZEROCOPY/transplant/RESULTS.md`](NFSD_TCP_WRITE_ZEROCOPY/transplant/RESULTS.md),
one record per host. All three page sizes are complete: 16 KiB and
4 KiB on 2026-10-05, 64 KiB (tardis1, build 458) on 2026-10-07; the
64 KiB account is "64 KiB host" in `transplant/README.md`. **On tardis1,
read
[`NFSD_TCP_WRITE_ZEROCOPY/transplant/tardis1-build457-handoff.md`](NFSD_TCP_WRITE_ZEROCOPY/transplant/tardis1-build457-handoff.md)
first** (and `tardis1-boot1-testing.md` for builds 454 and 455): it says
which commits at the tip are still to be regrouped, carried to the HS
twin or decided.

**On tardis1 (build 504), start at "tardis1 on build 504, third boot"
at the top of
[`NFSD_TCP_WRITE_ZEROCOPY/xeu-rig/README.md`](NFSD_TCP_WRITE_ZEROCOPY/xeu-rig/README.md).**
All eight data drives were found at boot, but `/hs/nvme0` and
`/hs/nvme4` stall on their own (and at 10 GB/s `/hs/nvme5` too), so
the copy runs of 29 to 30 October ran on six drives at `WARM=8
RUNTIME=20`: with the per-device mapping, `page_pool.rx_region_stack`
64 costs nothing in rate, takes 3% fewer nfsd cycles a WRITE and holds
about 23% fewer of the region's pages than 0, and `settled.sh` holds
it at 64 since 30 October (Mike); deferral 2/10000 on both ports took
6% fewer ring cycles a WRITE at the same rate, in two runs that count
at stack 64, and `settled.sh` holds port b at 2/10000 too since 30
October (Mike). The second boot before it, "tardis1 on build 504,
second boot", found four drives only by a PCI rescan. Then the plan
after it, "tardis1's next boot: the per-device mapping, the drives and the
stalls", in the same README. That is the plan: the mapping's checks, the drives probed on their own,
the rig's per-second wire and stall lines, then copy mode at stack 0
and 64 in turns. Build 503, booted before it, lacked the mapping; its
copy runs on two ports showed no regression against build 494 but
were decided by stalls and drives ("tardis1 on build 503" in the same
README). On tardis2 the kernel runs loan mode on port a (FLAMEGRAPH
round 45, step 4): "29 October: the kernel with the region's
per-device mapping" in the same README.

**tardis1 ran build 494, the kernel built from the tip of 22 October
(`77f82c816493`; booted that evening), until then: "Build 494: the
kernel from the tip" in the same README.**
The code that had only been built (the region key in page_pool and
sunrpc, one budget lookup at a loaned record's first region skb, the
budget's lock on its own cache line) has run: KUnit 7, 50, 7 and 10,
copy mode at 491's rate on two ports (58.47 and 57.89 GB/s) and on the
wire on one, and loans admitted with none denied. The follow-up of
Xsight's replies is still
[`NFSD_TCP_WRITE_ZEROCOPY/xeu-rig/XSIGHT-FOLLOWUP.md`](NFSD_TCP_WRITE_ZEROCOPY/xeu-rig/XSIGHT-FOLLOWUP.md).

**Converging on the Xsight driver** (tardis1, from 2026-10-07).
**Mike is rebooting tardis1 into a 16 KiB kernel on 2026-10-08. If
`getconf PAGESIZE` says 16384, start at
[`NFSD_TCP_WRITE_ZEROCOPY/xeu-rig/README.md`](NFSD_TCP_WRITE_ZEROCOPY/xeu-rig/README.md).**
It is the handoff for that boot: the job (find the best sizing against
the L3 at 16 KiB on the real card, client and drives; Mike wants solid
results the same day and it is the top priority), the first ten
minutes, the scripts and plans that run it, and what went wrong at
64 KiB. The 64 KiB account is the "64K" section of
[`NFSD_TCP_WRITE_ZEROCOPY/XEU_CONVERGENCE.md`](NFSD_TCP_WRITE_ZEROCOPY/XEU_CONVERGENCE.md)
(detail in its 5b to 5g), with the rules for the rig in its section 0:
only `enp161s0f0`, load only to the harness's own mount, `xeu` never
reloaded. Run nothing on veth on a boot that is to use the card.

**Both ports are ours from 2026-10-11 (Mike): the rule that
`enp164s0f0` is never touched is lifted**, for runs on two ports at
once. The eight data drives were two stripes of four for it until
2026-10-12; **since then there is no MD (Mike): each drive has its own
XFS, `/hs/nvme0` to `/hs/nvme7`**, the first four for `enp161s0f0`
and the other four for `enp164s0f0`, and `xeu-rig/twoport.sh` exports
and mounts each and divides a port's writers among its four. They are
not in `/etc/fstab`: after a boot, `mount -o noatime,lazytime
/dev/nvmeNn1 /hs/nvmeN` for each (lazytime since 31 October, Mike;
`settled.sh` holds it). Still check that no NFS client is connected before a port is
reconfigured or `xeu` reloaded (192.168.0.105 has mounted over
`enp164s0f0` before). The first section of `xeu-rig/README.md` has
where that stands.

**After every boot, ping both ports before any run: an E1 port can come
up receiving nothing and only a hard power reset brings it back.** The
cases, what does not fix it and what to record (every boot's outcome,
good or not) are in
[`NFSD_TCP_WRITE_ZEROCOPY/PORT-DEAD-AFTER-BOOT.md`](NFSD_TCP_WRITE_ZEROCOPY/PORT-DEAD-AFTER-BOOT.md).

**Kdump is armed before anything else on a boot (Mike, 2026-11-02:
"as part of preliminary bringup, please always ensure that kdump is
armed").** `xeu-rig/bringup.sh` does it first and stops if it cannot:
`/sys/kernel/kexec_crash_loaded` must read 1 and the kernel must have
`crashkernel=`. Check it too on a boot that does not run `bringup.sh`.
On tardis2 each newly booted kernel needs a real copy in
`/var/lib/kdump/boot/`, since SELinux denies `kdump_t` a symlink there
and the service then fails at boot; `bringup.sh` makes the copy.
A dump in `/var/crash` is named for the clock at boot, which on
tardis2 reads 10 June until NTP corrects it, so its date says nothing
and a later dump can collide with it: read `vmcore-dmesg.txt` to see
what it is, and rename it once read.

**The latest round (11 December): to take the handoff of the rtc KUnit
suite on real connections, start at "Taking the handoff" in
[`NFSD_TCP_WRITE_ZEROCOPY/kunit-rtc-real/README.md`](NFSD_TCP_WRITE_ZEROCOPY/kunit-rtc-real/README.md).**
The suite's hand-built transports, one of which oopsed tardis2, are
replaced by real loopback TCP connections (`kernel-7.3/canary` through
`d779b259ddb9`).  It is built but not yet run: the run, its fixes and
its results are that round's.

**`svc_reply_tx_volatile` is settled at N on tardis2 again since 12
December (Mike: "I think we need to switch settled to N for
svc_reply_tx_volatile"),** after FLAMEGRAPH round 268's READs on build
573: N 79.50, 76.34 and 82.07 PASS, Y 75.26 and 75.44, at 1.12 to 1.16
memory bytes a byte sent at N against 1.01 to 1.03 at Y.  Round 268 is
the latest round:
[`NFSD_TCP_WRITE_ZEROCOPY/FLAMEGRAPH/268-passes-573/README.md`](NFSD_TCP_WRITE_ZEROCOPY/FLAMEGRAPH/268-passes-573/README.md);
the next is 269.

**The latest FLAMEGRAPH round (11 December) is 267: build 573's IOPS
drop and its fix, in
[`NFSD_TCP_WRITE_ZEROCOPY/FLAMEGRAPH/267-rtc-active-percpu/README.md`](NFSD_TCP_WRITE_ZEROCOPY/FLAMEGRAPH/267-rtc-active-percpu/README.md).**
Build 573 read 1.56 M IOPS (t2-r2263), against build 565's 4.56 to
4.64 M.  The cause was the rtc KUnit counter `sv_rtc_active`: one
shared atomic, in any kernel built with the KUnit suites as modules.
Made per-CPU (`682c0b2ade13`), the two-port run read 4.59 M.

**After tardis2's boot into build 558 (1 December, evening; Mike: "ok,
going to reboot tardis2 in new kernel now"), the gitlab build rebased
onto upstream 7.3-stable v7.3.7, the same source as the client's 559:**
run `xeu-rig/bringup.sh` (kdump armed with a real copy of 558 in
`/var/lib/kdump/boot/`), ping both ports, then `settled.sh apply`.
Build 553's `updates/` held sunrpc 7C99 (`c36fb6f294654`, the rtc
pool's floor); 558's `updates/` is empty, so check whether 558's own
sunrpc carries that commit before any run, and what `settled.sh`
audits for it.  Where things stood before the boot: FLAMEGRAPH rounds
232 to 235 (client 559 shows no regression; READ passes read about 80
on either client since 1 December, the drives in their slow state).

**After tardis2's boot into the kernel Mike builds from the tip with
TCP's change for RI (`938e97d2f1c1d`, 28 November), start at "Next
boot: RI's integrity with TCP's change" at the end of
`NFSD_TCP_WRITE_ZEROCOPY/FLAMEGRAPH/205-tx-volatile/README.md`:** the
boot's checks, then `ri-boot-205.sh` (an xeu with the read that
invalidates built for that kernel, integrity with forced loss), and RI
set aside after it until Xsight answers X10's question 8.  The
paragraph below is the boot before it.

**After tardis2's boot into the kernel Mike builds from
`kernel-7.3/canary-WIP7` (`776d31d1dc937`, 27 November), start at
"Stage 1: after the boot into Mike's kernel from the tip" in
`NFSD_TCP_WRITE_ZEROCOPY/FLAMEGRAPH/205-tx-volatile/README.md`:** the
TX idea's stage 1 (a reply's pages reused once the NIC has sent them,
`sunrpc.svc_reply_tx_volatile`, default N), integrity with forced loss
before any A/B.  **Then round 208 on the client (Mike, 27 November):
`nfs_fattr_init` and `nfs_pgheader_init`, then `sch_direct_xmit`**,
from round 207's profile: "What comes next" in
`NFSD_TCP_WRITE_ZEROCOPY/FLAMEGRAPH/207-client-profile/README.md`.

**Where READ stands (26 November, 21:00), start at
`NFSD_TCP_WRITE_ZEROCOPY/HANDOFF-read-1126.md`:** the marks, today's
four settled settings (256 KiB WRITEs at window 20, the client's RX
rings at 256, `tcp_limit_output_bytes` 128 KiB, `svc_rtc_send_max`
1.25 MiB), the limit (each drive command slowed by the memory once the
bytes in flight exceed the system cache), what has been tried, and
X10's email to Xsight early next week.

**After tardis2's reboot of 24 November into the gitlab kernel with
the rx_loan copy counters, start at
`NFSD_TCP_WRITE_ZEROCOPY/HANDOFF-reboot-rxloan.md`:** the boot's
checks, round 182's stack rebuilt against that kernel into its
`updates/` (Mike: "I need you to apply 182's changes to this new gitlab
kernel in updates/"), the passes, then the copy counters' cost against
round 179's 0.069 us a READ.

**After tardis2's power reset of 22 November, late (the host crashed
at 22:26 on a full root volume, and the boot after it lost both
ports), start at `NFSD_TCP_WRITE_ZEROCOPY/HANDOFF-reboot-after-crash-1122.md`:**
what was repaired in `.git`, the boot's checks, then round 177's
coalescing A/B and the counters-reverted A/B.

**If tardis2 went down or a suite failed during the run of every
KUnit suite (22 November, `FLAMEGRAPH/175-xfs-ilock/kunit-all.sh`),
start at `NFSD_TCP_WRITE_ZEROCOPY/HANDOFF-kunit-all.md`.**  Mike
asked for every suite on 22 November, `svc_rtc_kunit` included, after
its teardown's call to address 0 was fixed (`c029c67a3f285`).

**If tardis2 went down or the borrow suite failed while it ran with
the raised-cred cases (21 November, `FLAMEGRAPH/175-xfs-ilock/kunit-fhcred.sh`),
start at `NFSD_TCP_WRITE_ZEROCOPY/HANDOFF-kunit-fhcred.md`:** what the
two cases test, where the run's record is, what each failure means
and how to bring the host back.

**After tardis2's reboot of 21 November into the kernel built at
`ee747d2be4576` (the cleaned-up tip: round 172's batch and round 173's
flush commits in the kernel, no A/B switch, nothing in `updates/`),
start at `NFSD_TCP_WRITE_ZEROCOPY/HANDOFF-reboot-ee747d2.md`.**  The
paragraph below is the boot before it.

**After the reboot of 20 November (both hosts onto kernels built at
`5dff696b2c0b5`), start at
`NFSD_TCP_WRITE_ZEROCOPY/HANDOFF-reboot-5dff696.md`:** which commit
the kernels carry, the bring-up, what (if anything) goes in each
host's `updates/`, then the passes and one IOPS run.

**On tardis2 now (17 November, 19:20), start at "Handoff (17
November, 19:20): where IOPS stand" at the end of
`NFSD_TCP_WRITE_ZEROCOPY/IOPS.md`:** 4 KiB READs at 1.05 M IOPS on
David Flynn's setting, the client the limit on its workqueue lock, and
the client's boot into the canary-WIP tip (Mike is building it) the
next step.  The READ rate work's handoff before it is "Handoff (17
November, 10:00): where round 106 stands" at the end of
`NFSD_TCP_WRITE_ZEROCOPY/FLAMEGRAPH/106-pending-base/README.md`: the
promised count settled at 1.5 MiB (READ pass 79.24 GB/s, 80.39 on
io_uring with registered buffers).

**4 KiB random-READ IOPS and the client's scaling have their own
project document since 17 November (Mike):
`NFSD_TCP_WRITE_ZEROCOPY/IOPS.md`.**  It has where IOPS stand (1.05 M
on David Flynn's setting, `xeu-rig/settled-iops.sh`), what limits the
client (the workqueue pool lock rpciod and xprtiod share, t2-r880), the
canary-WIP commits that remove it, and the next steps once the client
runs the canary-WIP tip.

**WRITE throughput has its project document since 17 November (Mike):
`NFSD_TCP_WRITE_ZEROCOPY/WRITE.md`**: the WRITE pass on each client
build (77.8 GB/s on build 469, 75.0 on build 541), the client and
server commits and settings that carry a WRITE, and the TODO to recover
the client's WRITE path on build 541, which waits on IOPS (Mike: "I
don't want to take the time to do that at the expense of IOPS right
now").

**The client's build 559 runs FLAMEGRAPH rounds 264 and 265's NFS
client stack, H265, from its `updates/` since 4 December, 03:15 (Mike:
"yes, install H265 in the client's updates/"):** H259's stack below
with `588beb43ebe51` (an O_DIRECT READ completed where its reply is
handled, without a trip to nfsiod) and `016ddafa7e7eb` (a flexfiles DS
READ the same), built with `cbuild136.sh` in the client's
`/root/zc-ckern/H265`: nfs `9836D769B05FA5F3ED6705B`, sunrpc 4CA9 as
H259's, `zc-nfs.conf` as below.  Round 264: IOPS 4.66 M against 4.56,
WRITE pass t2-r2215 78.90, the client 2.5 us (3.0%) less a 256 KiB
READ; its READ passes read 77.87 to 78.60 beside H259's 77.13 to 81.61
on drives in their slow state (t2-r2224 to r2228).  H259 is kept in
the client's `/root/zc-ckern/updates-H259/`: to go back, its modules,
`COMMIT` and `README` into `updates/`, `depmod -a`, `cswap131.sh stock`.

**Before H265, the client's build 559 ran FLAMEGRAPH round 259's NFS client stack
from its `updates/` since 3 December, 02:30 (Mike: "keep FILE_SYNC;
keep it and install H259 in the client's updates/"):** the 17 modules
built with `cbuild136.sh` in the client's `/root/zc-ckern/H259` from 559's own
source (`origin/kernel-7.3/hs-7.3.7-18.canary`) with round 250's
`9acb465704eae` (an O_DIRECT READ's pages in one header over RPC),
round 251's `e53960baa3e8c` (LOCALIO's batch across bvec segments),
round 255's `2025e4fd3e502`, `e2b9c4b54b8be` (a NOWAIT READ from a bvec
batched too) and `76583e7beed01` (an I/O of one page not batched), and
round 258's `2caed5af57fce` (a batch's pages extracted without a
reference, pinned if user memory), and round 259's `313782f85c03b`
(an O_DIRECT WRITE's pages in one header over RPC, UNSTABLE, a batch
sent again whole FILE_SYNC when its COMMIT's verifier changed).  nfs
`1CE3BFC4266B80C46CF1190`, sunrpc `4CA9C7895BFF9DC6689D3E9` (559's
source, built from the devel headers), `COMMIT` and `README` beside
them.  `/etc/modprobe.d/zc-nfs.conf` sets `nfs.direct_read_batching=1`
and `nfs.direct_write_batching=1` at every load, and `settled.sh`
audits both at Y (a loaded nfs without a parameter audits BAD).  Round 250, on its stack H250b (nfs 44B7,
kept in the client's `/root/zc-ckern/updates-H250b/`): the client's CPU
a 256 KiB READ 89.5 us against 107.7, the READ rate the same, since
the server's mesh is the limit.  Round 255 on H255: IOPS 4.55 and 4.50
M against 4.35 and 4.52 on H250b, READ pass t2-r2156 81.83 GB/s, WRITE
pass t2-r2157 78.72.  Round 258 on H258: the client 85.7 us a READ
against 89.4 on H255, READ passes t2-r2181 and r2182 83.00 and 82.44,
WRITE pass t2-r2184 78.83.  Round 259 on H259: the client 49.0 us a
256 KiB WRITE against 90.1 with batching off, WRITE passes t2-r2186 and
r2187 78.98 and 78.75, the resend forced and checked on both hosts.  To
go back to H258 (nfs A21E, kept in the client's
`/root/zc-ckern/updates-H258/`), H255 (`updates-H255/`) or H250b: its
modules into `updates/`, `depmod -a`, `cswap131.sh stock`, and to H258
or before also `direct_write_batching=1` out of `zc-nfs.conf` and
`settled.sh`'s `CLI_MOD`.  To 559's own: remove the client's
`/lib/modules/7.3.7-18.hs.559.canary.el9.x86_64/updates/` and
`/etc/modprobe.d/zc-nfs.conf`, `depmod -a`, `cswap131.sh stock`, and
drop the item from `settled.sh`'s `CLI_MOD`.

**tardis2's build 558 runs kmod-xsight Release 18 from its RPM since 2
December, 03:06 (Mike: "keep it", then "build the driver in terms of
the update kmod-xsight rpm and install it in terms of that rather than
updates/"):** kernel-rpmtree `a330cfb` adds Patch16, xeu's
`tso_max_size` (256 KiB), and `settled.sh` holds tardis2's ports at
`GSO_MAX` 262144, so a READ reply goes out in 1.7 TSO skbs instead of
4.7 (FLAMEGRAPH round 243: 6.5 to 6.7 us less server CPU a READ, READ,
IOPS and WRITE passes held, fio verify clean).  xeu 472A; `updates/`
holds no xeu.  Builds 552 and 553 keep Release 17 kmods (rebuilt and
installed beside it with `rpm -ivh --oldpackage`, since `rpm -Uvh` of
one kernel's kmod-xsight erases every other kernel's: install a new
release for one kernel with `rpm -ivh`, after `rpm -e` of that
kernel's old one).

**tardis2's build 558 runs sunrpc FEAD from its `updates/` since 2
December, 02:00 (Mike: "keep it"):** `FEAD08D980F59D4267F27C2`, A70F's
source (below) with `eb86e77433932` ("SUNRPC: Prefetch the recycled
reply pages before taking them"), built with `build-sunrpc.sh` into
`/var/tmp/zc-run-logs/sunrpc-241-prefetch`, its 470 exports A70F's,
so it goes into `updates/` alone.  FLAMEGRAPH round 241:
`svc_reply_recycle_take` 1.13 to 1.15 us a READ against 2.68 to 2.83
on A70F; READ passes t2-r2078 and r2080 81.12 and 81.09, IOPS 4.50
and 4.53 M (A70F 4.54 twice), WRITE pass t2-r2085 79.04.  To go back
to A70F: `SUNRPC_KO=/var/tmp/zc-run-logs/sunrpc-237-mark/sunrpc/sunrpc.ko
./swap-sunrpc.sh`, `settled.sh apply`.

**tardis2's build 558 runs sunrpc A70F from its `updates/` since 1
December, 21:45 (Mike: "yes, keep it, install B in updates/"):**
`A70FBFDBDE45A913DC6BF25`, 558's own sunrpc source (HEAD's `net/sunrpc`
is `origin/kernel-7.3/hs-7.3.7-18.canary`'s, the rtc pool's floor
included) with `fbd95263895f8` ("DROP: SUNRPC: skip the discard mark
until svc_reply_tx_discard is set"), built with `build-sunrpc.sh` into
`/var/tmp/zc-run-logs/sunrpc-237-mark`, its exports 558's own 85BF's,
so it goes into `updates/` alone.  FLAMEGRAPH round 237: the RI
prototype's mark (0.90 us a READ with the switch off) gone, sunrpc's
stage 0.8 us a READ lower; WRITE pass t2-r2054 78.98 GB/s, READ pass
t2-r2055 79.48 (558's own six 78.76 to 80.94, the drives the limit),
IOPS 4.52 M; on A70F alone t2-r2063 to r2066: WRITE 78.87, READ
80.97 and 80.64 (558's own read 80.94 and 78.76 in the same pair),
IOPS 4.56 M, kept by Mike after them ("yes, keep A70F").  To go back:
remove `updates/sunrpc.ko`, `depmod -a`,
`SUNRPC_KO=none ./swap-sunrpc.sh`, `settled.sh apply`.  Build 553's
7C99, below, is not used on 558: 558's own sunrpc carries its commit.

**tardis2's build 553 runs sunrpc 7C99 from its `updates/` since 30
November (Mike: "yes, keep it"):** `7C993AE8AB6C048CA7827C0`, build
553's source (`938e97d2f1c1d`) with `c36fb6f294654` ("SUNRPC: Keep
spare run-to-completion rqsts above the thread count", the rtc pool's
floor half again the thread count, 1152 at 768 threads), built with
`build-sunrpc.sh` into `/var/tmp/zc-run-logs/sunrpc-225-k`, its
exports the kernel's own 4DC9's, so it goes into `updates/` alone.
FLAMEGRAPH round 225: IOPS 4.48 to 4.63 M with nfsd's L2 refills flat
at 223 to 244 a READ, against 4.46 to 4.47 M at 282 to 332 without it;
WRITE pass t2-r1978 78.85 GB/s, READ pass t2-r1979 80.59,
`svc_rtc_kunit` 47/47 with the pool tests of `9cdf2f65acbce`.  To go
back: remove `updates/sunrpc.ko`, `depmod -a`, `SUNRPC_KO=none
./swap-sunrpc.sh`, `settled.sh apply`.

**tardis2's reply page recycle at 128 since 24 November (Mike: "if 128
holds, settle it at 128 in settled.sh"): `settled.sh` holds
`sunrpc.svc_reply_recycle` at 128, so a sunrpc without it audits
BAD.**  At 1024, from 23 November, READ passes ran slow (80.90 to 81.70
GB/s, the rings 26 to 30%); at 128 they read 82.21 and 82.45 and IOPS
keeps the gain (FLAMEGRAPH round 181).  **Build 546's `updates/` holds
the stack of eight with sunrpc BEBF since 24 November (Mike: "The
change is a slam dunk.. it works.."):** `BEBFD8311197657450651EA`,
built from `69663cadec80c` with `build-svcstack.sh` into
`/var/tmp/zc-run-logs/svcstack-182-parked/stack`, 5C3E's source with
FLAMEGRAPH round 182's two commits (each CPU's rtc free list on a line
of its own, the parked count on those lines), and nfsd 3B32's source,
lockd, auth_rpcgss and the rest built against it, since the change to
`struct svc_rtc_pool` re-versions 289 of sunrpc's exports: so no other
`sunrpc.ko` or `nfsd.ko` goes into `updates/` alone, and
`swap-sunrpc.sh` with `STACK=` swaps the set whole.  **Build 550's `updates/` (the gitlab kernel with the rx_loan copy
counters, built at `9677f79cfb4c2`) holds the same eight since 24
November (Mike: "apply 182's changes to this new gitlab kernel in
updates/"):** rebuilt against it with `build-svcstack.sh` into
`/var/tmp/zc-run-logs/svcstack-550-182/stack` from the tree reset to
`origin/kernel-7.3/hs-7.3.3-16.canary`, whose sunrpc, nfsd and
`include/` are `69663cadec80c`'s; same source, so the same
srcversions (sunrpc BEBF, nfsd 3B32, lockd E80C, auth_rpcgss E068).
**Since 24 November, 14:05, its sunrpc is 3767** (FLAMEGRAPH round
184; Mike: "keep 3767"): `37670ED6708B44455DA35C3`, built from
`f6abd18635a83` with `build-sunrpc.sh` into
`/var/tmp/zc-run-logs/sunrpc-184-count`, BEBF's source with round
184's loop (an rtc pass takes the connection's next call itself, up to
four) and its two fixes (a synchronous reply counted against the send
bound, the FIFO sent when the pool runs empty), its exports BEBF's;
the set in `updates/` is `…/sunrpc-184-count/stackE`, the same eight
with that sunrpc.  It replaced FC56 (`FC56D9E8FBA1890A2C78E65`, the
loop alone, kept by Mike that morning, then found by the svc_rtc
suite to let the send bound slip for synchronous calls;
`…/sunrpc-183-again/stackB`).  BEBF's set stays in
`/var/tmp/zc-run-logs/svcstack-550-182/stack`.  **Since 24 November,
15:03, its sunrpc is EF5C** (round 184; Mike: "keep EF5C"):
`EF5C4F276ACB7ADF5A4CCA3`, 3767's source with `7d444f443f831` (the
rtc reply batch no longer warns when full), built with
`build-sunrpc.sh` into `/var/tmp/zc-run-logs/sunrpc-184-bvec`, its
exports BEBF's; the set is `…/sunrpc-184-bvec/stackF`, and 3767's
stays in `…/sunrpc-184-count/stackE`.  The stack before
BEBF, sunrpc 5C3E and nfsd 3B32, is kept in
`/var/tmp/zc-run-logs/kunit-svcrtc-182/stackA/`.  Before that it held sunrpc
5C3E (`5C3EB57139D50BC5C69EE53`, built from `e57fe55efa679` with
`build-sunrpc.sh` into `/var/tmp/zc-run-logs/sunrpc-180-stime`: AC4A's
source with FLAMEGRAPH round 180's `rq_stime` commit, its exports
F1BC's, kept by Mike on 23 November; AC4A, `AC4AFEBE290C83ACFEC76D6`
from `3efa5886d23fe`, is kept in
`/var/tmp/zc-run-logs/sunrpc-178-scanfix`) beside nfsd 3B32 (`3B322B07C681FF4DDC51542`, built
from `7ceb4978df57f` into `/var/tmp/zc-run-logs/nfsd-179-file`: D9A1's
source with FLAMEGRAPH round 179's lent `nfsd_file`; D9A1, the lent
dentry and `nfsd_file` flags, is kept in
`/var/tmp/zc-run-logs/nfsd-179-lend`, and FDC9 in
`/var/tmp/zc-run-logs/ab-lend-179/nfsd-FDC9.ko`).  At settled-iops.sh
it reads 3.77 to
3.80 M IOPS against 3.55 to 3.67 without it; the account is
`NFSD_TCP_WRITE_ZEROCOPY/FLAMEGRAPH/178-reply-recycle/README.md`.

**tardis2's settled setting since 17 November (Mike: "settle the
bound at 1.5 MiB in settled.sh, effectively replacing settled.sh with
pending-settled.sh"): FLAMEGRAPH round 105's base and round 106's
bound.**  `settled.sh` holds on tardis2 `svc_rtc_balance` Y, RFS
32768 (off since 27 November, FLAMEGRAPH round 206: IOPS 4.34 to 4.42 M
against 3.81 to 3.96, READ and WRITE held), `tcp_limit_output_bytes` 256 KiB (128 KiB since 26 November,
FLAMEGRAPH round 201) and `svc_rtc_send_max` 1.5 MiB (1.25 MiB since 26
November, round 201), and `common.sh`'s
`TWO_NCONN` is 16; `pending-settled.sh` now sets
nothing of its own.  Its passes are t2-r858 (WRITE, 77.83 GB/s) and
t2-r859 (READ, 79.24), and the account is
`NFSD_TCP_WRITE_ZEROCOPY/FLAMEGRAPH/106-pending-base/README.md`.  The
bound needs the promised count: build 534's `updates/` holds the whole
rebuilt stack with it (sunrpc `CFADF668BD58CB4A39A77E0`, nfsd
`603083CAF5F5B5E8DE898AC`, lockd `E80CADD7B3A4CF927760A78`, and five
more), built with `build-svcstack.sh` because the change to a struct
re-versions sunrpc's exports.  A sunrpc without the count (the earlier
`AF72…`, which `settled.sh` cannot tell from it) costs READs at the
bound (t2-r840: 67.75 at 512 KiB), so no other `sunrpc.ko` goes into
`updates/` without those three modules' build.

**tardis2's next boot (Mike, 17 November): build 534 with EFI pstore
(the one-shot entry `ofp-rocky-534-pstore.conf`) and, since then, the
promise stack above in `updates/`.  Start
at "Next boot: the hold-back fix on the rig" at the end of
`NFSD_TCP_WRITE_ZEROCOPY/FLAMEGRAPH/105-read-base/README.md`, then the
settled setting above; the
`svc_rtc_kunit` suite took the host down on 17 November and is not
to be run again until its crash is understood.**

**KUnit on tardis2, 18 November (Mike: "we do also need to actually
test the Kunit tests.. you wrote some recently for the export borrow
that were never tested", then "yes, and write a KUnit suite for the
auth borrow too"): the two borrow suites, `nfsd_export_borrow` (linked
into nfsd, run by swapping in a test nfsd) and `svcauth_unix_borrow`
(its own module), are run on the host with no client connected, each
step through `xeu-rig/step.sh` and committed before it runs.  Every
other suite stays off tardis2 as above; `svc_rtc_kunit` above all.
The account is round 111's README, "The borrow suites run".**

**Withdrawn (Mike, 17 November: "I'm not pursuing that gitlab build
given its unlikely to help"): the boot below.  tardis2 stays on build
534 with `sunrpc-nosplit-534`.**  ~~tardis2's next boot (Mike, 16
November, late): the kernel Mike builds on gitlab from the tip with
David Flynn's 15 READ-confinement patches.  Start at "Next boot: the kernel from the tip, READ
confinement again" at the end of
`NFSD_TCP_WRITE_ZEROCOPY/FLAMEGRAPH/104-rx-cpus/README.md`: the boot's
checks, the WRITE and READ passes, then `ab-reads.sh` (region_reads N
and Y in turns, the region's exact peak beside the rate).~~  The
paragraphs below are the boots before it.**

**tardis2's next boot (Mike, 16 November, 20:00): build 534 with
pseudo-NMI after a power reset, then the split's teardown made robust
(Mike: "focus on module teardown with split enabled").  Start at "Next:
the split's teardown made robust" at the end of
`NFSD_TCP_WRITE_ZEROCOPY/FLAMEGRAPH/104-rx-cpus/README.md`.  Save state
before every step (Mike: "I have explained this repeatedly today"):
`bringup.sh` runs `xeu-rig/crashlog.sh` (journal on disk, netconsole to
the client); every risky step goes through `xeu-rig/step.sh`, one
command to a step; commit what is about to run before running it.**

**tardis2's next boot (Mike, 16 November): build 534 with pseudo-NMI
(the one-shot entry `ofp-rocky-534-pnmi.conf`), to retry
`svc_rtc_tx_split` on one port after it hung the host on two (t2-r759,
nothing saved).  Start at "Next boot: build 534 with pseudo-NMI, the
split on one port" at the end of
`NFSD_TCP_WRITE_ZEROCOPY/FLAMEGRAPH/104-rx-cpus/README.md`.**
**Its first boot (16 November, 18:00) lost port a and ran nothing;
after the power reset start at "Next boot: after the power reset", the
last section of that README.**  The
split `sunrpc.ko` is in build 534's `updates/` (Mike: leave it there).

**tardis2's next two boots (Mike, 15 November): build 531 with `psi=0`,
then the kernel Mike builds on gitlab from the tip.  Start at "Next
boot (15 November)" at the top of
`NFSD_TCP_WRITE_ZEROCOPY/HANDOFF-tardis2-canary.md`.**  The first is
round 101 (`NFSD_TCP_WRITE_ZEROCOPY/FLAMEGRAPH/101-psi-off/README.md`),
a one-shot entry on the same kernel, so the `updates/` modules load
again: the DRC commits' `nfsd.ko` (round 100) and a `sunrpc.ko` with
`278b74ad8a0d9`, `2e2811d21f8c4` and `fe25e474fa3de` (round 104).
`settled.sh` holds nfsd's `rtc_read` at Y and `svc_rtc_cpus` at 8-55 on
tardis2 and audits that sunrpc for both, so a kernel without those
commits audits BAD.  The second carries all of them and round 104's
`ddb07c31c1b39` and `7bd353fb130ef` (`net.core.skb_tx_defer_max`,
freeing an acknowledged TCP skb on the CPU that built it), which only
a new kernel can test.  Every boot's checks: kdump armed, both ports
pinged, `settled.sh apply` ending in "the settled setting", and the
boot's outcome committed before any run.

**The held mark's A/B ran on the held-mark kernel's sixth boot (7
November, `t2-r198..r201`) and Mike kept the mark (`bb7fd3100c3b`):
"The sixth boot into it" in `NFSD_TCP_WRITE_ZEROCOPY/HANDOFF-tardis2-canary.md`.
The held-mark kernel is now tardis2's default (`ofp-rocky-held-514.conf`)
and the A/B kernel is gone from `/boot`.  **Stay on that boot (Mike, 7 November): it has
both ports, and a reboot risks losing one.  No reboot, no KUnit, no
reload of `xeu`: "Stay on this boot" in the same handoff.**  The paragraph below is the boot
plan it ran.**  (Mike lifted the no-reboot rule for the two boots of 15
November, above; no KUnit and no reload of `xeu` still hold.)

**After tardis2's next reboot (7 November) into the held-mark kernel (the
one-shot entry `ofp-rocky-held-514.conf`: build 514's source with "page_pool:
count the receive region's pages held and their peak", built on tardis2),
start at "Next boot: the region's held mark" in
`NFSD_TCP_WRITE_ZEROCOPY/HANDOFF-tardis2-canary.md`:** the boot's checks,
`bringup.sh`, `settled.sh apply`, the mark checked at rest, then
`/var/tmp/zc-run-logs/t2-514-canary/ab-held.sh`.  If
`/sys/module/page_pool/parameters/rx_region_held_mark` is missing, the boot
fell back to build 514: say so and stop.  On that kernel and every kernel
since build 512, the rig's old "region pages in use at most" (`pages -
min_free`) is not the peak and is not to be set beside 507's: read "What
twoport reports of the region" at the top of
`NFSD_TCP_WRITE_ZEROCOPY/xeu-rig/README.md` before any region figure.  The
A/B of the bulk return, the boot before it, was dropped on its cycles.

**After tardis2's reboot of 7 November into the A/B kernel (the one-shot
entry `ofp-rocky-ab-bulk-514.conf`: build 514's source with the bulk return
to the region's slot and its A/B switch, built on tardis2), start at "Next
boot: the A/B of the bulk return to the region's slot" in
`NFSD_TCP_WRITE_ZEROCOPY/HANDOFF-tardis2-canary.md`:** the boot's checks,
`bringup.sh`, `settled.sh apply`, then
`/var/tmp/zc-run-logs/t2-514-canary/ab-bulk.sh` and the keep or drop.  The
kernel is installed and the one-shot set; nothing is left to install.  If
`/sys/module/page_pool/parameters/rx_region_return_bulk_ab` is missing, the
boot fell back to build 514: say so and stop.  The paragraphs below are the
boots before it.

**After tardis2's next reboot, into build 507 again with
`irqchip.gicv3_pseudo_nmi=1` (4 November), start at "tardis2's next boot:
build 507 with pseudo-NMI" at the top of
`NFSD_TCP_WRITE_ZEROCOPY/xeu-rig/README.md`:** FLAMEGRAPH round 61's
profile, `FLAMEGRAPH/61-pseudo-nmi-507/README.md`, the next target chosen
from it. The paragraph below is the boot before it.

**After tardis2's reboot into the kernel built from `7a39dcaebc9b` (3
November; Mike builds it on gitlab), start at "tardis2's next boot: the
kernel with rounds 55 and 58's changes" at the top of
`NFSD_TCP_WRITE_ZEROCOPY/xeu-rig/README.md`:** the checks on the new
kernel (kdump armed, both A/B switches present, nothing from `updates/`),
then `FLAMEGRAPH/ab-switch.sh pp t2-r171` (round 58) and `blk t2-r172`
(round 55), and the keep or drop of each change. The paragraph below is
the handoff before it.

**After tardis2's reboot with four more SGL drives and its second port
(2026-11-02), start at the plan for round 55,
`NFSD_TCP_WRITE_ZEROCOPY/FLAMEGRAPH/55-nvme-sgl-walk/README.md`:**
bring-up, a new baseline (earlier figures are not comparable), a profile,
then a trace before any code. **Round 55 waits (Mike, 3 November): tardis2 now has eight
SGL drives on both ports, four a port, and its two-port setting is 12
connections a port at a 512 KiB held buffer on rings of 128 (`common.sh`'s
`TWO_RCVBUF` and `TWO_NCONN`; tardis1 keeps 16 at 384 KiB). The account is
`NFSD_TCP_WRITE_ZEROCOPY/FLAMEGRAPH/56-eight-sgl-two-ports/README.md`.** Round 54's expkey change is dropped, its
patches in `patches/dropped/` as 0007 to 0009; `updates/` holds round 53's
`sunrpc.ko` and no `nfsd.ko`.

**KUnit took tardis2 down three times on build 506 (2026-11-02), with
no dump and no oops: read "KUnit crashes on build 506" in
`NFSD_TCP_WRITE_ZEROCOPY/TESTING.md` before loading a suite.** The
svcsock suite at the tip has since run 52/52 alone on its real-service
fixture; the four together have not, and why kdump saved nothing is
still open. Kernel test code runs on the host (Mike: no guest for this),
so write down what was found and commit before each run: a crash takes
the session with it.

**Always run tardis1 in the mode that acts like enterprise storage
(Mike, 2026-10-12: "seriously: never forget this").** Advertise WCE=0
to Linux, so the sync to storage is elided, and leave the drives' own
write caches enabled: `/sys/block/<dev>/queue/write_cache` reads
`write through` on the eight data drives (and on `md0` and `md1`
when there were stripes). The
export stays `sync`; an `async` export is not the way to get this.
`xeu-rig/drive-cache.sh` applies and prints it, `twoport.sh` and
`sweep.sh` apply it at the start of a run, and
`/etc/udev/rules.d/99-zc-write-through.rules` sets it at boot. Check it
before any run. With the drives flushing (`write back`, everything on
the four-drive stripes before that date) each COMMIT flushes every
drive of the stripe and one port carries 36 GB/s where it otherwise
carries 43; those figures are not comparable with later ones.

**Every run on tardis1 is audited against
`NFSD_TCP_WRITE_ZEROCOPY/xeu-rig/settled.sh` and refuses to run off
it (Mike, 2026-10-14: "lock it down hard").** It holds the settled
setting in one place: where nfsd's threads and each port's ring,
async and transmit (XPS) work run, the sunrpc, xeu and nfsd settings
at rest and for the one-port and two-port settings, the region and
the drives' caches. A restart of nfs-server, any open of a port, a
reload of xeu and the svcsock KUnit suite each undid part of it on 14
October unseen, and every run on build 473 that day was thrown away
for it. After a boot and after anything that changes the host, run
`./settled.sh apply` and see it end in "the settled setting"; never
get past a BAD item by hand. A change to the setting is made in
`settled.sh`, after a run that shows why, and nowhere else.

**!!! Hammerspace's `irq_tuning.service` and `rps_xps_tuning.service`
are MASKED on tardis1 (Mike, 2026-10-14), and our tuning is TO BE
RECONCILED with them. !!!** Their E1 profile puts port a's interrupts
on CPUs 8-31 and port b's on 32-55, on nfsd's CPUs, writes its own
XPS map, and ran again on every reload of `xeu`, undoing
`settled.sh`'s layout. They are masked, not removed: the units, their
udev rule (`70-xeu-nic.rules`) and the irqbalance file they wrote are
in `/root/hs-tuning-units-masked-2026-10-14/` with how to put them
back, and `settled.sh` now sets the card's PCIe MaxReadReq of 512
that `irq_tuning` used to. Nothing measured on this rig says what
Hammerspace's own layout carries: before this work goes into
Hammerspace's product, the two layouts are to be measured against
each other and made one. Keep this note until that is done.

**Keep a run inside the drives' fast region (found 2026-10-12).** A
data drive takes about 625 GB at full rate from its last idle of 20 s.
Past that, any pause in the writes (0.3 s) leaves it at 4 GB/s for 25
to 55 s, and the drives decide the figure. So it is the length of a
run that matters, not rest: `twoport.sh` defaults to `WARM=15
RUNTIME=45` for it (two ports, four drives each); one port on its own
four needs `WARM=10 RUNTIME=25`, or all eight drives in `FS_A`. Read
`drives.txt` of every run (what each drive wrote, and `no drive
stepped down`) before believing its figure. `xeu-rig/drvchar.py` is
the local probe; the account is "What a drive takes" in
`NFSD_TCP_WRITE_ZEROCOPY/XEU_CONVERGENCE.md`.

**After the reboot into the build of the reworked tree (pushed
2026-10-14 at `32cf5556bd2e`), on tardis1 start at the first section
of
[`NFSD_TCP_WRITE_ZEROCOPY/xeu-rig/README.md`](NFSD_TCP_WRITE_ZEROCOPY/xeu-rig/README.md),
"15 October: the boot into the reworked tree — read this first"**: the
first checks on that kernel (the settled setting, the KUnit suites, no
regression against build 473) and what is still Mike's to decide. The
section after it, "13 October, evening", is the handoff before that. It is the handoff: where
copy mode stands (60.41 GB/s on two ports, 47.39 on one, the limit
on two ports being memory with the DIMMs fully populated), the two
pinned command lines, the rules for a run, what was decided that day
and is not to be undone from older text (`svc_tcp_rx_lowat=0`, no
`fq` on the client, the client reached at its management address
10.20.12.106), what a loaned byte costs in memory as measured that
evening (`NFSD_TCP_WRITE_ZEROCOPY/LOAN-PERFORMANCE.md`), and **the
next step (Mike): the series is rebased onto `v7.3-3` (after
7.3-rc7; done 2026-10-14, see "Branch workflow"), and on that kernel
the loan's memory-cost battery is to be run again with one-port and
two-port copy mode beside it to show no regression**. The paragraphs below that name earlier starting points
are history.

**Do not optimize copy mode at the loan's expense (Mike,
2026-10-13).** The loan path is to stay as fast as it can be, for
NVMe drives with SGLs when they come. Copy mode is at what a
piecewise copy carries on this machine (60 to 61 GB/s on two ports),
and the last 4% of it would take receive buffers in blocks, pools
outside the region or packed payloads, each of which a loan pays
for. Keep the receive path as a loan needs it: one frame to a
buffer, pages returned last in, first out, all inside the region.
The account is "The 4%" in
`NFSD_TCP_WRITE_ZEROCOPY/TRACING-NFSD-AND-XEU-MEMCPY-TIME.md`.

**Do not grow the region's footprint (Mike, 2026-10-25: "we cannot
afford to increase the region ... we need to avoid blowing out the L3
cache").** A change that saves CPU by holding more of the receive
region's pages in use is not kept, however much it saves: the pages
the ring and nfsd touch have to stay in the L3. Every change that
holds pages longer, returns them later or keeps more of them reports
the region's peak pages in use beside its saving, and one that raises
it is turned down or reworked to not. FLAMEGRAPH round 04 is the case:
`page_pool.rx_region_stack` 1024 saved the rings about 3 us a loaned
WRITE, for about 940 more pages (15 MiB) at peak, and was not kept;
`settled.sh` holds it at 0. The account is
`NFSD_TCP_WRITE_ZEROCOPY/FLAMEGRAPH/19-stack-and-drc/README.md`.

**The primary focus from the evening of 2026-10-08 (Mike): NFS writes
from the remote client as fast as they will go, near line rate.** On
tardis1 start at the first section of
[`NFSD_TCP_WRITE_ZEROCOPY/xeu-rig/README.md`](NFSD_TCP_WRITE_ZEROCOPY/xeu-rig/README.md)
("where it stands", written 2026-10-09 before a reboot into the kernel
built from `…-WIP3`: its section "The boot after build 461" is the
list to work from). **The direction is copy mode (Mike, 2026-10-09):
the direct copy carries 35.9 GB/s with a 1 MiB held receive buffer,
against 27.7 at 256 KiB and the loan's 30.3**, and a change is judged
as one of many and not by its own effect on the rate. The harness
turned deferred skb frees off until that afternoon. The account is
`XEU_CONVERGENCE.md` from "Build 461" to "The copy with a larger held
buffer". Then the "Hero" section of
[`NFSD_TCP_WRITE_ZEROCOPY/XEU_CONVERGENCE.md`](NFSD_TCP_WRITE_ZEROCOPY/XEU_CONVERGENCE.md):
what there is to reach for (the wire carries 48 GB/s, one drive takes
11.2), the brakes known to be on, the ladder
(`xeu-rig/plans/16k-7-hero.plan`) and where to look next. The 16 KiB
sizing results are its "16K" section. The step cell's verifying fio job
limits every cell near 2.3 GB/s; use `STEP_JOBS` for anything about
rate.

**Moving to another test host** (the 4K host, the 16K host, tardis1 at 64K): start with
[`NFSD_TCP_WRITE_ZEROCOPY/transplant/README.md`](NFSD_TCP_WRITE_ZEROCOPY/transplant/README.md)
-- bootstrap, config merge, build/install, preflight, the resumable test plan
(`run-testplan.sh`), what changes with page size, and the working rules for
this tree (they are not in a new host's Claude memory).  Anything committed on
a test host must pass `transplant/check-grouping.sh` (code, then KUnit, then
docs) before the work is handed back; regroup until it does.

**That rule is suspended on every test host (Mike, 2026-10-07): do not
worry about regrouping until he asks.** The branch was last regrouped
on 2026-11-04 ("Regrouped 4 November" above) and `check-grouping.sh
v7.3-11` passes on it. The regroup before that was on 2026-11-01 (the
tip before it is `.pre-regroup`, and `…-code`'s old stage is
`…-code.pre-regroup`). That day the code group went from 73 commits to 58 (Mike): ten
reverted or reverting commits dropped and five folded, with the kernel
source unchanged (the tips before are `.pre-fold`). Then to 60, laid
out by subsystem (the tips before are `.pre-subsys`): the two upstream
`Fixes:` commits that stand on their own first (the tips before are
`.pre-fixes-first`), then block, fs and loop, then core networking and `page_pool`, then SUNRPC, then
`nfs_common` and NFSD. **The order is what keeps loans safe, so keep
it:** only NFSD marks a procedure `pc_xdr_bvec`, so nothing is loaned
until after the budget that bounds loans is in, and the receive path
needs no switch or other gate before it. `svc_tcp_rx_loan_pages` and
`svc_tcp_rx_credit_factor` are gone from the whole series, tests
included. Nothing before the budget commit names a budget. Five more
were folded the same day, leaving 55 (the tips before are
`.pre-five-folds`). The re-hold's writes of TCP's `scaling_ratio` and
`rcv_ssthresh` moved from sunrpc into `tcp_sock_raise_rcv_window()`
beside the other TCP helpers (the tips before are `.pre-tcp-helper`):
the first kernel from this tree needs that export, so a `sunrpc.ko`
from it no longer loads on build 505. A
code or KUnit
commit at the tip from here on breaks that, which is expected until
Mike asks for the next regroup. Commit at the tip and stop: do not
offer a regroup. Claude's memory on the test hosts does not
persist, so this is the only place a new session will find it.

Start with the README before touching the series; it explains why each of the
three base-adaptation commits exists and how to reproduce the bisect walk.
