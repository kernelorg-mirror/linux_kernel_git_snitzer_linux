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
