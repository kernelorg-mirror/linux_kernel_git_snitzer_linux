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
