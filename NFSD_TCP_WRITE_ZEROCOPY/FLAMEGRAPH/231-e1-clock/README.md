# Round 231: the E1 cores' clock under an IOPS run

## Why

David Flynn reports 4 KiB random-READ IOPS going from 5 M to 11 M by
"pinning the CPU clocks".  Mike, 1 December: "yes, measure the E1
cores' clock under an IOPS run".

What was looked up first:

- The client is pinned already.  It runs `intel_cpufreq` with the
  `performance` governor, min = max = 4100 MHz, tuned's
  `throughput-performance`, and `idle=poll processor.max_cstate=1
  intel_idle.max_cstate=0` on its command line (`settled.sh`'s
  `CLI_CMDLINE`; rounds 109 and 161).  Its 48 CPUs read 3500 to
  3600 MHz, the all-core turbo, and round 229's turbostat read
  3600 MHz in every pass.
- The server shows Linux no cpufreq driver, no CPPC table in ACPI
  and no cpuidle driver (`current_driver` none, so idle is plain WFI).
  Round 229 noted that it has no thermal zone or IPMI either.  No
  earlier round measured its clock.

So the server's clock is up to its firmware, and only the PMU can say
what it runs at.  At rest, a busy loop on an idle core counted 4.02 G
cycles in 2.01 s (2.0 GHz).  Idle cores counted about 36 k cycles a
second, so the cycle counter stops in WFI, and cycles over busy time
is the clock while busy.

## What it runs

`clock231.sh`, perf counting only (no kprobe or tracepoint):

1. At rest: a 3 s busy loop on CPUs 0, 16, 32, 48 and 63, cycles over
   task-clock.
2. One IOPS run at `settled-iops.sh` (`nfs4k.sh`, iodepth 96).  In
   the same 10 s window as the run's server mpstat, it takes `perf
   stat -a -A` cycles on each CPU, and `perf stat --per-thread` cycles
   and task-clock on every nfsd thread.  Each CPU's clock is its
   cycles over its busy share (100 less idle and iowait) of 10 s.
3. The busy loops again at rest.

## What would decide it

- If the cores run at 2.0 GHz under load as at rest, the server's
  clock is fixed, and pinning has nothing to give on the server.
- If they read lower under load, or vary from core to core, the
  firmware is scaling the clock.  That would be a question for Xsight:
  how to hold it.

## Results

t2-r2017, 1 December (record in `/var/tmp/zc-run-logs/clock-231/`):

| what | reads |
|---|---|
| busy loops at rest, before (CPUs 0, 16, 32, 48, 63) | 2.000 GHz on each |
| CPUs 90% busy or more during the load | 2.009 to 2.012 GHz |
| the 55 CPUs 50% busy or more | 2.009 to 2.42 GHz, median 2.09 |
| CPUs under 15% busy (odd CPUs 1 to 63) | 5.7 to 9.7 GHz (not a clock, see below) |
| busy loops at rest, after | 2.000 GHz on each |

**The E1 cores run at a fixed 2.0 GHz, under load as at rest.**  The
busiest CPUs, where the counting is cleanest, read 2.01 GHz, and no
CPU read below 2.0.  The readings above 2.0 grow as a CPU gets less
busy, so they are the method's error, not a faster clock: cycles
spent going into and out of idle count as idle in mpstat, and the
perf and mpstat windows are not exactly the same 10 s.  So the
firmware does not scale the server's clock, and there is nothing to
pin on the server.  With the client pinned too, David Flynn's gain
from pinning has no counterpart on this rig.

The nfsd threads' figure (1.6 GHz) is not usable.  They ran 35.7 ms
in all over the 10 s, since at the settled setting the READs run in
the rtc work items, not in nfsd threads, and with runs that short,
perf's counting is dominated by switching the counters.

The IOPS run itself read 4.11 M (ports 2.22 / 1.89 M; p99 2.93 and
5.47 ms; server 71% busy, client 85%; no new kernel warning), below
t2-r2016's 4.57 M the evening before.  It ran with perf counting on
every CPU and on 512 nfsd threads, whose counters switch at each
context switch, so it is not a measure of IOPS.  That perf caused the
drop is likely but not shown.  The host audited at the settled
setting after.

**The plain IOPS pass after it (Mike: "run a plain IOPS pass to confirm
4.5 M holds"), t2-r2018:** 4.41 M IOPS (ports 2.26 / 2.15 M),
completion ms mean / p99 1.18 / 2.80 and 1.24 / 3.33, server 76% busy
(busiest 95%), client 90% (busiest 100%), no new kernel warning, the
host at the settled setting after.  Below 4.5 M and below round 225's
4.48 to 4.63 M, with no perf running.  Port a read as t2-r2016 (2.26
against 2.27 M); port b read 2.15 against 2.30, with the longer tail.
In t2-r2017 port b was low too (1.89 M, p99 5.47 ms), so the perf
there was not the whole of its drop.

**One more plain pass (Mike: "run one more plain IOPS pass"),
t2-r2019:** 4.57 M IOPS (ports 2.32 / 2.24 M), completion ms mean /
p99 1.15 / 2.70 and 1.19 / 2.80, server 77% busy (busiest 96%),
client 90% (busiest 100%), no new kernel warning, the host at the
settled setting after.  4.5 M holds: t2-r2018's 4.41 M was the spread
from run to run, not a change in the host.
