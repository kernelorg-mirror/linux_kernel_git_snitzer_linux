# Round 209: the PCIe controllers' steering table, for the drives' writes

Mike, 28 November: "yes, read xsl_core's steering code and draft the
plan".  Round 205 left one lever on the mesh that is both ours and
untried: the steering table of the E1's PCIe controllers, which
`xsl_core` writes at load.  The question behind it is round 205's:
why a drive's DMA write takes longer when fewer write-backs cross the
mesh (with RI, and with pages reused early), the bridge's write
tracker occupancy up 22%.  Steps 1 to 3 have run (below), and steps
4 to 6 are not needed.

## What the code says (kmod-xsight 2.0.1)

Read in `xsl-core-esdk-v2.0.1`: `epu_hw/ll_drivers/pcie_core_drv.[ch]`,
`epu_hw/arch/e1/reg/pciec_app_regs_api.h`, `xsl_rm_punit.c`,
`epu_hw/arch/e1/dev/e1_address_map.h`.

- **Each controller has two tables, one for inbound reads and one for
  inbound writes, of 16 entries each** (`PCIEC_APP_READ_STEER_TBL_*`,
  `..._WRITE_STEER_TBL_*`), each entry 8 bytes, reached by the app
  block's indirect access (`xmemreg_wr()` and `xmemreg_rd()` at offset
  32256, memory select 0 for reads; the same row-and-invoke protocol
  both ways).  An entry's fields:

  | Field | Bits | What the header says |
  |---|---|---|
  | ISMRB | 1 | IO-SAM MR bypass |
  | P2P | 1 | peer to peer |
  | DEST | 8 | destination |
  | RID_OVRD, RID | 1, 8 | override RID[15:8] |
  | STASH_OVRD, STASH | 1, 12 (11 used) | stash information |
  | ADDR_OVRD, ADDR_VAL | 1, 4 | override AxADDR[63:60] |
  | CACHE_OVRD, CACHE_VAL | 1, 4 | override AxCACHE[3:0] |
  | SNOOP_OVRD, SNOOP_VAL, DOMAIN_VAL | 1, 4, 2 | override AxSNOOP[3:0] and AxDOMAIN[1:0] |

- **The entry a transaction uses is bits 63:60 of its address after
  the inbound iATU** (`ENCODE_STEERING_TABLE_IDX_INTO_ADDR`, shift 60).
  `xsl_core` encodes index 1 into the target of every inbound iATU
  region it programs (`__xsl_rm_insert_iatu_address_values()`, the
  host-facing regions of a logical host).
- **`xsl_core` writes only entry 1**, read and write, on every
  controller of the valid P-Units (`xsl_punit_init()`): every override
  off except ADDR_OVRD, with ADDR_VAL 0, which clears the index bits
  again before the request reaches the mesh.  **Entry 0 is the SCP's**
  ("SCP initializes entry 0 in the iATU tables to direct transactions
  to HIU, so we need to use entry 1").  Entries 2 to 15 are not
  written by the driver.
- **The controllers are the P-Units' eight**: per P-Unit a x16 and
  three x4 (`PUNIT_CORE_ADDR()`: P-Unit 0 in IOB0 and IOB1, P-Unit 1
  in IOB4 and IOB5), and tardis2 has both P-Units (`valid eunits 3
  punits 3` at boot).  The two management controllers (`MNGPCIE0` in
  IOB9, `MNGPCIE1` in IOB6) are separate and not in the table code.

What follows from it, to be checked before anything is set:

- tardis2's eight data drives are on eight root complexes, segments
  `0000:00` to `0000:70`, one drive each; the boot drive (`0000:80`)
  and the USB controller (`0000:90`) are on two more.  **Eight and
  two matches the P-Units' eight controllers and the two management
  controllers, but nothing yet ties a drive to a controller.**
- A drive's DMA goes to a host address with bits 63:60 clear, and a
  root port has none of `xsl_core`'s inbound regions.  **If nothing
  else translates it, a drive's DMA uses entry 0, the SCP's, not the
  driver's entry 1.**  So "all overrides off" in round 205 is true of
  entry 1; what entry 0 holds is not known.
- STASH steers a write into a requester's cache (in Arm's CMN, the L2
  of a core); the NIC reads a READ's data, not a core, so a stash is
  not a candidate.  ISMRB, P2P, DEST, RID and ADDR are about where a
  request goes and who it says it is from, not about how the home
  node treats it, and are left as they are.  **CACHE (the write's
  allocate and bufferable hints) and SNOOP with DOMAIN (which CHI
  write it becomes: WriteUniqueFull, WriteUniquePtl, WriteNoSnoop)
  are the two that could change what a drive write costs at the home
  node.**

## The plan

Every step runs through `xeu-rig/step.sh`, is committed before it runs,
and has kdump armed.  Steps 1 to 3 change nothing.  No reload of
`xsl_core` or `xeu` is needed for any step: a small module of our own
does the reads and writes.

