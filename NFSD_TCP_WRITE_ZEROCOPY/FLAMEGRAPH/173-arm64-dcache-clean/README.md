# Round 173: arm64's PG_dcache_clean on I/D-coherent CPUs

Mike, 20 November: "please develop a minimal change that disables the
flush dcache methods, curious why it isn't already disabled on arm64
.. so this seems like a generic MM change that needs pursing, make it
the next round to chase after chasing why X's slow runs were slow".
After round 172's slow X runs.  The idea is Trond's (round 172,
"Trond's idea").

## Why arm64 still does it

arm64's data caches behave as PIPT, so `flush_dcache_folio()` never
cleaned anything there: it clears `PG_dcache_clean`, and
`__sync_icache_dcache()` (from `__sync_cache_and_tags()` when a
present, user-executable PTE is set) cleans D to the PoU and
invalidates I for a folio whose bit is clear, then sets it.  The bit
saves that maintenance for folios the kernel has not written since.
Support for CTR_EL0.IDC and DIC patched the maintenance itself down to
barriers (`caches_clean_inval_pou_macro` in `arch/arm64/mm/cache.S`:
`dsb ishst` for IDC, `isb` for DIC) but left the tracking.  On such a
CPU (tardis2's report both at boot) each `flush_dcache_page()` still
reads the page (`page_folio()`, the flags) to manage a bit that saves
two barriers.  This is read from the code, not from its history.

## The change

`aed76972e027f` ("arm64: mm: Do not track PG_dcache_clean when I/D
caches are coherent", code), `arch/arm64/mm/flush.c` only:

- `cache_is_idc_dic()`: both caps, by `alternative_has_cap_unlikely()`
  as `icache_inval_all_pou()` tests DIC; false until the alternatives
  are applied, when the bit is tracked as before.
- `flush_dcache_page()` and `flush_dcache_folio()` return before
  touching the page when it holds.
- `__sync_icache_dcache()` runs `sync_icache_aliases()` (barriers only
  there) for every executable mapping when it holds, whatever the bit:
  a superset of the syncs it ran before.
- The exported symbols are unchanged.

It is in the kernel image (`arch/`), so it cannot go in `updates/`:
it needs a kernel build.  The saving on tardis2 is small, 0.065 µs raw
a READ in `svc_tcp_flush_pages()` (round 172), and every other
`flush_dcache_*` caller (the page cache's writes, iomap) gains too.

## Plan

1. Build `arch/arm64/mm/flush.o` with `CONFIG_WERROR=y` here (not
   during a run), and sparse if there is room.
2. Mike's kernel build from the tip, boot, the usual checks.
3. The profile at `settled-iops.sh` (round 165's `profile-net.sh`):
   `flush_dcache_page` gone from `svc_tcp_recvfrom`.
4. The passes and IOPS runs against round 172's X.
5. Upstream: arm64's maintainers (Catalin Marinas, Will Deacon) and
   linux-mm, with Trond's reasoning.

## First, SUNRPC alone (Mike: "possible introduce a wrapper that all of SUNRPC can use so that we can test the win in terms of a sunrpc only change first")

`bcfe43b0cf3e1` (`DROP:`): `rpc_flush_dcache_page()` in
`net/sunrpc/sunrpc.h`, used by all ten of SUNRPC's
`flush_dcache_page()` calls (svcsock 3, xdr 5, socklib, xprtsock);
it returns at once on arm64 with IDC and DIC, unless
`sunrpc.rpc_flush_dcache_skip_ab` (default Y) is N.  A module change,
so it goes in `updates/` with round 172's stack.  On the server only
`rq_pages` are concerned, never mapped executable; on a client a
page-cache page left marked clean could miss only the two barriers at
an exec mapping.  The client is x86, where it compiles to
`flush_dcache_page()`'s empty stub.

Plan for this part, after round 172's slow-X runs:

1. Build the stack (`build-svcstack.sh`), swap it in.
2. A/B, skip N against Y, alternating IOPS runs, with one profile at
   each to see `flush_dcache_page` leave `svc_tcp_recvfrom`.
3. The passes at Y.
Then the kernel build with `aed76972e027f` (Mike: "will reboot to new
kernel if that makes sense").

## The SUNRPC A/B: `ab-dcache.sh`

The stack, `build-svcstack.sh` from the tip (round 172's batch and
`bcfe43b0cf3e1`'s wrapper), in `/dev/shm/zc-svcstack-dcache`: sunrpc
`AECE72B5236B9B53BECB9F0`, nfsd `B427594DB28D068BB4E37C5`, no warning
but the compiler's version.  Swapped into build 545's `updates/` over
round 172's stack; N is `rpc_flush_dcache_skip_ab` N, Y skips.

- `profile-net.sh` at N (`t2-r1307`) and Y (`t2-r1308`), with the
  samples under `flush_dcache_*`;
- N Y N Y N Y IOPS runs, `t2-r1309` to r1314, each with round 172's
  slow-X capture (every connection twice inside the window, and the
  rtc_stats delta) in `$L/t2-r<n>/conn/`;
- the WRITE and READ passes at Y, `t2-r1315` and r1316.

## The full scope of the kernel change (Mike: "full scope the MM change for flush_dcache, will reboot to new kernel if that makes sense")

**Who gains.**  `flush_dcache_page()` and `flush_dcache_folio()` are
called on every page the kernel writes that user space may map: the
page cache's buffered writes (`fs/iomap/buffered-io.c` three sites,
`mm/filemap.c` four), the `highmem.h` copy and zero helpers
(`memcpy_to_page()`, `memzero_page()`, `folio_zero_*()`), CoW and huge
page clears (`mm/memory.c`), 38 files in `fs/` (NFS's receive among
them), 19 in `drivers/`, and in `net/` SUNRPC, xprtrdma
(`rpc_rdma.c`, which the SUNRPC wrapper does not reach), `af_packet`
and RDS.  On tardis2 each is a call and a read of the page's flags
that buys nothing.

**Which architectures.**  Fourteen set `ARCH_IMPLEMENTS_FLUSH_DCACHE_PAGE`
(arc, arm, arm64, m68k, microblaze, mips, nios2, openrisc, parisc,
powerpc, riscv, sh, sparc, xtensa); the rest already have empty
stubs.  Only arm64 has a run-time statement that the hardware keeps I
and D coherent (CTR_EL0.IDC and DIC).  riscv tracks `PG_dcache_clean`
the same way for its I-cache but has no such bit in its base ISA; the
others alias or flush.  So the change is arm64's, not a generic one:
the generic contract (an architecture with nothing to do has no-ops)
already holds, and arm64 is the one that could say at run time that
it has nothing to do and does not.

**Two forms.**

1. `aed76972e027f`, as committed: the out-of-line functions return
   before touching the page.  Small and ABI-neutral (modules built for
   the kernel before keep loading); a caller still pays the call.
2. Inline wrappers in `asm/cacheflush.h` that test the caps by
   alternative and call an out-of-line `__flush_dcache_folio()` only
   without them: no call at all in any caller, modules included.  The
   exported symbols change, so every module is rebuilt with the
   kernel (as they are for a new kernel anyway); arm64's maintainers
   may prefer it.

Measure with form 1 (or the SUNRPC wrapper, above) first.  A reboot
makes sense once the SUNRPC A/B shows what one site gains: the kernel
form reaches every caller, but on a READ IOPS run SUNRPC's receive is
the only hot one, so the kernel's gain on that run is about the
wrapper's.

## Form 2 chosen (Mike: "yes, I want inline wrappers that avoid the call from every caller")

`af078d5f66c66` ("arm64: mm: Inline flush_dcache_page() and
flush_dcache_folio()", code, on `aed76972e027f`): both are
`__always_inline` in `arch/arm64/include/asm/cacheflush.h`, test IDC
and DIC by alternative (`cache_is_idc_dic()`, moved there from
`flush.c`), and call the out-of-line `__flush_dcache_page()` or
`__flush_dcache_folio()` (exported in their place) only without both.
No arm64 code takes their addresses; `copypage.c`'s call is inlined
like any other.  Every module is rebuilt with the kernel, kmod-xsight
included.  To be built here (`flush.o` and a module that calls it) once
the A/B ends.

SUNRPC's wrapper is inline too (Mike: "can't the SUNRPC local wrapper
avoid the call?"): `rpc_flush_dcache_page()` is `static inline` in
`net/sunrpc/sunrpc.h`, so on tardis2 at Y each site reads the A/B
switch and takes two patched branches, and makes no call and no read
of the page.  The A/B measures what the kernel's form gives SUNRPC's
sites, less that one load.

## The loops that only flush (Mike: "are there tight loops in sunrpc code whose work is only focused on calling flush_dcache_*?  If so those loops could be elided")

Two: `svc_tcp_flush_pages()` (the received call's pages, one for a
READ, 64 for a 1 MiB WRITE at 16 KiB pages, or the loaned bvec table
with a `test_bit()` an entry) and the client's `xs_flush_bvec()` (a
`bvec_iter` over the reply's pages).  The other eight sites (xdr five,
socklib) are inside copy loops that do real work.

`9d709b4963d15` (`DROP:`): `rpc_flush_dcache_needed()` in `sunrpc.h`,
tested once before each of the two loops; `rpc_flush_dcache_page()`
uses it.  The inline kernel wrappers would not elide these loops
either: their test is an asm goto the compiler cannot see through, so
a loop would still walk every page.  That needs a predicate a caller
tests once, which is the one generic part of the push-down: a
`flush_dcache_needed()` in `include/linux/cacheflush.h`
(`ARCH_IMPLEMENTS_FLUSH_DCACHE_PAGE` by default, `!cache_is_idc_dic()`
on arm64) for SUNRPC, and any other flush-only loop, to use.

The A/B running (`ab-dcache.sh`) has the wrapper without the loop
skip; after it, the stack is rebuilt with `9d709b4963d15` and profiled
at Y to see `svc_tcp_flush_pages()` itself go.

**The order (Mike: "once its proven in SUNRPC we can push it down to
arm64"):** the SUNRPC A/B; then `aed76972e027f`, `af078d5f66c66` and
the generic `flush_dcache_needed()` built here with `CONFIG_WERROR=y`;
Mike's kernel build and the reboot; the `DROP:` commits dropped, SUNRPC
on `flush_dcache_needed()`; the same profile, IOPS runs and passes
against the wrapper's.

### `ab-dcache.sh`'s runs (20 November, 21:10 to 21:34), cut short

Mike: "just do one of each ARM N and Y, then shortciruit and quickly
pivot to testing [9d709b4963d15], effectively restarating 173 with the
A/B having B use 9d709b4963d15".  The script ended by itself at the
start of `t2-r1313`, after `settled-iops.sh` had applied the IOPS
setting and restarted nfsd and before the run wrote anything; neither
its log, dmesg nor the journal says why (it was already gone when a
SIGSTOP meant to stop it after r1313 reached it).  The IOPS setting was
left applied; `settled.sh apply` put the settled setting back.

| run | arm | IOPS | a / b M | replies a pass | server µs a READ | client µs |
|---|---|---|---|---|---|---|
| `t2-r1307` (profile) | N | 3.53 M | 1.73 / 1.80 | | | |
| `t2-r1308` (profile) | Y | 3.70 M | 1.84 / 1.87 | | | |
| `t2-r1309` | N | 3.39 M | 1.73 / 1.67 | 2.01 | 14.91 | 10.76 |
| `t2-r1310` | Y | 3.66 M | 1.81 / 1.85 | 3.07 | 13.64 | 10.49 |
| `t2-r1311` | N | 3.43 M | 1.79 / 1.64 | 1.97 | 14.74 | 10.64 |
| `t2-r1312` | Y | 3.70 M | 1.86 / 1.84 | 3.21 | 13.49 | 10.38 |

- **Profiles:** under `flush_dcache_*` 0.075 µs raw a READ at N,
  nothing at Y; TCP/IP send 1.89 and 1.52, all samples 17.29 and
  16.46 µs.
- **Every N run is in round 172's slow state** (about two replies a
  pass, one port low) **and every Y run is fast**: +8%, far more than
  the 0.075 µs the samples put under the flush.  Slow runs were 17% of
  round 172's X runs, so two N runs both slow by chance has odds of
  about 3%.  Either the flush costs more than its samples show (the
  pages' `struct page` lines, paid elsewhere) or this is chance; the
  restarted A/B, more pairs and Y first, decides.

## Restarted on `9d709b4963d15`: `ab-loops.sh`

The stack at `9d709b4963d15` (the loops skipped too), in
`/dev/shm/zc-svcstack-loops`: sunrpc `4E70F5DB493C8E09EB11127`, nfsd
`B427594DB28D068BB4E37C5`, no warning but the compiler's version.
Y N Y N Y N Y N, `t2-r1317` to r1324, Y first this time, each with the
slow-X capture; a profile at Y (`t2-r1325`); the passes at Y
(`t2-r1326`, r1327).  Run under `setsid nohup`, its log followed, since
what ended `ab-dcache.sh` is not known.

### `ab-loops.sh`'s runs (20 November, 21:38 to 22:20)

Stack sunrpc `4E70F5DB493C8E09EB11127`; round 172's batch at Y in all.
No run added a kernel warning; the audit after reads the settled
setting.

| run | arm | IOPS | a / b M | replies a pass | server µs a READ | client µs | connections < 120 MB/s |
|---|---|---|---|---|---|---|---|
| `t2-r1317` | Y | 3.60 M | 1.75 / 1.85 | 2.43 | 13.87 | 10.40 | 6 |
| `t2-r1318` | N | 3.63 M | 1.82 / 1.81 | 2.92 | 13.75 | 10.45 | 3 |
| `t2-r1319` | Y | 3.76 M | 1.92 / 1.84 | 3.21 | 13.45 | 10.34 | 3 |
| `t2-r1320` | N | 3.39 M | 1.68 / 1.71 | 2.24 | 14.73 | 10.76 | 4 (at 60) |
| `t2-r1321` | Y | 3.72 M | 1.89 / 1.84 | 3.24 | 13.42 | 10.45 | 3 |
| `t2-r1322` | N | 3.71 M | 1.89 / 1.82 | 3.28 | 13.46 | 10.48 | 3 |
| `t2-r1323` | Y | 3.74 M | 1.88 / 1.86 | 3.30 | 13.35 | 10.40 | 0 |
| `t2-r1324` | N | 3.73 M | 1.86 / 1.87 | 3.18 | 13.38 | 10.42 | 0 |

- **Y: 3.60 to 3.76 M, mean 3.71; N: 3.39 to 3.73, mean 3.62, or
  3.69 without its slow `t2-r1320`.**  The first set's "every N run
  slow" was chance: N had one slow run in four here, Y none (its
  `t2-r1317` is between).  Without the slow runs Y is about 0.02 M
  (0.5%) above N, inside the spread, as the 0.075 µs a READ of
  samples said.
- **Profile at Y (`t2-r1325`, 3.70 M):** 0.008 µs raw a READ left under
  `flush_dcache_*` or `svc_tcp_flush_pages` (its frame and the guard),
  against 0.075 at N in `t2-r1307`; all samples 16.22 µs.
- **Passes at Y:** WRITE `t2-r1326` 77.90 GB/s, PASS, no drive stepped
  down; READ `t2-r1327` 82.75 GB/s, PASS.  Against fio and iperf3: 79%
  of the drives' 104.58 GB/s, 84% of the wire's 98.31.

**What the per-connection capture shows of the slow runs (round
172).**  Each connection sends 60 to 290 MB/s in the window.  In a
slow run the whole distribution moves down (`t2-r1320`: 68 of the 96
connections at 140 to 160 MB/s, against 31 to 38 there in fast runs,
whose mass is at 160 to 180), with three or four connections at 60 to
100 MB/s in most runs, slowest in the slow ones; the two fastest runs
have none.  A shift of all of them points at something every
connection shares (the client's side, or the server's pools), not at
a few connections placed badly.

**So:** the SUNRPC skip is proven in the sense Mike asked, as far as
an A/B on this host can show: it removes the flush's 0.075 µs a READ
and costs nothing, and its IOPS gain is below the spread.  Next, the
push-down: the arm64 commits and a generic `flush_dcache_needed()`,
compiled here, then Mike's kernel build.

## The push-down (Mike: "once its proven in SUNRPC we can push it down to arm64")

- `bc041bec697eb` ("mm: Add flush_dcache_needed()", code):
  `include/linux/cacheflush.h` has `flush_dcache_needed()`,
  `ARCH_IMPLEMENTS_FLUSH_DCACHE_PAGE` by default; arm64's
  `asm/cacheflush.h` overrides it with `!cache_is_idc_dic()`.
- With `aed76972e027f` and `af078d5f66c66`, the kernel side is three
  commits.  SUNRPC moves onto `flush_dcache_needed()` and the two
  `DROP:` commits (`bcfe43b0cf3e1`, `9d709b4963d15`) go once a kernel
  with them runs: until then a module calling `flush_dcache_needed()`
  or the inline wrappers would not load (`__flush_dcache_page` is not
  exported by build 545).
- **Built here:** a tree in `/dev/shm/zc-kb` from build 545's config
  with `CONFIG_WERROR=y` (no sparse on tardis2): `arch/arm64/mm/flush.o`,
  `copypage.o`, `mm/filemap.o`, `memory.o`, `highmem.o`,
  `fs/iomap/buffered-io.o`, `lib/iov_iter.o`, SUNRPC's `svcsock.o`,
  `xprtsock.o`, `xdr.o`, `socklib.o`, NFS's `read.o`, `write.o` and
  `af_packet.o`: no error, no warning.  `flush.o` exports
  `__flush_dcache_page` and `__flush_dcache_folio`; callers reference
  only those, for CPUs without IDC and DIC.  The whole kernel and its
  modules are building now.
- **For the kernel build:** kmod-xsight is rebuilt against it, as for
  any kernel (`flush_dcache_page` is now an inline, not an export).
- **The whole kernel, built here (20 November, 22:28):** `vmlinux` and
  all 2127 modules of build 545's config from the tip, with
  `CONFIG_WERROR=y`: no error, no warning, modpost nothing undefined.
  `Module.symvers` exports `__flush_dcache_page` and
  `__flush_dcache_folio` and no longer `flush_dcache_page` or
  `flush_dcache_folio`.  (tardis2 has no `openssl`, so module signing
  was turned off in this check tree; the gitlab build signs as usual.)
- **Ready for Mike's kernel build from the tip.**  After the reboot:
  the boot's checks, kmod-xsight for the new kernel, then a commit
  reverting the two `DROP:` commits and moving SUNRPC's two loops onto
  `flush_dcache_needed()`, built with `build-svcstack.sh`; the profile
  (nothing under `flush_dcache_*`, and none in NFS's or iomap's
  frames), IOPS runs and the passes against `ab-loops.sh`'s Y.

## Folded into one arm64 patch (21 November; Mike: "one arm64 patch")

The kernel side is now two commits, the history from round 173's
first commit on rebased (tips before: `kernel-7.3/canary.pre-reword-1121`
and `.pre-fold-arm64-1121`):

| was | now |
|---|---|
| `aed76972e027f`, `af078d5f66c66`, arm64 half of `bc041bec697eb` | `b080c88ab9ae9` arm64: mm: Make flush_dcache_page() free when I/D caches are coherent |
| generic half of `bc041bec697eb` | `71df4a13fc0f9` mm: Add flush_dcache_needed() (first) |
| `bcfe43b0cf3e1` DROP (the wrapper) | `089ebd8d2e74b` |
| `9d709b4963d15` DROP (the loop skip) | `06590bffac8f4` |

The SHAs above this section are the old ones; the source of every
DROP commit is unchanged, so the stack in build 545's `updates/` is
still what `06590bffac8f4` builds.

What changed in the code: one export instead of two.
`flush_dcache_page()` is an inline call of `flush_dcache_folio()` on
the page's folio, so only `__flush_dcache_folio()` is exported (as
MIPS exports what its inline `flush_dcache_folio()` calls).  The arm64
commit's message now says why the test is I/D coherence and not
aliasing: arm64's data cache does not alias, so the flush only keeps
`PG_dcache_clean` for `__sync_icache_dcache()`.

**Built:** the tip's whole kernel and modules (build 545's config,
`CONFIG_WERROR=y`, signing off in the check tree), no error or warning,
and `Module.symvers` exports `__flush_dcache_folio` only; the arm64
commit alone, its flush and caller objects, also clean.

## Cleaned up for the gitlab build (21 November; Mike: "cleanup the code and fold commits, DROP commits, etc so that I can then build a new kernel with gitlab and then you don't have to do any hacks after the new kernel is built")

Since build 545's source, the history from `f8c0cca821dde` on is
rebased (tip before: `kernel-7.3/canary.pre-cleanup-1121`), so that the
kernel built from the tip carries the final code and nothing goes into
`updates/` after the boot.  Four code commits are left:

| commit | what | was |
|---|---|---|
| `2b90adb0e871a` | SUNRPC: Send an rtc drain's replies in one sendmsg | `f77381d3d4b47` with `aa2a02abf7a4e` folded in (region pages kept out, release first) |
| `df587446572da` | mm: Add flush_dcache_needed() | `71df4a13fc0f9` |
| `c30f7b2619cc2` | arm64: mm: Make flush_dcache_page() free when I/D caches are coherent | `b080c88ab9ae9` |
| `a7b247c54df4a` | SUNRPC: Skip the receive loops that only flush when flushing is free | the loop skips of `089ebd8d2e74b` and `06590bffac8f4` |

Dropped:

- the three SUNRPC commits of round 166 and their reverts
  (`46182fd957c09`, `ccf3e222ae4ec`, `b9fed9cc38938`; `2b17ea965a0da`,
  `dd7c28fae664d`, `2b788db940c45`): the pairs cancel, and none was in
  build 545;
- `9a6f06f62a5f8` (DROP: round 172's `svc_rtc_send_batch_ab`): the
  batch is always on, as it was by default;
- `089ebd8d2e74b` and `06590bffac8f4` (DROP: round 173's
  `rpc_flush_dcache_skip_ab`, `rpc_flush_dcache_needed()` and
  `rpc_flush_dcache_page()`): with the arm64 commit a coherent CPU makes
  no call for `flush_dcache_page()`, so SUNRPC's call sites are plain
  `flush_dcache_page()` again, and only the two loops that only flush
  (`svc_tcp_flush_pages()`, `xs_flush_bvec()`) test
  `flush_dcache_needed()`.

The docs commits are as they were, with new SHAs; the SHAs above this
section are the old ones.

**After the boot into that kernel** nothing is built or swapped: the
boot's checks, kmod-xsight for the new kernel, `settled.sh apply`
(neither `svc_rtc_send_batch_ab` nor `rpc_flush_dcache_skip_ab` exists
any more, so neither may be audited or set), then the profile (nothing
under `flush_dcache_*`, in SUNRPC, NFS or iomap), IOPS runs against
`ab-loops.sh`'s Y (3.60 to 3.76 M), and the WRITE and READ passes.

**Built:** the tip's whole kernel and modules (build 545's config,
`CONFIG_WERROR=y`, signing off in the check tree): no error or warning,
nothing undefined, and of the flushes only `__flush_dcache_folio` is
exported.  `net/sunrpc/`, `arch/arm64/mm/flush.o` and `mm/highmem.o` at
each of the other three code commits: clean.  The mm and arm64 commits
stay two (Mike: "just leave it").
