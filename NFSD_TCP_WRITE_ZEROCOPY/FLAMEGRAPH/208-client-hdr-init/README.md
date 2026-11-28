# Round 208: a READ's header and attributes on the client

Mike, 27 November: "start the new round on nfs_fattr_init and
nfs_pgheader_init and then sch_direct_xmit"; 28 November: "yes, start
round 208".  Round 207's profile of the client at 4.33 M IOPS
(t2-r1776) charged 0.233 us a READ to `nfs_fattr_init` and 0.181 to
`nfs_pgheader_init`, both on fio's CPU, 0.41 us of the client's 10.06.
Round 207 read them as "a READ's attributes and header cleared whole".
**They are not**: each is one locked instruction.  The first sections
are the reading the round asked for before any code; change 1 has
since run, is kept and is in the client's `updates/` ("Change 1", at
the end).

## Where the client stands

The client runs build 545 (`7.3.3-16.hs.545.canary.el9.x86_64`, 48
CPUs, x86 with NMIs, so a sample lands on the instruction after the
one that stalled), with the stack in its `updates/` built from
`0474c66d0e5fc` (its `COMMIT`: build 545's source `193e54d5f2918` with
rounds 165 to 167; nfs `948F5E2841950593C284CCA`).  This tree's
`fs/nfs/inode.c`, `pagelist.c`, `direct.c`, `read.c` and
`include/linux/nfs_xdr.h` are the same as that commit's.  The mount
is NFSv3, so `change_attr_type` is undefined and the generation
number below is the only order the client puts on attributes.

## What the profile says (perf annotate of t2-r1776)

Round 207's `perf.data` is still on the client
(`/dev/shm/zc-c161-1776.data`); `perf annotate` of the two symbols:

**`nfs_fattr_init`, 8,039 samples: 99.72% on the instruction after**

    lock xadd %rax, nfs_attr_generation_counter

that is `fattr->gencount = nfs_inc_attr_generation_counter()`.  The
other five stores (`valid`, `time_start`, the three names) take 0.2%.
`nfs_attr_generation_counter` is one `atomic_long_t` for the whole
client (`____cacheline_aligned_in_smp`), and every READ increments it
from whichever CPU fio runs on: at 4.4 M READs a second, one cache
line passed among 48 CPUs 4.4 M times a second, about one CPU's worth
(4.4 M x 0.233 us).

**`nfs_pgheader_init`: 97.58% on the instruction after**

    lock orb $0x1, 0x89(%rbx)

that is `set_bit(NFS_IOHDR_NOWAIT, &hdr->flags)` (fio's io_uring
READs set `pg_nowait`).  The bit is on the header being set up, which
no other CPU can see yet, so the line is not contended.  A locked
instruction on x86 waits for every store before it to reach the
cache, and the stores before it are the header's: it comes from
`kmem_cache_zalloc()` (`nfs_readhdr_alloc()`), which zeroes all of it
(about 1 KiB, 16 lines) and `nfs_pgheader_init` writes its first
fields.  **So the 0.18 us is most likely the header's lines being
fetched for writing, paid at the first locked instruction**, not the
bit itself.  The same function's pointer chase (`req` to its lock
context to its open context to `cred`) takes under 1%.

## What could change

1. **Set the header's flags without a lock until it is sent**
   (`__set_bit()` for `NFS_IOHDR_NOWAIT` and `NFS_IOHDR_NOWAIT_RPC` in
   `nfs_pgheader_init()`, and `NFS_IOHDR_ODIRECT` in
   `nfs_direct_pgio_init()`).  It is safe: the header is the caller's
   alone until its RPC is started.  It is small and could go upstream
   on its own.  But if the cost is the header's stores, removing the
   lock moves the wait to the next locked instruction (`get_dreq()`'s
   `atomic_inc()` in `nfs_direct_pgio_init()`, then `nfs_fattr_init`'s
   `lock xadd`) or lets the stores overlap with what follows; only a
   run says which.
2. **The generation counter.**  It orders a reply's attributes against
   the inode's last update: a reply is applied only if its RPC started
   after that (`nfs_inode_attrs_cmp_generic()`).  Taking a number from
   one counter at each RPC's start is what costs.  Two ways to keep
   the order with less, both changes to how NFS decides which
   attributes are newer, so each is for Mike, and upstream, to judge:
   - **Read the counter at an RPC's start, and increment it only when
     the inode is updated or a barrier is set**, a reply being newer
     if its number is at least the inode's.  Increments then come
     with updates, not with requests; whether a READ workload's
     replies update the inode often enough to bring the same
     contention back is to be measured.  Two RPCs started between the
     same two updates have the same number, and which of them is newer
     is lost: today the later start wins.
   - **Leave the counter, and not take a number for a READ's
     attributes at all** when nothing is to be ordered (a READ on a
     file no other RPC is changing): harder to state safely.
   Before either, **an A/B to price it**: a test-only kernel (a `DROP:`
   commit, never kept) that gives each READ a number from a per-CPU
   counter, which breaks the order and says only what removing the
   shared line is worth in IOPS.