1. **A drive to a controller.**  For each P-Unit controller, read its
   root port's (DSP) secondary bus number through the controller's
   own config block, and match it against the bus each drive is on
   (`01`, `11` and so on to `71`).  Also note each controller's IOB
   against the row-5 bridges on round 205's mesh page, which carry
   two drives each, so it is known which controllers share a bridge.
2. **What the tables hold.**  A read-only module (`steerdump.ko`):
   map each controller's app block from the addresses in
   `e1_address_map.h`, and print entries 0 to 15 of both tables with
   their fields decoded, and the inbound iATU regions enabled on each.
   Run with no NFS client connected.  It writes only the indirect
   access's row and control registers, which `xsl_core` uses only at
   its load.  The output decides the rest: which entry the drives use,
   and what the SCP put in it.
3. **What a drive's write is on the mesh, to choose the override.**
   Step 2 says what the controller asks for (below); this step says
   what the home node gets, with the mesh's counters, at baseline and
   with pages reused early, no override: the row-5 I/O nodes' write
   requests, full lines against partial, their write tracker
   occupancy, and the home nodes' handling of them (round 205's
   events, plus the write-request types if the PMU has them).  It
   does not decide whether to try an override, only which: an
   override that changes nothing the counters show the home node
   doing is not worth an integrity run.
4. **Ask before setting.**  The step 2 dump, the step 3 counters and
   the override chosen go to Xsight with X10's question 7 (what entry
   0 is, and whether overriding it on a root port is supported).
   Nothing below runs before Mike says so.
5. **One override, one drive.**  Entry 0's write table on the one
   controller of one drive, its old value saved from step 2 and put
   back after; drives idle and no client connected when it is
   written.
   - Integrity first: fio with `verify` on that drive through the
     block device, buffered and direct, then through NFS as RI and
     RCI were checked, with no errors.  Because a wrong snoop or
     domain makes a drive's writes non-coherent, the first check is on
     the raw device of an unmounted drive, whose XFS is made again
     after (`/hs/nvmeN` holds only the rig's fio files; Mike to agree
     before it is wiped).
   - The mesh counters of step 3 on that drive's bridge against the
     others.
6. **All eight, then the passes.**  Only if step 5 is clean and shows
   the drive's writes changed: the same entry on all eight
   controllers, integrity again, then READ passes N, Y, N, Y with the
   frame against fio (104.58) and iperf3 (98.31), the WRITE pass
   (77.6) and one IOPS run, as every change on the READ path is
   checked.  A boot puts entry 0 back as the SCP sets it.

## What could go wrong

- **Silent corruption.**  A snoop or domain override that turns a
  drive's writes non-coherent leaves stale lines in the system cache,
  and the NIC sends old data.  Steps 5 and 6 check integrity before
  any rate, and step 5 does it off the filesystem first.
- **A hang.**  A bad entry can stall a controller's writes and with
  them the drive, or the mesh.  kdump is armed and the step is
  committed before it runs; a power reset can lose a port
  (`PORT-DEAD-AFTER-BOOT.md`).
- **Entry 0 is the SCP's.**  Overriding it is outside what the driver
  does, so step 4 asks Xsight first.

## Steps 1 and 2: what the tables hold (28 November, 18:52)

[steerdump.sh](steerdump.sh) with [steerdump/](steerdump/), loaded once
through `step.sh` with kdump armed and no NFS client connected; the
record is `/var/tmp/zc-run-logs/steerdump-209/` (`dump.txt`,
`drives.txt`).  No warning or error in the kernel log.

**Each drive has a P-Unit controller of its own** (the root port's
secondary bus, read in the controller's config block, against the bus
Linux has the drive on):

| Drive | Linux root port | Controller | IOB |
|---|---|---|---|
| nvme0 | `0000:00:00.0` | P-Unit 0 x4_0 | IOB0 |
| nvme1 | `0000:10:00.0` | P-Unit 0 x4_1 | IOB1 |
| nvme2 | `0000:20:00.0` | P-Unit 0 x4_2 | IOB1 |
| nvme3 | `0000:30:00.0` | P-Unit 0 x16 | IOB1 |
| nvme4 | `0000:40:00.0` | P-Unit 1 x4_0 | IOB5 |
| nvme5 | `0000:50:00.0` | P-Unit 1 x4_1 | IOB4 |
| nvme6 | `0000:60:00.0` | P-Unit 1 x4_2 | IOB4 |
| nvme7 | `0000:70:00.0` | P-Unit 1 x16 | IOB4 |

The boot drive (nvme8, `0000:80`) is on a management controller.
Against round 205's mesh page, (0,5) carries nvme0 and nvme3, so IOB0
and IOB1's x16; (2,5) nvme1 and nvme2, IOB1's two x4; (7,5) nvme5 and
nvme6, IOB4's two x4; (9,5) nvme4 and nvme7, IOB5 and IOB4's x16.

