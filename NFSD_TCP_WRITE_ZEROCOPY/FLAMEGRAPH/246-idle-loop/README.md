# Round 246: what the server's idle loop is under READs

## Why

Mike, 2 December: "do both, start with the idle loop" (the idle loop,
then round 244's 64 against 256 KiB A/B again in counted cycles).
Round 245's counted-cycles check (t2-r2102) found 21.12 k cycles a
READ on nfsd's CPUs (8-55) and 10.55 on the rings' in the idle loop:
a third of nfsd's CPUs' cycles, about 10.6 us a READ at 2.0 GHz, which
no stage table has shown, because `stages.awk` leaves idle samples
out.

## What earlier rounds found

- **Round 40** (WRITEs, build 499): `default_idle_call` held 27.9% of
  nfsd's cycle samples.
- **Rounds 48, 49 and 61** (WRITEs, a pseudo-NMI boot): hard
  interrupts are 25 to 28 k cycles a WRITE, 96 to 98% of them taken on
  an idle CPU.  **Without pseudo-NMI, a sample taken in an interrupt
  of the idle task lands after it, on the idle stack.**  The idle task
  without interrupts was 69.2 k, of it `cpu_do_idle` 52.7 k.  Round
  61: nohz's tick on idle entry 0.76 k, cpuidle 0.75 k (the clock reads
  alone).
- **Round 231**: at rest an idle core counts about 36 k cycles a
  second, so the cycle counter stops in WFI; there is no cpuidle
  driver, so idle is plain WFI.
- This boot (558) has no pseudo-NMI on its command line: `stages.awk`'s
  "IRQ, IPI, timer" stage reads 0.00 (t2-r2102), so every hard
  interrupt's cycles are charged where interrupts are unmasked, and
  for one taken in idle that is the idle loop.  No
  `CONFIG_IRQ_TIME_ACCOUNTING`, and schedstats are off.  The kernel
  has `CONFIG_NO_HZ_FULL` (no `nohz_full=` CPUs) and HZ 100.

So the idle loop's 21 k is likely three things: hard interrupts taken
in idle, the idle task's own work (`schedule_idle`, nohz's tick
stopped and restarted, RCU), and WFI's entry and exit.  This round
sizes each.

## What it runs

[`idle246.sh`](idle246.sh) `2103 2104`, at the settled setting
(sunrpc FEAD, kmod-xsight Release 18, GSO 256 KiB), nothing changed:

1. **cal**, at rest: [`wake246.c`](wake246.c) sleeps D us at a time
   (`clock_nanosleep`, timer slack 1 ns), pinned to CPU 30, for D from
   2 to 4000, under `perf stat` (cycles, instructions,
   `power:cpu_idle`).  If the counter runs in WFI, cycles a wake grow
   with D at up to 2,000 a us; if not, they are flat, and the flat
   value is what one sleep and wake costs.