3. **`sch_direct_xmit`** (0.11 us a READ, the client's qdisc lock on
   each transmit): the round's second part, after these.

## The steps

1. **Change 1 alone**, one code commit, built into the client's
   `updates/` as the stack is now (the current stack kept aside first,
   as the earlier ones are in `/root/zc-ckern/`), then the IOPS runs
   (`settled-iops.sh` and `nfs4k.sh` at iodepth 96, A and B in turns),
   a profile to see where the header's cost went, the WRITE pass
   (77.6) and the READ pass (77.6, framed against fio's 104.58 and
   iperf3's 98.31).
2. **The A/B pricing the counter**, on the client only, with the same
   IOPS runs.  If the shared line is worth little, change 2 is not
   pursued.
3. **Change 2**, only if step 2 says it is worth it and Mike picks a
   design.
4. **`sch_direct_xmit`.**

## Change 1: kept, too small to see (28 November, 19:28 to 19:50)

`ac8e88107b21d`, "NFS: Set a new pgio header's flags without atomic
operations" (written as `71f5205b7d088`, reworded at Mike's word to
drop the profile from its message; `ab-hdr.sh` and `passes-hdr.sh`
name the old SHA).  Built on the client from `0474c66d0e5fc`'s source
with the change, `/root/zc-ckern/HF` (`cbuild136.sh`, 17 modules,
compiler notes only): only `nfs.ko` differs from the stack in
`updates/`, nfs `3CA0F76EBA5CA58A299C280` against
`948F5E2841950593C284CCA`.  The two changed files compile with W=1 on
tardis2 against build 553 with no warning.