**No root port has an inbound iATU region enabled**, so a drive's DMA
keeps its address, bits 63:60 are 0, and **it uses entry 0**.  All
eight controllers hold the same:

| Entry | Table | Raw | Overrides set |
|---|---|---|---|
| 0 (SCP's) | read | `000106e000000000` | AxCACHE `0xb`; AxSNOOP `0x0`, AxDOMAIN `0x2` |
| 0 (SCP's) | write | `000107e000000000` | AxCACHE `0xf`; AxSNOOP `0x0`, AxDOMAIN `0x2` |
| 1 (xsl_core's) | both | `0000000100000000` | AxADDR[63:60] `0x0` only |
| 2 to 15 | both | 0 | none |

**So entry 0 is not "all off": the SCP sets the drives' cache and
snoop attributes.**  Read as AXI4 and ACE-Lite encode them (to be
confirmed by Xsight):

- A drive's **write** is AxCACHE `0xf`, write-back, read- and
  write-allocate: it allocates in the system cache, as the RI and
  reuse results already implied.  AxSNOOP 0 in an outer shareable
  domain (`0x2`) is a WriteUnique, coherent and of any size; the
  full-line form, WriteLineUnique, is AxSNOOP 1.
- A drive's **read** (a WRITE's data going to the drive) is AxCACHE
  `0xb`, write-back, no read-allocate, and AxSNOOP 0, a ReadOnce.

What that leaves to try:

- **Write allocation is already on.**  Turning it off is half of the
  cache bypass round 205 set aside: the drives' writes would go to
  memory and the NIC would read them back from there.
- **WriteLineUnique (AxSNOOP 1) is unsafe on the whole controller.**
  It tells the home node the whole line is written, which a READ's
  data (page aligned, in 512-byte blocks) is, but a drive also writes
  16-byte completion entries, and marked full they would overwrite
  their neighbours.  It could only apply to the data, through an
  inbound iATU region that sends the data buffers' addresses to
  another entry, and Linux does not place them anywhere such a region
  could name.
- **So step 3 decides whether there is anything left**: whether the
  CMN already turns the drives' WriteUniques of whole lines into
  WriteUniqueFull, or the home nodes treat them as partial (a merge
  for each line), which is the one cost an override could remove.

## Step 3: the drives' writes are whole lines, and nothing is fetched for them

Mike, 28 November: "yes, fix the page and do step 3".  The step's
question, whether the home nodes treat the drives' whole-line writes
as partial (a merge, with a read of the line from memory, for each),
is answered by round 205's own counters, so no load was run for it.
From "The I/O bridges with RI" in round 205's README (t2-r1848 and
r1849, the drives' four bridges, 30 s):

| | A, t2-r1848 | C, with RI, t2-r1849 |
|---|---|---|
| NFS READ GB/s | 81.47 | 75.43 |
| the drives' bridges' write requests (`rnid_wrt_alloc`), M/s | 1,268 | 1,182 |
| the same, as 64-byte lines, GB/s | 81.2 | 75.6 |
| memory, a byte sent | 1.14 | 0.25 |

- **One write request is one 64-byte line**: the requests times 64
  bytes are the rate the drives deliver, within 0.3%, at both.  A
  drive's write is not split into pieces smaller than a line.
- **Nothing is read from memory for them**: with RI, the NIC's reads
  leave no dirty line to write back, and the memory carries 0.25
  bytes for each byte sent.  A merge would read each line a drive
  writes, 1.0 a byte sent on its own.  So the home nodes take the
  drives' writes as whole lines, whichever CHI opcode carries them.

**So the steering table has no cost to remove for this question.**
Entry 0 already makes the writes write-back and allocating; they
arrive whole and are not merged; the overrides left (full-line
marking, no-allocate) are unsafe or are the bypass.  The 22% longer
hold of a drive's write in its bridge with RI (round 205) is not
in what a write is, but in how it is answered, and that stays X10's
question 8 for Xsight, now with this round's dump beside it.

The opcode itself (WriteUniqueFull or WriteUniquePtl) could still be
counted on the mesh's watchpoints (`arm_cmn` `watchpoint_up` on the
drives' crosspoints, REQ channel), but the field layout of a REQ flit
in a watchpoint group is in Arm's CMN-700 manual, not in the driver,
and it is not needed for the answer above.

Steps 4 to 6 are not run: with no cost for an override to remove,
there is nothing to ask Xsight to approve, and nothing about the table
to ask them at all (Mike, 28 November: "If not, just record in the
README for 209 and be done with it!").  The round is done.  The
steering table is dropped from round 205's mesh page, whose list of
what could change the picture keeps the routing and the ports' entries
into the mesh, and from X10's question 7 in
`xeu-rig/XSIGHT-FOLLOWUP.md`.