2. **prof**, t2-r2103: `prof-read.sh` with `KEEP_DATA=1` (new: it
   leaves the server's `perf.data` in `/dev/shm`), then
   [`idle246.awk`](idle246.awk) splits the idle samples by the part of
   the idle loop they are in, the frame under `do_idle`, and leaf with
   its offset.  It also writes idle flame graphs.
3. **count**, t2-r2104: a READ pass with, in the same 8 s window,
   tracepoint counts on each CPU group (idle entries, switches,
   wakeups, hard interrupts, IPIs, softirqs, hrtimers) and
   `/proc/interrupts` by kind, a READ.  Then, in a 5 s window of its
   own, bpftrace's idle periods on nfsd's CPUs (the length of each).

What would decide it: the 21 k shared among interrupts, idle-task
work and WFI's entry and exit, from the profile's split, the counts a
READ, and the calibration's cost a sleep.  Then the next step is
chosen by which share is large.  This is a measurement only: no path
changes, so there is no WRITE pass.  Both runs are READ passes of the
settled setting.

## Results

### 1. The calibration at rest (`t2-r2103-cal.txt`, 2 December, 12:27)

| sleep D, us | wall ns a wake | counted cycles a wake | instructions a wake | idle entries a wake |
|---|---|---|---|---|
| 2 | 4,388 | 7,111 | 13,536 | 0.98 |
| 5 | 7,369 | 7,026 | 13,445 | 1.00 |
| 10 | 12,351 | 6,988 | 13,447 | 1.00 |
| 20 | 22,362 | 7,067 | 13,596 | 1.00 |
| 40 | 42,373 | 7,113 | 13,604 | 1.00 |
| 80 | 82,383 | 7,206 | 13,684 | 1.01 |
| 160 | 162,397 | 7,306 | 13,903 | 1.02 |
| 320 | 322,429 | 7,561 | 14,186 | 1.03 |
| 1000 | 1,002,557 | 8,840 | 15,528 | 1.10 |
| 4000 | 4,002,883 | 13,573 | 19,464 | 1.40 |

**The counter does not run in WFI:** from 2 to 160 us of sleep,
cycles a wake stay at 7.0 to 7.3 k, where a counter running in WFI
would have added 2,000 a us (320 k at 160 us).  The small rise from
320 us on is other wakes of the same CPU (idle entries a wake 1.03 to
1.40), not the wait.  So **one sleep and wake of a thread on an
otherwise idle E1 core costs about 7.0 k cycles (3.5 us) and 13.5 k
instructions**, everything in it counted: the timer interrupt, the
wake, the switch in and out, idle's entry and exit, and the sleeper's
own `clock_nanosleep` and `clock_gettime`.  The 21 k cycles a READ in
round 245's idle loop are therefore work, not waiting: about three
such sleeps' worth a READ.

### 2. The idle loop split (t2-r2103, 2 December, 12:28 to 12:34)

**t2-r2103: PASS, 82.11 GB/s**, drives a 10.0 to 10.1, b 10.4 to
10.6 GB/s each, no new kernel warning.  The check holds again: nfsd's
CPUs 47.74 staged + 23.43 idle loop = 71.17 against perf stat's 71.34
k cycles a READ; rings 37.61 + 12.56 = 50.17 against 50.11; client
549.38 against 549.25.  (nfsd's CPUs are 8 k higher a READ than
t2-r2102's 63.11 at the same setting.)

| part of the idle loop, k cycles a READ | nfsd CPUs | rings |
|---|---|---|
| `default_idle_call`, outside `arch_cpu_idle` | 19.33 | 12.50 |
| `schedule_idle` | 3.61 | 0.01 |
| nohz's tick stopped and restarted | 0.24 | 0.00 |
| the rest of `do_idle` | 0.15 | 0.01 |
| **all** | **23.32** | **12.52** |

**Nearly all of it is on two instructions:** `default_idle_call+0x38`
(19.27 k on nfsd's CPUs, 12.41 k on the rings') and
`finish_task_switch+0xa8` (3.50 k, under `schedule_idle`).  Each is
the instruction just after `msr daifclr, #0x3`, where interrupts are
unmasked: after `arch_cpu_idle` returns from WFI, and at the end of a
switch out of idle.  Without pseudo-NMI the PMU's overflow interrupt
waits behind the mask, so a sample lands there for every cycle spent
with interrupts masked before it.  The 19.3 k is that path: idle's way
out of WFI and, above all, **the hard interrupt that woke the CPU,
handled at the unmask** (the device's interrupt is taken first, and
the PMU's after it returns).  The 3.5 k is the masked half of the
switch out of idle (`__schedule`'s run-queue lock held with interrupts
off).  nohz's tick and the rest of the idle loop proper are 0.4 k.

So round 245's "idle loop" is not idle's cost: it is **hard
interrupts on idle CPUs, about 19 k cycles a READ on nfsd's CPUs and
12 k on the rings'**, as rounds 48 and 61 found for WRITEs (25 to 28
k, 96 to 98% on idle CPUs).  Which interrupts, and how many a READ,
is step 3.

### 3. The counts (t2-r2104, 2 December, 12:34 to 12:39)

**t2-r2104: PASS, 82.25 GB/s**, no new kernel warning.  Events a
READ in the 8 s window (2,505,683 READs), from tracepoints
(`power:cpu_idle` halved to give idle periods) and `/proc/interrupts`:

| a READ | nfsd CPUs | rings |
|---|---|---|
| idle periods (entries) | 1.54 | 3.45 |
| context switches | 3.10 | 0.00 |
| wakeups | 1.55 | 0.00 |
| hard interrupt handlers (`irq_handler_entry`) | 1.83 | 3.48 |
| of them NVMe (`/proc/interrupts`) | 1.34 | 0 |
| of them the NIC | 0 | 0.22 |
| the arch timer (`/proc/interrupts`) | 0.02 | 4.48 |
| hrtimers expired | 0.01 | 3.32 |
| IPIs (`ipi_entry`; function call IPIs in `/proc/interrupts` 1.10) | 0.82 | 0.00 |
| softirqs | 0.01 | 4.46 |

bpftrace's idle periods on nfsd's CPUs (a 5 s window of their own,
the counts stopped): mean 76 us, most 16 to 128 us (the mode 32 to 64),
under 1% above 256 us.

## Conclusion

**Round 245's "idle loop" is the cost of waking idle CPUs, nearly all
of it hard interrupts, charged where interrupts are unmasked.**  On
nfsd's CPUs each READ brings 1.54 wakes from idle: an NVMe completion
(1.34 a READ) or an IPI (about 1, the wake of an nfsd thread on
another CPU).  The masked path is 19.3 k cycles a READ, **about 12.5 k
a wake from idle**, and the masked half of the switch from idle to the
woken thread another 2.3 k each.  That is nearly twice what a whole
sleep and wake costs at rest (7.0 k, step 1), whose interrupt is a
bare timer.  So the NVMe interrupt's completion work (round 61:
`blk_mq_end_request_batch`, iomap's dio end, the wake) is most of it.
On the rings, 3.45 wakes a READ cost 12.4 k, 3.6 k each: NAPI's
deferral hrtimer (`napi_defer_hard_irqs` 2, `gro_flush_timeout` 10
us, the settled setting since round 44), 4.48 timer interrupts a READ
against 0.22 of the NIC's own.  WFI itself, nohz's tick and the rest
of the idle loop cost nothing to speak of (0.4 k).

**The levers there are, and what earlier rounds found:**

- **Fewer NVMe interrupts:** the drives' coalescing, feature 0x08.
  Round 47 (WRITEs) did not keep it: it held completions far past the
  setting, at +137 us at 1 MiB.  Round 177's threshold 3 cost the READ
  pass 1.4 GB/s (80.99) and the WRITE pass 1.1 (76.77), so it is held
  for IOPS only, in `settled-iops.sh`.  Not for this setting.
- **Polled completions** (`nvme.poll_queues`, `IOCB_HIPRI`): round 100
  stopped before any code, because a WRITE's bios are split and so
  cannot be polled.  A 256 KiB READ is one command at the drives'
  MDTS, so READs could be polled.  But it needs a boot with poll
  queues, and it turns the thread's sleep into spinning on CPUs mostly
  idle; `nfsv3-max-iops-agent-instructions` found polling cost 65% CPU
  for fewer IOPS.  Not tried for READs.
- **Fewer wakes on another CPU** (the IPIs): rounds 40 and 49 worked
  the wake path and fewer nfsd CPUs; interrupts moved but did not fall.
- **Which interrupt costs what** needs a pseudo-NMI boot
  (`irqchip.gicv3_pseudo_nmi=1`, as rounds 48 and 61): without it this
  split cannot be made finer.

READs are not limited here: the drives are, at 10.0 to 10.6 GB/s
each.  This is CPU cost on CPUs mostly idle, and in these terms what
it buys is IOPS.

What the stage tables mean from here: on this boot, "IRQ, IPI, timer"
reads 0 and the interrupts' cycles are in the idle loop line, which
`prof-read.sh` now reports beside the stages.  The 1.34 NVMe
interrupts a READ for one 256 KiB command each is not explained here.
