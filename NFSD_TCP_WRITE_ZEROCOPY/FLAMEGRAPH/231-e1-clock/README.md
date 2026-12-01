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