[ab-hdr.sh](ab-hdr.sh): B (the client's `updates/`) against H (the
change) in turns at `settled-iops.sh`, iodepth 96.  Mike stopped it
after two pairs ("the change is super minimal.. likely unable to be
seen on client or server.  Just keep it and move on to WRITE and READ
pass"), and [passes-hdr.sh](passes-hdr.sh) ran the passes on H.  The
setting audited clean before and after, and no run had a new kernel
warning.

| run | arm | IOPS | a / b M | p99 ms a / b | server us a READ | client us a READ |
|---|---|---|---|---|---|---|
| `t2-r1853` | B | 4.23 M | 2.07 / 2.16 | 3.03 / 2.87 | 11.65 | 10.10 |
| `t2-r1854` | H | 4.24 M | 2.07 / 2.16 | 3.10 / 2.80 | 11.62 | 10.08 |
| `t2-r1855` | B | 4.34 M | 2.17 / 2.17 | 2.93 / 2.87 | 11.65 | 9.95 |
| `t2-r1856` | H | 4.28 M | 2.19 / 2.09 | 2.77 / 3.00 | 11.66 | 10.09 |
| mean | B | 4.29 M | | | 11.65 | 10.03 |
| mean | H | 4.26 M | | | 11.64 | 10.09 |

(t2-r1856's CPU figures are worked out from its busy shares, 78% of
64 CPUs and 90% of 48, since the stopped script did not print them.)

- **No difference to see**: H's two runs sit between B's two in IOPS
  and in the client's CPU a READ.  Whether the header's stores moved
  to the next locked instruction was not profiled.
- **The passes on H**: WRITE `t2-r1857` **78.85 GB/s, PASS** (77.6),
  no drive stepped down; READ `t2-r1858` **81.37 GB/s, PASS** (77.6),
  78% of what the drives read with local fio (104.58) and 83% of what
  the ports send with iperf3 (98.31).  `read-check.sh` takes no memory
  or cache-fill counts, so the rest of the frame was not taken; the
  change is on the client, where the frame's server counts do not
  reach.

**Kept, and installed in the client's `updates/`** (Mike: "yes,
install in client's updates/ and write the README"): the 17 modules of
`/root/zc-ckern/HF` in
`/lib/modules/7.3.3-16.hs.545.canary.el9.x86_64/updates/`, with
`COMMIT` and `README` beside them, `depmod -a`, loaded with
`cswap131.sh stock` (nfs `3CA0F76EBA5CA58A299C280`, sunrpc
`3CECD056E5F3BA0A42D7359`); the stack before is in
`/root/zc-ckern/updates-0474c66d0e5fc/`.  The setting audits clean
after.

Step 2 followed (below).

## Step 2: what the generation counter costs, and why the test is not a design (28 November, 20:06 to 20:24)

The test change, `DROP: NFS: read the attribute generation counter at
an RPC's start`: `nfs_fattr_init()` reads the counter instead of
incrementing it, and `nfs_inc_attr_generation_counter()`, which every
barrier uses, returns the value from before its increment.  Built on
the client into `/root/zc-ckern/HG` from the stack in `updates/` (only
`nfs.ko` differs, nfs `5A86BE09FD1E98B19868C34`), never installed.
[ab-gen.sh](ab-gen.sh) was cut to two pairs (Mike: "only do 4 IOPS
runs, 2 A/B") and [ab-gen2.sh](ab-gen2.sh) finished it.  The setting
audited clean before and after, and no run had a new kernel warning.

| run | arm | IOPS | a / b M | p99 ms a / b | server us a READ | client us a READ |
|---|---|---|---|---|---|---|
| `t2-r1859` | B | 4.24 M | 2.04 / 2.20 | 3.10 / 2.80 | 11.62 | 10.19 |
| `t2-r1860` | G | 4.43 M | 2.23 / 2.19 | 2.77 / 2.80 | 11.56 | 9.64 |
| `t2-r1861` | B | 4.33 M | 2.15 / 2.18 | 2.93 / 2.90 | 11.68 | 9.98 |
| `t2-r1862` | G | 4.45 M | 2.20 / 2.25 | 2.77 / 2.67 | 11.51 | 9.49 |
| mean | B | 4.29 M | | | 11.65 | 10.09 |
| mean | G | 4.44 M | | | 11.54 | 9.57 |

The client profile on G, `t2-r1863` (4.37 M IOPS): `nfs_fattr_init`
and `nfs_pgheader_init` are no longer among fio's 60 costliest leaves
(each under 0.023 us a READ, against 0.233 and 0.181 in t2-r1776), and
fio's CPU a READ is 2.35 us against 2.55, the whole client's 9.88
against 10.06, the kworkers 7.11 against 7.02.  So of the two
functions' 0.41 us, about 0.20 us left fio's CPU; the rest went
elsewhere.  There is no profile of B with change 1, so the two changes
are not told apart in it.

- **The price: about 3.6% more IOPS and 0.2 to 0.5 us less of the
  client's CPU a READ**, both G runs above both B runs.

**Why the test change cannot be kept** (Mike: "Could there be
features that depend on not sharing generation number between RPCs?
... couldn't that cause a change to get dropped?").  Under it, two
RPCs started with no barrier between them share a number:

- **A reply that is not newer is not applied.**
  `nfs_refresh_inode_locked()` sends it to
  `nfs_check_inode_attributes()`, which only marks what differs (size,
  mtime, ctime, change, mode, nlink) invalid, so the new values wait
  for the next GETATTR: an extra call, a page cache that can be
  invalidated, and a stale size in between.  Deferred, not lost.
- **When a reply changes the attributes, today's code already sets a
  barrier newer than every RPC outstanding**, so a second reply after
  it is not newer either way.  The case the test changes is the other:
  the first reply changes nothing (a READ's) and the second carries a
  change (a WRITE's post-op attributes with a new size and mtime).
  Today the later RPC has the larger number and is applied at once;
  under the test it ties and waits for a GETATTR.  So a file read and
  written at once (a database, a shared file) changes behaviour; the
  rig's READ load never meets it, which is why the A/B shows only the
  gain.
- **On NFSv3 the generation number is the only order** the client puts
  on attributes; NFSv4 with a change attribute falls through to it on
  a tie.  The rig, and the case that matters most, is NFSv3.
- **A tie taken as newer is worse**: two WRITEs extending a file,
  their replies out of order, would set the size back.
- READDIRPLUS's number and the setattr, unlink and rename barriers
  keep their order under the test (each takes its own increment), but
  every caller has not been audited.

So the test prices the counter and is not a design.  A design would
need numbers in start order with no shared write (the monotonic clock,
with an increment only to break an exact tie, is one idea, and its
safety rests on that clock never going back between CPUs); it is not
pursued now.  **The `DROP:` commit is off the branch** (it was
`48b36df7fc69e`; the tip before is `kernel-7.3/canary.pre-drop-gen`),
and the patch is
[`patches/client/dropped/0001-DROP-NFS-read-the-attribute-generation-counter-at-an.patch`](../../patches/client/dropped/0001-DROP-NFS-read-the-attribute-generation-counter-at-an.patch).
`ab-gen.sh` and `ab-gen2.sh` name its old SHA.

Next (Mike: "move to sch_direct_xmit"): step 4, the client's qdisc
lock.

## Step 4: `sch_direct_xmit` is not a lock, and nothing is left to try

From t2-r1776's profile on the client: its data ports are mlx5 with 48
transmit queues each, every queue under its own `fq_codel`, and XPS
gives each CPU a queue of its own (tx-0 is CPU 0's alone), so no
queue's lock is shared.  `sch_direct_xmit`'s 0.11 us a READ is spread
over the function (no instruction above 13% of its samples), with
`__dev_xmit_skb` 0.06 more: the qdisc layer's own work for each
packet, about 0.17 us of the client's 10.06.  What would change it is
the qdisc, and that has been tried (Mike: "we've already been over
fq_codel before, and tried pfifo_fast it didn't win"); `noqueue` drops
sends when a queue stops (round 31).  So step 4 runs nothing.

**Round 208 is done**: change 1 kept and in the client's `updates/`,
the generation counter priced (about 3.6% IOPS) but its test not a
design, and the qdisc left as it is.
