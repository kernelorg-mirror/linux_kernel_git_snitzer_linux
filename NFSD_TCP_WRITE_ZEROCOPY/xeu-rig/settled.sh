#!/bin/bash
# settled.sh - the settled setting of the rig on tardis1 and tardis2, in one
# place, and the audit every test runs against it (Mike, 14 October: "lock it
# down hard").  Nothing here is to be left to boot order, a service's default
# or the last run.
#
# tardis2 (from 17 October) has the same card, CPUs and client, and is held
# to the same setting except where common.sh's host block says otherwise:
# its eight DPRP5 data drives with SGLs (nvme0 to nvme7; nvme8 is its boot
# drive), both ports since 2 November, its own addresses, no tuned (the sysctls below are
# held by apply and by /etc/sysctl.d/90-zc-settled.conf) and none of
# Hammerspace's services (nfsd's 512 threads come from /etc/nfs.conf and are
# pinned by place).
#
#   settled.sh audit <mode>  check the live state; print every item, and
#                            exit 1 if any differs from what <mode> expects
#   settled.sh place [a] [b] put the CPU layout in place, for nfsd and the
#                            ports named (the host's ports): after anything that opens a
#                            port, and safe while a run is under way
#   settled.sh apply         place, put the resting module settings in
#                            place, then audit "rest"
#   settled.sh show          the live state, one line an item, for a record
#
# Modes:
#   rest   no load: both ports at four rings of 256, the module settings
#          of /etc/modprobe.d (the one-port setting's), nothing connected
#   two    a two-port run at the two-port setting: rings of 128 on both
#          ports, common.sh's TWO_RCVBUF held buffer (512 KiB on tardis2,
#          384 KiB on tardis1), no linger; twoport.sh mounts TWO_NCONN
#          connections a port (12 on tardis2, 16 on tardis1)
#   one    a one-port run at the one-port setting: rings of 256, a 1 MiB
#          held buffer (no linger since 15 October, when it was dropped)
#   cell   a loan sweep's cell on port a: its plan line sets the rings, the
#          held buffer and the budget, passed as EXP_ENTRIES_A, EXP_RCVBUF,
#          EXP_BUDGET, EXP_BUDGET_RESERVE and EXP_LINGER
# EXP_SKB_DEFER_MAX holds net.core.skb_defer_max to a run's SKB_DEFER_MAX=.
# EXP_SRV_QDISC holds the server ports' qdisc to a run's SRV_QDISC=.
# EXP_NOTRACK=absent holds a run to no zc_notrack table (twoport.sh's NOTRACK=absent).
# EXP_NETAVARK=present holds a run to podman's netavark table with no container
# (FLAMEGRAPH round 37's replay of round 01, whose host had it).
# EXP_GRO_MAX holds the server ports' GRO max sizes to a run's GRO_MAX=.
# EXP_GSO_MAX holds the server ports' GSO max sizes (and apply sets them)
# to another size than GSO_MAX (FLAMEGRAPH round 243).
# EXP_RINGS holds the ports' ring count to a run's RINGS= (with EXP_LAYOUT).
# EXP_REFILL holds xeu's rx_refill_thresh to a run's REFILL= instead of 8,
# and EXP_XEU_<parameter> (exported) holds any xeu parameter to a value, for
# a host whose xeu was loaded off the setting on purpose (rx_ip_align=0).
# EXP_XEU_<parameter>=absent holds a run to an xeu without that parameter
# (FLAMEGRAPH round 37's replay of round 01 on build 494's own xeu).
# A run that sets something on purpose (twoport.sh's RCVBUF= and the like)
# passes it as EXP_<NAME>: the audit then holds the live state to that and
# says the run is off the settled setting and where.
#
# THE CPU LAYOUT (XEU-4-VS-8-RING.md, "Four rings of 128 a port")
#
#   CPUs 8-55   nfsd, 512 threads in one pool, and nothing of the
#               ports'.  irqbalance is barred from them and from the card's
#               interrupts (--banmod=xeu), so it cannot move either.
#   CPUs 0-7    port a (enp161s0f0): Rx-i on 2i, Tx-i on 2i+1, its async
#               interrupt on 1 with Tx-0
#   CPUs 56-63  port b (enp164s0f0): Rx-i on 56+2i, Tx-i on 57+2i, its
#               async interrupt on 57 with Tx-0
#   The async interrupt is the driver's one that is not a ring's; it fired
#   no times in a boot of runs, and left alone the kernel put it on one of
#   nfsd's CPUs.  It goes with Tx-0 because a port's transmit CPUs are 77
#   to 94% idle at 60 GB/s and its receive CPUs only 12 to 19% (Mike, 14
#   October).
#   no RPS, NAPI not threaded: a frame is received and goes through TCP on
#   the CPU its ring interrupts
#
# What undoes it, and is why this audit exists:
#   - a restart of nfs-server: its new threads run on all 64 CPUs (only
#     hammerspace-nfsd-tuning, at boot, puts them on 8-55)
#   - any open of a port (down and up, ethtool -G, ethtool -L): the driver
#     puts that port's interrupts on 0-7, whichever port it is
#   - irq_tuning.service and rps_xps_tuning.service, which run at boot and
#     again whenever udev adds an xeu port (a reload of xeu): their E1
#     profile puts port a's interrupts on 8-31 and port b's on 32-55, on
#     nfsd's CPUs, and writes its own transmit steering (below)
#   - the svcsock KUnit suite before its fix: it left svc_tcp_rx_rcvbuf at 0
#
# !!! irq_tuning.service AND rps_xps_tuning.service ARE MASKED ON TARDIS1 !!!
# !!! (14 October, Mike) and our tuning is TO BE RECONCILED with them.    !!!
# Hammerspace's platform tuning for E1 lays the ports out against this
# setting (rings on nfsd's CPUs, its own XPS map) and re-ran on any reload
# of xeu, so they are masked, not removed: the units, their udev rule and
# irqbalance's file are kept in /root/hs-tuning-units-masked-2026-10-14/
# with how to put them back.  What irq_tuning did that this setting needs,
# the card's PCIe MaxReadReq of 512, place does now.  Until the two are
# reconciled, a host with those services running is not at this setting,
# and nothing measured here says what Hammerspace's layout carries.
#
# TRANSMIT STEERING (XPS), and the inconsistency it is locked against
#
# Every reply nfsd sends and every ACK TCP sends goes out through one of a
# port's four transmit queues, and the queue decides where the work of
# sending lands: queue i's completion interrupt (Tx-i) is on CPU 2i+1 of
# that port's eight.  xeu has no queue selection of its own, so the
# kernel's applies (netdev_pick_tx() in net/core/dev.c):
#   - A socket keeps the queue it last used.  TCP lets it pick again only
#     when it has nothing in flight (skb->ooo_okay, tcp_transmit_skb()), so
#     that its packets cannot be reordered across queues.
#   - When it picks, XPS decides first: each transmit queue has a set of
#     CPUs (/sys/class/net/<port>/queues/tx-<i>/xps_cpus), and a sender on
#     one of them gets that queue.  (xps_rxqs, which ties the transmit
#     queue to the receive queue instead, was empty until round 103: below.)
#   - A sender on a CPU that no queue lists gets one by the flow's hash.
# What the ports have was not chosen.  rps_xps_tuning.service writes one
# CPU to a queue at boot, when each port has eight queues: port a's tx-i
# to CPU 8+i and port b's to 32+i.  bringup.sh and port-setup.sh then cut
# each port to four queues, which leaves port a's queues tied to CPUs 8, 9,
# 10 and 11 and port b's to 32, 33, 34 and 35, and the other 40 of nfsd's
# 48 CPUs to the hash.  So a connection's replies leave by a fixed queue
# while its nfsd threads run on one of those four CPUs, and by its hash
# when they run anywhere else; and the map itself is whatever the boot, a
# reload of xeu or a run with eight rings last left (a reload rewrites it
# for the queues the port has then; eight rings and back keep or drop
# queues 4 to 7's entries).  Two runs could differ in it and nothing would
# say so.
#
# Every settled figure (60.41 GB/s on two ports, 47.39 on one) was measured
# with exactly the map above: XEU-4-VS-8-RING.md records it ("has not been
# looked at").  So that is the map locked here, as recorded and not as
# chosen; whether another map does better is an experiment of its own, to
# be run as one and then settled here.
#
# On tardis2 the map is xps_rxqs since 14 November (Mike, FLAMEGRAPH round
# 103): tx-i is steered by rx-i (xps_rxqs = 1 << i, xps_cpus empty), so a
# connection's replies leave by the queue its frames arrive on, whichever
# nfsd CPU sends them.  Eight-drive reads on two ports went from 54.42 and
# 54.09 GB/s to 60.46 and 60.56, the two ports even (30.2 to 30.3 each)
# and p99 from 133-165 ms to 79-81; writes stayed at 78.0.  It needs an xeu
# that records each frame's receive queue (skb_record_rx_queue(), kmod-
# xsight 2.0.1-17): without it no socket has a receive queue and every
# sender falls to the hash, so on tardis2 an older xeu audits BAD.
# Elsewhere (tardis1's Release 13) the recorded CPU map above is held.
#
# THE MODULE SETTINGS
#
# /etc/modprobe.d/sunrpc.conf gives the resting values (the one-port
# setting's); a run sets its own and puts them back.  The audit reads the
# module's live values, never the file: the svcsock KUnit suite once left
# svc_tcp_rx_rcvbuf at 0 under a file that said 1048576, and every run
# after it went without a held buffer unseen.
. "$(dirname "$0")/common.sh"

# --- the settled setting --------------------------------------------------
NFSD_CPUSET=8-55
NFSD_THREADS=512
NFSD_POOLS=512	# one pool: pools_per_node was dropped from the series on 15 October
# EXP_NFSD_THREADS holds a run (and apply) to another thread count, in the
# one pool (settled-iops.sh: David Flynn's 768 for 4 KiB READ IOPS).
NFSD_THREADS_SETTLED=$NFSD_THREADS
[ -n "${EXP_NFSD_THREADS:-}" ] && NFSD_THREADS=$EXP_NFSD_THREADS && NFSD_POOLS=$EXP_NFSD_THREADS
# With David's per-CPU pools (canary 3fe6000275d8) "auto" is one pool per
# online CPU, and the threads are spread evenly over them: on tardis2, 64
# pools of 8.  Any other pool_mode keeps one pool of NFSD_POOLS.
# Held at pernode from 6 November (Mike): per-CPU pools were a
# liability on this hardware before (pools_per_node, dropped 15 October),
# and on builds 512 and 514 they cost about 43k nfsd cycles a loaned WRITE
# (t2-r187 against t2-r189) and 232k a copied one, with copy 7% slower
# (t2-r188 against t2-r190).  pernode is what upstream does (Jeff Layton's
# a1a7071195b9 left no other mode; those kernels always read pernode), and
# on tardis2's one NUMA node it is one pool, the same as global.  Read only
# when a pooled service starts, so apply restarts nfs-server to change it.
# EXP_POOL_MODE holds a run to another.
POOL_MODE=pernode
PM=/sys/module/sunrpc/parameters/pool_mode
nfsd_pools() {
	local n
	if [ "$(cat /sys/module/sunrpc/parameters/pool_mode 2>/dev/null)" = percpu ]; then
		n=$(nproc)
		printf "%s\n" $(yes $(( NFSD_THREADS / n )) | head -n $n) | paste -sd ' '
	else
		echo $NFSD_POOLS
	fi
}
declare -A PDEV=([a]=enp161s0f0 [b]=enp164s0f0)
declare -A PCPU=([a]=0 [b]=56)		# a port's eight CPUs start here
declare -A PXPS=([a]=8 [b]=32)		# tx-i's XPS CPU, as recorded: <this> + i
XPS_MAP=cpus				# cpus: tx-i on CPU PXPS + i; rxqs: tx-i by rx-i
[ $HOST = tardis2 ] && XPS_MAP=rxqs
XEU_RXQ_RELEASE=17			# the first kmod-xsight whose xeu records the receive queue
RINGS=4
MTU=7792
MRRS=512	# PCIe MaxReadReq, bytes, of the card's two functions and the eight drives
REGION_PAGES=32768
# EXP_REGION_PAGES holds another size for a run that resizes the region
# (with the port down: page_pool gives the old one back and makes the new
# one when the port's pools come up again).  The region made is checked
# too, in debugfs: a size written but not made reads as no region.
# The depth of a region pool's stack of returned pages (page_pool's, built
# in): 64 (Mike, 30 October).  It may not grow the region (Mike, 25
# October: "we cannot afford to increase the region"): FLAMEGRAPH round 04
# found 1024 saves the rings about 3 us a loaned WRITE, for about 940 more of
# the region's pages in use at peak (15 MiB), and it was not kept.  With the
# region's per-device mapping (build 504, third boot, six drives), 64 against
# 0 in copy mode on two ports kept the rate, took 3% fewer nfsd cycles a
# WRITE, and held about 23% fewer of the region's pages on average, with a
# lower peak.  It is read when a pool is made, so apply opens the ports again
# when it changes it; set by hand, it waits for the next open.
# 96 since 10 November (Mike), from FLAMEGRAPH round 90 on build 522 in
# loan mode on two ports: 2.9k fewer nfsd cycles a WRITE than 64 (1.2%,
# the overflow to the region's slot caches 5.1k to 3.7k), and a held peak
# four pairs could not tell from 64's (+302 pages mean, 4k spread).  128
# saved more but raised the peak 1,596 pages and denied loans in 3 of 3.
# EXP_RX_REGION_STACK holds a run to another depth.
RX_REGION_STACK=96
# The data drives' filesystems are mounted lazytime: FLAMEGRAPH round 47 (31
# October), nfsd 292.0k to 287.8k cycles a loaned WRITE (-1.5%), three runs a
# side, the rate and the region's peak the same.  Each reply's post-op
# attributes mark the ctime queried, so without it 0.75 of a WRITE takes an XFS
# transaction for its timestamps.  They are in memory until the COMMIT's fsync
# or inode writeback.  apply remounts each mounted one.  EXP_LAZYTIME=nolazytime
# holds a run without it.
LAZYTIME=lazytime
# Each data drive's NVMe interrupt coalescing, feature 0x08 (changeable, not
# saveable: a controller reset puts it back to 0): 0 at rest, an interrupt a
# completion.  FLAMEGRAPH round 177: at 0x0102 (an interrupt at 3
# completions, or at 100 us) every drive is held in the state its mount's
# replies batch in, 3.49 M IOPS against 3.13 to 3.17 at 0 (t2-r1431 to
# r1443).  EXP_NVME_COAL holds a run to another (settled-iops.sh: 0x0102);
# apply sets it on each data drive.
NVME_COAL=0x0000
NVME_COAL_SETTLED=$NVME_COAL
[ -n "${EXP_NVME_COAL:-}" ] && NVME_COAL=$(printf '0x%04x' $((EXP_NVME_COAL)))
nvme_ctrl() { echo "${1%n[0-9]*}"; }	# nvme_ctrl nvme3n1: nvme3
nvme_coal() {	# nvme_coal <disk>: its controller's feature 0x08, as 0x%04x
	local v
	v=$(nvme get-feature /dev/$(nvme_ctrl $1) --feature-id=8 2>/dev/null |
		sed -n 's/.*Current value: *\(0x\)\{0,1\}\([0-9a-fA-F]*\)$/\2/p')
	[ -n "$v" ] && printf '0x%04x' $((16#$v)) || echo unreadable
}
set_nvme_coal() {	# set_nvme_coal: NVME_COAL on each data drive that differs
	local k drv
	drv=$(data_drives) || return 0
	for k in $drv; do
		[ "$(nvme_coal $k)" = "$NVME_COAL" ] ||
			nvme set-feature /dev/$(nvme_ctrl $k) --feature-id=8 --value=$NVME_COAL > /dev/null 2>&1
	done
}
# The NFSv3 duplicate reply cache's entries (nfsd's drc_max_entries):
# FLAMEGRAPH round 12 (25 October), nfsd -3.4 us a loaned WRITE against the
# 262144 nfsd sizes itself to here, and the latency the same; it never hits
# on this rig.  Kept after the combined A/B of rounds 04 and 12 (Mike).  Read
# when nfsd starts, so apply restarts nfs-server when the live size differs.
# EXP_DRC_MAX_ENTRIES holds a run to another size (0: nfsd's own).
DRC_MAX_ENTRIES=4096
# nfsd's max_block_size: the most a READ or WRITE carries, what FSINFO
# tells a client as rtmax and wtmax (and its preferred sizes), and what
# nfsd sizes each thread's pages to.  Written only with nfsd stopped
# (-EBUSY), so apply restarts nfs-server when it differs; the drop-in
# nfs-server.service.d/zc-max-block-size.conf writes it at each start,
# 1048576 unless /run/zc-max-block-size holds another (a run's).
# EXP_MAX_BLOCK_SIZE holds a run to another.
MAX_BLOCK_SIZE=1048576
# NFSv3 only, and nfsdcld never runs (Mike, 17 November: "turn off
# NFSv4 and make it so that nfsdcld never ever runs!").  Every mount the
# rig makes is vers=3, but nfsd had v4 on, so nfs-server started nfsdcld,
# the NFSv4 client tracking daemon; it spun all day on a broken pipe
# after an nfs-server restart (FLAMEGRAPH round 109).  The drop-in
# EXP_NFSD_V4=on holds one run to an nfsd serving NFSv4 too (FLAMEGRAPH
# round 264's NFSv4.2 arm, v42-264.sh, which puts NFSv3 only back).
# V3ONLY_CONF turns v4 off for nfsdctl at each start (apply restarts
# nfs-server when /proc/fs/nfsd/versions still has it), and
# nfsdcld.service is masked and stopped, so nfs-server's Wants= of it
# starts nothing.
V3ONLY_CONF=/etc/nfs.conf.d/zc-nfsv3-only.conf
nfsd_v4() { grep -qE '(^| )\+4' /proc/fs/nfsd/versions 2>/dev/null && echo on || echo off; }
nfsdcld_state() { echo "$(systemctl is-enabled nfsdcld 2>/dev/null || true), $(pgrep -x nfsdcld > /dev/null && echo running || echo not running)"; }
# The sunrpc module's settings that a run may change, and their values at
# rest.  A mode changes some of them (mode_expect below).
declare -A REST=(
	[svc_tcp_rx_rcvbuf]=768000	# 750 KiB from 22 October (was 1 MiB): README.md, "750 KiB on one port"
	[svc_tcp_rx_linger_us]=0
	[svc_tcp_rx_keep]=N
	[svc_tcp_rx_lowat]=0
	[svc_tcp_rx_copy_threads]=0
	[svc_tcp_rx_budget_pages]=0
	[svc_tcp_rx_budget_reserve]=0
	[svc_tcp_rx_budget_default_pages]=0
	[svc_tcp_rx_budget_default_reserve]=0
	[svc_tcp_rx_loan_pages]=Y
	[svc_tcp_rx_copy_unlocked]=Y
	[svc_tcp_rx_copy_below]=1024
	[svc_tcp_spare_bytes_max]=67108864
	[svc_tcp_rx_want_eighths]=6	# FLAMEGRAPH round 25 (26 October): three quarters of the open window
	[svc_tcp_rx_target_window]=0	# at rest; a two-port loan run's is common.sh's TWO_WINDOW (20 on tardis2)
)
# Settings a later kernel no longer has: held where the kernel has them, and
# reported, not failed, where it does not.  svc_tcp_rx_copy_unlocked was
# removed after build 473 ("SUNRPC: Copy with the socket unlocked only when
# records are claimed"): on 473 and before it is Y, as every figure there was
# measured; without it a copy is made under the socket lock unless
# svc_tcp_rx_copy_threads is 1 or more.  svc_tcp_rx_lowat and
# svc_tcp_rx_copy_threads were dropped from the series on 15 October
# (patches/dropped/ 0002 and 0003): builds 474 and before have them, at 0.
# svc_tcp_rx_linger_us and svc_tcp_rx_keep followed that evening (0005 and
# 0006), after an A/B on build 474 ("15 October, evening" in README.md): on
# 474 and before they are held at 0 and N, what a kernel without them does;
# every figure before was measured at 50 us on one port and keep Y.
# svc_tcp_rx_loan_pages was removed on 22 October ("SUNRPC: let the region
# budget alone turn TCP receive loans on"): a budget above 0 is now what
# loans, so at rest, every budget 0, nothing is loaned.  On build 491 and
# before it is held at Y, as every figure there was measured; with the
# budgets at 0 a record carrying region pages was copied either way.
declare -A GONE_LATER=([svc_tcp_rx_copy_unlocked]=1 [svc_tcp_rx_lowat]=1
	[svc_tcp_rx_copy_threads]=1 [svc_tcp_rx_linger_us]=1 [svc_tcp_rx_keep]=1
	[svc_tcp_rx_loan_pages]=1)
# Settings an earlier kernel does not have yet: held where the kernel has
# them, and reported, not failed, where it does not.  svc_tcp_spare_bytes_max
# came after build 474 ("SUNRPC: Bound the pages TCP sockets keep for
# exchange with threads"); at rest it is its default, 64 MiB.
# svc_tcp_rx_want_eighths came with FLAMEGRAPH round 25 ("SUNRPC: Make the
# share of the window a loaned record waits for tunable"): the eighths of
# the open receive window an incomplete loaned record waits for.  Held at 6
# since round 25 (Mike, 26 October): against the default's 4, the half every
# earlier kernel waits for, nfsd -5.30 +- 0.89 us a loaned WRITE, the rings
# -2.2, one ACK a WRITE fewer, and the rate, region and latency the same; 7
# held a WRITE at iodepth 1 up to 5 ms, until the delayed-ACK timer.  Not in
# /etc/modprobe.d/sunrpc.conf, which would name a parameter build 499's own
# sunrpc does not know at every load of it: apply writes it.  EXP_WANT_EIGHTHS holds a run to another share.
# svc_tcp_rx_target_window came with FLAMEGRAPH round 94 ("SUNRPC: a
# window of loaned WRITEs for each target"): 0 at rest, as the budget is,
# and twoport.sh sets a loan run's (common.sh's TWO_WINDOW on two ports, 10
# on tardis2 since 12 November, round 99, with 512 KiB WRITEs) and puts 0
# back.
# EXP_TARGET_WINDOW holds a run to its window.
declare -A NEW_LATER=([svc_tcp_spare_bytes_max]=1 [svc_tcp_rx_want_eighths]=1 [svc_tcp_rx_target_window]=1)
# The kernel's command line: rodata=noalias, so the linear map is in 32 MiB
# blocks, not 16 KiB pages (rodata=full, the default, maps it with pages on
# a CPU without BBML3, and the Neoverse N2 has none).  Since FLAMEGRAPH
# round 30 (Mike, 27 October): on the tip's sunrpc nfsd -8.83 +- 1.47 us a
# loaned WRITE and the rings -2.95 +- 0.57, page-table walks 108 to 2 a
# WRITE on nfsd's CPUs and 61 to 0.3 on the rings, the rate, region and
# latency the same.  A boot setting, so apply cannot put it in place: add
# it to the boot entry's options and reboot.  On tardis2 /etc/kernel/cmdline
# carries it, so kernel-install writes it into each new kernel's boot
# entry.  EXP_RODATA holds a run to
# another value (default, for a boot without rodata= on the command line).
# Held on tardis2 only for now (Mike, 27 October): elsewhere the audit
# prints the live value and does not hold it.
RODATA=noalias
[ $HOST = tardis2 ] || RODATA=
# The xeu module's, set by /etc/modprobe.d/xeu.conf at load.
# irq_msix_mask (kmod-xsight 2.0.1-9): a ring masks its MSI-X entry in the
# card while it polls instead of going through the irq core and the ITS;
# read when a port opens, so apply opens the ports again to put it in
# place.  Y since FLAMEGRAPH round 20 (Mike, 25 October): the rings 10 us a
# loaned WRITE cheaper, nothing else moved.  A kmod without it audits BAD.
# rx_prefetch (kmod-xsight 2.0.1-10): the receive poll prefetches the next
# frame's headers, skb_shared_info and struct page while it builds the
# current one; read at each frame, so apply writes it.  Y since FLAMEGRAPH
# round 28 (Mike, 27 October): the rings -2.45 +- 0.56 us a loaned WRITE,
# nothing else moved.  A kmod without it audits BAD.
# rx_buf_size below a page (FLAMEGRAPH round 34, kept, Mike, 27 October):
# the ring cuts its buffers from whole pages it counts once, not through
# page_pool_alloc_frag() and its drain atomic.  There is no parameter for
# it: xeu DC23D10E104D370F14FB06E and later do it.  The refill's lean loop
# (FLAMEGRAPH round 35, kept, Mike, 27 October; kmod-xsight 2.0.1-12) has
# none either: xeu 63631721F8B149913C0DC19 and later.
# rx_gro_frags (kmod-xsight 2.0.1-13): the receive poll hands GRO each
# frame's buffers as page fragments of the NAPI context's skb, so a frame
# that merges costs no skb; read at each frame, so apply writes it.  Y since
# FLAMEGRAPH round 41 (Mike, 28 October): the rings 6.5k instructions a
# loaned WRITE fewer, their cycles and nothing else moved.  A kmod without
# it audits BAD.
# rx_refill_mid (Release 15, FLAMEGRAPH round 92): a poll refills its
# ring as soon as this many slots are empty, not only at its end (0).  16
# on tardis2 since 11 November (Mike): the rings dropped 1,479 to 2,269
# frames a two-port run at 0 and none in ten runs at 16, at the same rate,
# cycles and region peak as 32; 48 drops a few.  On tardis2 an xeu without
# it audits BAD; elsewhere (tardis1's Release 13) it is held at 0, and an
# xeu without it is not held to it.
declare -A XEU=([rx_buf_size]=8192 [rx_ip_align]=2 [rx_refill_thresh]=8 [rss_indir_size]=128 [irq_msix_mask]=Y [rx_prefetch]=Y [rx_gro_frags]=Y [rx_refill_mid]=0)
[ $HOST = tardis2 ] && XEU[rx_refill_mid]=16
# tso_max_size (kmod-xsight Release 18, FLAMEGRAPH round 243): the largest
# TSO skb the port takes; 256 KiB on tardis2, where GSO_MAX uses it.
[ $HOST = tardis2 ] && XEU[tso_max_size]=262144
# num_rings, the ring pairs a port can have (the driver's own, read only at
# load; /etc/modprobe.d/xeu.conf): 4 on tardis2 since 11 November (Mike),
# the four a port the setting uses.  At the driver's default of eight, each
# load first opened eight rings a port before port-setup.sh cut them to
# four, and at Release 15's reload they ran the region dry for about 30 s
# (alloc_fail 13).  Eight rings now take a reload.  Not held elsewhere.
[ $HOST = tardis2 ] && XEU[num_rings]=4
# tx_in_rx_napi (kmod-xsight Release 18, FLAMEGRAPH round 153, dropped:
# patches/dropped/0029): RX ring i's poll reaps TX ring i's completions,
# one NAPI context a ring pair.  N, the driver's default; an xeu without
# it, Release 17 and every kmod-xsight since the drop, is not held to it.
XEU[tx_in_rx_napi]=N
XP=/sys/module/xeu/parameters/rx_prefetch
XG=/sys/module/xeu/parameters/rx_gro_frags
XR=/sys/module/xeu/parameters/rx_refill_mid
declare -A NFSD_DBG=([io_cache_read]=2 [io_cache_write]=2)
# Held only where the kernel has them (the canary from build 512 on; not
# build 507 or tardis1's kernels).  rtc_read and rtc_write off: with either
# on and its io_cache mode direct (2, above), every receive, WRITEs too, goes
# to a run-to-completion work item and back to a thread (cd57a466c835),
# about 55k nfsd cycles a loaned WRITE on build 512 (t2-r180 against t2-r181,
# t2-r179 against t2-r186).  rtc_read defaults to Y and rtc_write to N, and
# both go back to that when nfsd is reloaded.
# rtc_read Y on tardis2 since 15 November (Mike, FLAMEGRAPH round 104):
# with "SUNRPC: Send calls the rtc hook does not serve straight to a
# thread" (278b74ad8a0d9) WRITEs no longer take the work item, and two-port
# reads went from 60.5 to 60.6 GB/s to 63.7 to 63.9 with the WRITE pass at
# 78.11 (t2-r669 to r673).  A sunrpc without that commit sends every WRITE
# through the work item (77.95 and 77.89 in the pass, t2-r662 and r663), so
# with rtc_read Y the audit holds sunrpc to having it: its rtc_stats count
# "undiverted".  Elsewhere both stay N.
declare -A NFSD_DBG_OPT=([rtc_read]=N [rtc_write]=N)
[ $HOST = tardis2 ] && NFSD_DBG_OPT[rtc_read]=Y
RTC_READ_SETTLED=${NFSD_DBG_OPT[rtc_read]}
# sunrpc's svc_rtc_cpus, the CPUs the rtc work items may be placed on
# ("SUNRPC: Let the rtc work items be confined to a set of CPUs",
# 2e2811d21f8c4): nfsd's CPUs on tardis2 since 15 November (Mike: "use
# nfsd's CPUs for the work items"; FLAMEGRAPH round 104's t2-r675 found five
# of 24 connections' work items on transmit CPUs, at 97 to 100%).  On
# tardis2 a sunrpc without it audits BAD; elsewhere it is not held.
# EXP_RTC_CPUS holds a run to another list, "none" to the empty default.
RTC_CPUS=
[ $HOST = tardis2 ] && RTC_CPUS=$NFSD_CPUSET
RTC_CPUS_SETTLED=$RTC_CPUS
[ -n "${EXP_RTC_CPUS:-}" ] && { [ "$EXP_RTC_CPUS" = none ] && RTC_CPUS= || RTC_CPUS=$EXP_RTC_CPUS; }
# The unbound workqueues' CPUs (/sys/devices/virtual/workqueue/cpumask):
# nfsd's CPUs on tardis2 since 21 November (Mike: "we need to exert
# control such that XFS avoids ring cpus").  FLAMEGRAPH round 175's
# t2-r1344: nfsd's file handle borrow sweep, on the unbound system_dfl_wq,
# dropped the last references of 48 deleted files on ring CPU 1, and XFS,
# which queues an inode's inactivation on the releasing CPU, freed them
# all there beside the ring.  Every unbound worker (that sweep, the file
# cache's laundrette, the export stats reaper and any other subsystem's)
# then runs off the rings; per-CPU work still runs where it is queued.
# EXP_WQ_CPUS holds a run to another cpulist, "all" to every CPU (the
# kernel's default); elsewhere it is not held.
WQ_CPUS=
[ $HOST = tardis2 ] && WQ_CPUS=$NFSD_CPUSET
[ -n "${EXP_WQ_CPUS:-}" ] && WQ_CPUS=$EXP_WQ_CPUS
WQM=/sys/devices/virtual/workqueue/cpumask
wq_mask() {	# wq_mask <cpulist|all>: the mask as the kernel prints it
	python3 -I -c '
import sys
n = int(open("/sys/devices/system/cpu/possible").read().split("-")[-1]) + 1
m = 0
for r in sys.argv[1].split(","):
    if r == "all": m = (1 << n) - 1; continue
    a, _, b = r.partition("-"); b = b or a
    for c in range(int(a), int(b) + 1): m |= 1 << c
w = (n + 31) // 32
print(",".join("%08x" % ((m >> (32 * i)) & 0xffffffff) for i in reversed(range(w))))' "$1"
}
# sunrpc's svc_rtc_spill_cpus and svc_rtc_spill_weight ("SUNRPC: Let the
# rtc balance spill onto other CPUs as a last resort", 219a15abdd219;
# FLAMEGRAPH round 116): CPUs the balance places work items on after
# svc_rtc_cpus, each counting as holding the weight.  Settled: none, and
# the default weight 2.  EXP_RTC_SPILL_CPUS ("none" for empty) and
# EXP_RTC_SPILL_WEIGHT hold a run to others.  A sunrpc without them is not
# BAD while none are wanted.  The code is gone at the tip since 19 November
# (143e3df791c88, Mike: "please revert all code changes associated with the
# spill at the tip of the tree"; FLAMEGRAPH round 154): a sunrpc built from
# it has neither parameter.
RTC_SPILL_CPUS=
RTC_SPILL_WEIGHT=2
RTC_SPILL_CPUS_SETTLED=$RTC_SPILL_CPUS
RTC_SPILL_WEIGHT_SETTLED=$RTC_SPILL_WEIGHT
[ -n "${EXP_RTC_SPILL_CPUS:-}" ] && { [ "$EXP_RTC_SPILL_CPUS" = none ] && RTC_SPILL_CPUS= || RTC_SPILL_CPUS=$EXP_RTC_SPILL_CPUS; }
[ -n "${EXP_RTC_SPILL_WEIGHT:-}" ] && RTC_SPILL_WEIGHT=$EXP_RTC_SPILL_WEIGHT
# sunrpc's svc_rtc_send_more ("SUNRPC: Let the rtc send FIFO batch replies
# with MSG_MORE", 852fb67105d5b; FLAMEGRAPH round 120): N, its default,
# at rest; EXP_RTC_SEND_MORE holds a run to Y.  A sunrpc without it is not
# BAD while N is wanted.
RTC_SEND_MORE=N
RTC_SEND_MORE_SETTLED=$RTC_SEND_MORE
[ -n "${EXP_RTC_SEND_MORE:-}" ] && RTC_SEND_MORE=$EXP_RTC_SEND_MORE
# sunrpc's svc_rtc_rebalance_ms ("SUNRPC: Move rtc connections off the
# busiest CPU as they run", 4c084f9754fe1; FLAMEGRAPH round 126): 250 at
# rest since FLAMEGRAPH round 177 (Mike, 22 November: "having the
# rebalancer on (250ms) and rebalance_count Y is suitable for settled.sh,
# so for all test modes it would default to one: WRITE, READ and IOPS"),
# with svc_rtc_rebalance_count Y below: the WRITE and READ passes at both
# read 77.72 and 82.72 GB/s (t2-r1463, r1464; 77.87 and 82.56 off,
# r1461, r1462).  0, off, until then.  EXP_RTC_REBALANCE_MS holds a run
# to another.  A sunrpc without it is not BAD while 0 is wanted.
RTC_REBALANCE_MS=250
RTC_REBALANCE_MS_SETTLED=$RTC_REBALANCE_MS
[ -n "${EXP_RTC_REBALANCE_MS:-}" ] && RTC_REBALANCE_MS=$EXP_RTC_REBALANCE_MS
# sunrpc's svc_rtc_rebalance_count ("SUNRPC: Rebalance rtc connections by
# count when busy cannot tell", 8d133a8f23603; FLAMEGRAPH round 177): each
# rebalance pass first evens the CPUs' connection counts to within one.  It
# acts only while svc_rtc_rebalance_ms is not 0.  Y at rest since round
# 177, with the rebalancer above: at settled-iops.sh every CPU at two of
# the 96 connections from the load's fourth second, 3.64 to 3.68 M IOPS
# against 3.44 to 3.49 at N (t2-r1455 to r1460).  EXP_RTC_REBALANCE_COUNT
# holds a run to another.  A sunrpc without it is not BAD while N is
# wanted.
RTC_REBALANCE_COUNT=Y
RTC_REBALANCE_COUNT_SETTLED=$RTC_REBALANCE_COUNT
[ -n "${EXP_RTC_REBALANCE_COUNT:-}" ] && RTC_REBALANCE_COUNT=$EXP_RTC_REBALANCE_COUNT
# sunrpc's svc_reply_recycle ("SUNRPC: Recycle a reply's pages on the CPU
# that released them", 702d0bc4e9134, with its shrinker, aa8e665450a89;
# FLAMEGRAPH round 178): the reply pages each CPU keeps for its next
# calls once TCP lets them go.  128 at rest since FLAMEGRAPH round 181
# (Mike, 24 November: "if 128 holds, settle it at 128 in settled.sh"),
# in every mode: the IOPS sweep (t2-r1540 to r1548) kept the gain from
# 64 on, 3.77 M at 128 against 3.68 and 3.69 at 0, 94% of the pages
# reused; READ passes at 128 read 82.21 and 82.45 GB/s with the rings 20
# and 21% (t2-r1549, r1551), at 0 82.11 and 82.09.  It was 1024 from
# round 178 (Mike, 23 November: "hold it at 1024"; t2-r1483 to r1488),
# which made READ passes run slow: 80.90 and 81.70 with the rings 26 to
# 30% and twice the qdisc's requeues (t2-r1537, r1539).  0, off, before
# round 178.  EXP_REPLY_RECYCLE holds a run to another.  A sunrpc without
# it is not BAD while 0 is wanted.
REPLY_RECYCLE=128
REPLY_RECYCLE_SETTLED=$REPLY_RECYCLE
[ -n "${EXP_REPLY_RECYCLE:-}" ] && REPLY_RECYCLE=$EXP_REPLY_RECYCLE
# sunrpc's sent-page reuse of FLAMEGRAPH round 205 (Mike, 27 November:
# kept and folded, at N; audited since 9 December, Mike: "yes, add them
# to settled.sh's audit"):
# svc_reply_tx_volatile ("SUNRPC: Reuse a sent reply's pages once the
# device has sent them", 620438ef6e15), its age switch
# svc_reply_tx_min_age_us (c896c8c214e0) and RI's svc_reply_tx_discard
# (2df8f7d9b8a4, 0d0493258f6b).  Pages reused early read 79.4 GB/s at
# 1.01 memory bytes a byte sent against the baseline's 81.6 at 1.15
# (6 and 7 runs), RI 75.2 at 0.26.  EXP_REPLY_TX_VOLATILE,
# EXP_REPLY_TX_MIN_AGE_US and EXP_REPLY_TX_DISCARD hold a run (and apply)
# to another.  A sunrpc without them is not BAD while they are off.
# svc_reply_tx_volatile is Y on tardis2 since 10 December (Mike: "make
# sunrpc.svc_reply_tx_volatile settled at Y, its memory savings are
# worthwhile"), after FLAMEGRAPH round 266 on build 565: READ 78.21 and
# 79.00 GB/s at 0.98 and 1.00 memory bytes a byte sent, against N's
# 77.15 and 77.69 at 1.18 and 1.16 (t2-r2251 to r2254), WRITE 78.78 PASS
# (t2-r2255), IOPS 4.64 M at both (t2-r2256, r2257).  It is N again on
# tardis2 since 12 December (Mike: "I think we need to switch settled to
# N for svc_reply_tx_volatile"), after FLAMEGRAPH round 268 on build 573:
# READ at N 79.50, 76.34 and 82.07 PASS (t2-r2275, r2277, r2280; at 1.12
# and 1.16 memory bytes a byte sent), at Y 75.26 and 75.44 in the same
# A/B (t2-r2276, r2278; at 1.01 and 1.02), and no Y pass of that boot
# above 78.58.  It is read as a connection is accepted.  N everywhere;
# the other two off everywhere.
REPLY_TX_VOLATILE=N
REPLY_TX_VOLATILE_SETTLED=$REPLY_TX_VOLATILE
[ -n "${EXP_REPLY_TX_VOLATILE:-}" ] && REPLY_TX_VOLATILE=$EXP_REPLY_TX_VOLATILE
REPLY_TX_MIN_AGE_US=0
REPLY_TX_MIN_AGE_US_SETTLED=$REPLY_TX_MIN_AGE_US
[ -n "${EXP_REPLY_TX_MIN_AGE_US:-}" ] && REPLY_TX_MIN_AGE_US=$EXP_REPLY_TX_MIN_AGE_US
REPLY_TX_DISCARD=N
REPLY_TX_DISCARD_SETTLED=$REPLY_TX_DISCARD
[ -n "${EXP_REPLY_TX_DISCARD:-}" ] && REPLY_TX_DISCARD=$EXP_REPLY_TX_DISCARD
# sunrpc's svc_rtc_balance, placing each rtc work item on the eligible CPU
# holding the fewest rather than by a hash ("SUNRPC: Optionally place each
# rtc work item on the least-loaded CPU", fe25e474fa3de; FLAMEGRAPH round
# 104).  Y on tardis2 since 17 November (Mike: "settle the bound at 1.5
# MiB in settled.sh, effectively replacing settled.sh with
# pending-settled.sh"), round 105's base with the bound below; N
# elsewhere.  A sunrpc without it is not BAD at N.
# EXP_RTC_BALANCE holds a run (and apply) to Y or N.
RTC_BALANCE=N
[ $HOST = tardis2 ] && RTC_BALANCE=Y
RTC_BALANCE_SETTLED=$RTC_BALANCE
[ -n "${EXP_RTC_BALANCE:-}" ] && RTC_BALANCE=$EXP_RTC_BALANCE
# sunrpc's svcauth_borrow (the AUTH_SYS borrow, d8161366f11b2 and its
# fixes; FLAMEGRAPH round 111: 2.4% more 4 KiB READ IOPS at Y) and nfsd's
# export_borrow_slots (the export borrow's entries a thread, bbcc6e8d1389d;
# round 110) are not held at rest: their defaults, Y and 16, run there
# unaudited.  EXP_SVCAUTH_BORROW (Y or N) and EXP_EXPORT_BORROW_SLOTS (0
# to 64) hold a run (and apply) to them; settled-iops.sh holds Y and 16
# (Mike, 18 November: "add both to settled-iops.sh").  A sunrpc or nfsd
# without them is BAD when they are held.
SVCAUTH_BORROW=${EXP_SVCAUTH_BORROW:-}
EXPORT_BORROW_SLOTS=${EXP_EXPORT_BORROW_SLOTS:-}
# nfsd's fh_borrow_slots, the decoded file handles each thread keeps
# (ecd2a7522e0ee; FLAMEGRAPH round 114), is not held at rest either (its
# default is 16).  EXP_FH_BORROW_SLOTS (0 to 64) holds a run (and apply)
# to it; settled-iops.sh holds 48 (Mike, 18 November: "keep
# fh_borrow_slots at 48").  It is read only as a thread or rtc rqst
# starts, so a change is written with nfs-server restarted after.
FH_BORROW_SLOTS=${EXP_FH_BORROW_SLOTS:-}
# sunrpc's svc_rtc_send_max, the bytes a connection's send queue may hold
# before its rtc work item takes another call ("SUNRPC: Bound the replies
# a run-to-completion connection holds", f379dad69c793).  1.5 MiB on
# tardis2 since 17 November (Mike), counted from each READ's admission
# (the promised count, 49f022fca9378; FLAMEGRAPH round 106): with round
# 105's base below, the READ pass reads 79.24 GB/s (t2-r859) against
# 73.12 at 0 on the old setting (t2-r849), the WRITE pass 77.83
# (t2-r858), and 1.5 MiB repeats at 79.03 and 78.88 in the strobe at
# 0.99 memory bytes a byte sent, against 1.41.  512 KiB and less starve
# the connections; 2 MiB lets 36 MB wait for the NIC, past the cache.
# Only with the hold-back and write-space fixes and the promised count
# (544300fa74a00, 5562f5e440e7f, 6e2ea298a2dc3, 49f022fca9378): without
# the first every connection hangs at the bound, without the second the
# work items spin on each ACK, without the third the bound counts only
# what reached the socket (t2-r840: 67.75 at 512 KiB).  A sunrpc whose
# rtc_stats has no send_nospace lacks the write-space fix, and audits BAD
# with the bound set.  0 elsewhere.
# 1.25 MiB on tardis2 since 26 November (Mike: "yes, run WRITE and IOPS
# at 1.25 MiB, then settle it"; FLAMEGRAPH round 201), with
# tcp_limit_output_bytes 128 KiB and the client's RX rings at 256: the
# READ pass's Send-Q a socket 0.38 to 0.47 MB against 0.83 to 0.87, the
# memory 1.21 to 1.30 bytes a byte sent against 1.50 to 1.52, the drives
# 12.6 to 14.3 deep against 10.7, at the same rate (82.99 and 81.55
# against 82.24 and 81.96); WRITE 78.82, IOPS 3.96 and 3.96 M at it
# (t2-r1734 to r1740).
# EXP_RTC_SEND_MAX holds a run (and apply) to other bytes, 0 for none.
RTC_SEND_MAX=0
[ $HOST = tardis2 ] && RTC_SEND_MAX=1310720
RTC_SEND_MAX_SETTLED=$RTC_SEND_MAX
[ -n "${EXP_RTC_SEND_MAX:-}" ] && RTC_SEND_MAX=$EXP_RTC_SEND_MAX
# Receive Flow Steering: off everywhere (no RPS on any queue, no flow
# table), on tardis2 too since 27 November (Mike: "yes, settle RFS off
# in settled.sh"; FLAMEGRAPH round 206: IOPS 4.34 and 4.42 M against
# 3.81 and 3.96 at 32768, READ 81.54 and 82.90 GB/s against 79.77 and
# 81.66, WRITE 78.73, and 0 to 1 retransmits a pass against up to
# 1,307: TCP's receive stays on the ring CPUs, off nfsd's full ones, and
# the IPI a hand-off is gone).  From 17 November it was a flow table of
# 32768 on tardis2 (round 105's base).
# EXP_RFS=<flow table entries> holds a run (and apply) to RFS with every
# receive queue's rps_cpus at nfsd's CPUs and an eighth of the entries
# as its rps_flow_cnt, so a connection's frames are processed on the CPU
# that last sent on it (FLAMEGRAPH round 104: the READ pages' frees on
# the CPU that allocated them).
RFS_SETTLED=0
RFS=${EXP_RFS:-$RFS_SETTLED}
# EXP_RPS=<cpulist> holds a run (and apply) to plain RPS, no flow table:
# every receive queue's rps_cpus at those CPUs, so the ring CPUs keep the
# driver's poll and GRO and hand TCP's receive (for READs, the client's
# ACKs and the frees of what they acknowledge) to those CPUs by flow hash
# (FLAMEGRAPH round 104).  Give svc_rtc_cpus CPUs outside it.
RPS_CPUS=${EXP_RPS:-}
# net.core.skb_tx_defer_max ("net: add skb_attempt_defer_free_tx()" and
# "tcp: free acknowledged skbs on the cpu that built them", ddb07c31c1b39
# and 7bd353fb130ef; FLAMEGRAPH round 104): 0, an acknowledged skb freed
# on the cpu that took the ACK, until Mike's word.  A kernel without it
# is not BAD at 0.  EXP_SKB_TX_DEFER_MAX holds a run (and apply) to
# another limit.
TX_DEFER=${EXP_SKB_TX_DEFER_MAX:-0}
rps_mask() {	# rps_mask <cpulist>: the mask as the kernel prints it, 32-bit words high first
	local m=0 r a b c
	for r in ${1//,/ }; do
		a=${r%-*}; b=${r#*-}
		for (( c = a; c <= b; c++ )); do m=$(( m | (1 << c) )); done
	done
	printf '%08x,%08x\n' $(( (m >> 32) & 0xffffffff )) $(( m & 0xffffffff ))
}
# EXP_RTC_READ holds a run (and apply) to another rtc_read (FLAMEGRAPH round
# 104's A/B on reads), and the audit then says the setting is off.
[ -n "${EXP_RTC_READ:-}" ] && NFSD_DBG_OPT[rtc_read]=$EXP_RTC_READ
# The server's network sysctls, as every figure here was measured with them.
# netdev_max_backlog and netdev_budget come from Hammerspace's tuned profile
# hs-e1; the 16384 at the bottom of tcp_wmem and tcp_rmem is the kernel's
# one page.  tcp_wmem's 4194304 caps each NFS connection's send buffer at
# 4 MiB, which is what holds the 1 MiB random READ (14 October).
TUNED=hs-e1
[ $HOST = tardis2 ] && TUNED=	# no tuned: the sysctls are held by apply
declare -A SYSCTL=(
	[net.ipv4.tcp_wmem]="16384 16384 4194304"
	[net.ipv4.tcp_rmem]="16384 131072 33554432"
	[net.ipv4.tcp_mem]="191472 255297 382944"
	[net.core.wmem_max]=4194304
	[net.core.rmem_max]=4194304
	[net.core.wmem_default]=212992
	[net.core.rmem_default]=212992
	[net.core.optmem_max]=81920
	[net.ipv4.tcp_congestion_control]=cubic
	[net.core.default_qdisc]=fq_codel
	[net.core.netdev_max_backlog]=250000
	[net.core.netdev_budget]=600
	[net.core.netdev_budget_usecs]=20000
	[net.core.dev_weight]=64
	[net.core.busy_poll]=0
	[net.core.busy_read]=0
	[net.core.skb_defer_max]=0	# FLAMEGRAPH round 03 (23 October): a consumed skb is freed by the nfsd thread, not on its ring's CPU; the rings -15% a loaned WRITE.  128 from 9 October to then.
	[net.ipv4.tcp_limit_output_bytes]=4194304
	[net.ipv4.tcp_notsent_lowat]=4294967295
	[net.ipv4.tcp_autocorking]=1
	[net.ipv4.tcp_sack]=1
	[net.ipv4.tcp_dsack]=1
	[net.ipv4.tcp_timestamps]=1
	[net.ipv4.tcp_window_scaling]=1
	[net.ipv4.tcp_moderate_rcvbuf]=1
	[net.ipv4.tcp_adv_win_scale]=1
	[net.ipv4.tcp_slow_start_after_idle]=1
	[net.ipv4.tcp_no_metrics_save]=0
	[net.ipv4.tcp_mtu_probing]=0
	[net.ipv4.tcp_ecn]=2
	[net.ipv4.tcp_reordering]=3
	[net.ipv4.tcp_recovery]=1
	[net.ipv4.tcp_early_retrans]=3
	[net.ipv4.tcp_frto]=2
	[net.ipv4.tcp_tso_win_divisor]=3
	[net.ipv4.tcp_min_tso_segs]=2
	[net.ipv4.tcp_pacing_ss_ratio]=200
	[net.ipv4.tcp_pacing_ca_ratio]=120
	[net.ipv4.tcp_rto_min_us]=200000
)
# EXP_TCP_LOB holds a run (and apply) to another net.ipv4.tcp_limit_output_bytes:
# the bytes a socket may have below TCP, in the qdisc and the NIC (TCP small
# queues; FLAMEGRAPH round 105: READs on the base held 2.75 MB a socket there).
# 128 KiB on tardis2 since 26 November (Mike: "yes, run WRITE and IOPS
# at 128K, then settle it"; FLAMEGRAPH round 201): with the client's RX
# rings at 256 the READ pass's rings run 26 to 28% busy against 30 to
# 35% at 256 KiB, at the same rate (82.32 and 81.84 against 82.34 and
# 80.46), the bytes below TCP waiting in the socket instead; WRITE 78.89,
# IOPS 3.89 and 3.95 M at it (t2-r1731 to r1733).  256 KiB from 17
# November (round 105's base), 4 MiB elsewhere.
[ $HOST = tardis2 ] && SYSCTL[net.ipv4.tcp_limit_output_bytes]=131072
TCP_LOB_SETTLED=${SYSCTL[net.ipv4.tcp_limit_output_bytes]}
[ -n "${EXP_TCP_LOB:-}" ] && SYSCTL[net.ipv4.tcp_limit_output_bytes]=$EXP_TCP_LOB
# EXP_SYSCTL holds a run (and apply) to other values of any of the sysctls
# above, as "name=value;name=value" (settled-iops.sh: David Flynn's socket
# buffers).  Each one that differs is named in the audit's OFF.
declare -A SYSCTL_SETTLED; for k in "${!SYSCTL[@]}"; do SYSCTL_SETTLED[$k]=${SYSCTL[$k]}; done
if [ -n "${EXP_SYSCTL:-}" ]; then
	IFS=';' read -ra _xs <<< "$EXP_SYSCTL"
	for _x in "${_xs[@]}"; do
		[ -n "${SYSCTL[${_x%%=*}]+y}" ] || { echo "EXP_SYSCTL: ${_x%%=*} is not a sysctl settled.sh holds"; exit 2; }
		SYSCTL[${_x%%=*}]=${_x#*=}
	done
fi
# The client's, read over its management address and never changed from
# here ("the client untouched"): what bears on how it receives and sends.
declare -A CLI_SYSCTL=(
	[net.ipv4.tcp_rmem]="4096 131072 33554432"
	[net.ipv4.tcp_wmem]="4096 16384 4194304"
	[net.core.rmem_max]=4194304
	[net.core.wmem_max]=4194304
	[net.ipv4.tcp_congestion_control]=cubic
	[kernel.io_uring_disabled]=0
	[net.core.netdev_max_backlog]=1000
	[net.core.netdev_budget]=300
	[net.core.netdev_budget_usecs]=2000
	[net.core.busy_poll]=0
	[net.core.busy_read]=0
	[net.ipv4.tcp_limit_output_bytes]=4194304
	[net.ipv4.tcp_moderate_rcvbuf]=1
	[net.ipv4.tcp_sack]=1
	[net.ipv4.tcp_timestamps]=1
	[net.ipv4.tcp_ecn]=2
)
declare -A CLI_DEV=([a]=ens3np0 [b]=ens6np0)	# the client's end of each port
# The client's kernel and what it brings, also read only (Mike, 17
# November: "add the client audit"; FLAMEGRAPH round 109).  Build 541,
# the canary-WIP tip, since 17 November (build 469 before): its rpciod
# is per-CPU (David Flynn's ccaaf769083fe) and its WRITE pass reads 75
# GB/s against 77.8 on 469 (WRITE.md).  twoport.sh holds xprtiod strict
# (and leaves it so), and for a run sets the workqueue scope to numa and
# stops irqbalance, putting both back after: at rest they read as below.
# AUDIT_CLIENT=0 leaves the client out, for a run on tardis2 alone (by
# loopback, FLAMEGRAPH round 264: Mike lent 106 to a coworker for the day
# on 3 December, booted into another kernel, and it is not to be touched).
# EXP_CLI_KERNEL holds a run to another client kernel, and EXP_CLI_WQ
# ("rpciod/per_cpu=0 ...") its workqueues to what that kernel has
# (build 469's rpciod is not per-CPU: FLAMEGRAPH round 136).
# Build 545 since 20 November (Mike rebooted the client into it), with
# the tip's 17 NFS client modules in its updates/.  Its sunrpc has the
# per-CPU transport choice behind nconnect_percpu, which is N: the
# balanced round-robin, as the reverted stack in build 541's updates/
# ran (FLAMEGRAPH round 136).  xprt_numa_map needs nconnect_percpu=Y,
# so it is held at its default N; the reverted stack had neither.
# EXP_CLI_MOD ("sunrpc/nconnect_percpu=Y ...") holds a run to other
# client module parameters (FLAMEGRAPH round 211).
# Build 554 since 29 November (Mike: "yes, settle 554"; FLAMEGRAPH round
# 213): the tip after round 212 (ee74e02f9fee3), its NFS client stack its
# own, nothing in its updates/; 4.53, 4.59 and 4.48 M IOPS
# (t2-r1904..r1906).
# Build 559 since 1 December (Mike: "yes, update CLI_KERNEL to 559"):
# the gitlab build rebased onto upstream 7.3-stable v7.3.7, its NFS
# client stack its own (sunrpc 85BF), nothing in its updates/.
# Since 2 December its updates/ holds FLAMEGRAPH round 250's stack (Mike:
# "keep this code ... and add using it to the settled.sh"): 559's own
# source with 9acb465704eae, an O_DIRECT READ's pages in one header over
# RPC (nfs 44B7, sunrpc 4CA9), and /etc/modprobe.d/zc-nfs.conf sets
# nfs.direct_read_batching=1 at every load: the client's CPU a 256 KiB
# READ 89.5 us against 107.7.  Since 2 December, late, round 255's (nfs
# 9092, H255: NOWAIT READs from io_uring's registered buffers batched too,
# an I/O of one page not; IOPS, READ and WRITE passes held).  Since 3
# December, round 258's (nfs A21E, H258: a batch's pages extracted
# without a reference; the client 3.7 us less a READ).  Since 3
# December, late, round 259's (nfs 1CE3, H259: O_DIRECT WRITEs batched
# into one header by RPC; the client 49.0 us a 256 KiB WRITE against
# 90.1), and zc-nfs.conf also sets nfs.direct_write_batching=1, audited
# at Y.  Since 4 December, rounds 264 and 265's (nfs 9836, H265: an
# O_DIRECT READ, and a flexfiles DS READ, completed without a trip to
# nfsiod; IOPS +2.1%, the client 3.0% less a READ), the parameters the
# same.  Nothing here writes to the client, so the
# audit reads it: a loaded module without the parameter (559's own nfs)
# is BAD, not "not loaded".
CLI_KERNEL=7.3.7-18.hs.559.canary.el9.x86_64
CLI_CMDLINE="idle=poll processor.max_cstate=1 intel_idle.max_cstate=0 iommu=off selinux=0"
declare -A CLI_MOD=([sunrpc/nconnect_percpu]=N [sunrpc/xprt_numa_map]=N [nfs/nowait_writable]=N [nfs/direct_read_batching]=Y [nfs/direct_write_batching]=Y)
declare -A CLI_WQ=([rpciod/per_cpu]=1 [xprtiod/per_cpu]=0 [xprtiod/affinity_strict]=1)
CLI_MTU=9000
CLI_WQ_SCOPE_REST=cache_shard
# The client ports' RX rings, 256 entries a channel since 26 November
# (Mike: "settle the client's rx rings at 256"; FLAMEGRAPH round 199):
# against mlx5's 1024 the READ pass costs the client 99 us of CPU a
# 256 KiB READ against 119 and 2.75 bytes of its memory a byte read
# against 4.0, its drops all but end, for a rate about 1.1 GB/s lower
# (81.56 to 81.93 against 82.70 and 82.72); WRITEs and IOPS are as at
# 1024.  Set on the client by its udev rule
# /etc/udev/rules.d/99-zc-rx-ring.rules (at boot); EXP_CLI_RX_RING
# holds a run to another size.
CLI_RX_RING=256
SRV_QDISC=fq_codel	# under the mq of each server port; apply puts it back (round 07 tries pfifo_fast)
GRO_MAX=65536	# each server port's gro_max_size and gro_ipv4_max_size (round 09 tries BIG TCP)
gro_max() { ip -d link show $1 | grep -oE 'gro_(ipv4_)?max_size [0-9]+' | awk '{print $2}' | sort -u | paste -sd,; }
set_gro_max() { ip link set dev $1 gro_max_size $2 gro_ipv4_max_size $2; }
# each server port's gso_max_size and gso_ipv4_max_size: the largest skb TCP
# builds to send.  Above 64 KiB it needs an xeu with tso_max_size (FLAMEGRAPH
# round 243); EXP_GSO_MAX holds a run, and apply, to another size.
GSO_MAX=65536
# tardis2 at 256 KiB since 2 December (FLAMEGRAPH round 243, Mike: "keep
# it"): kmod-xsight Release 18's xeu (tso_max_size), installed from its
# RPM, takes it.
[ $HOST = tardis2 ] && GSO_MAX=262144
GSO=${EXP_GSO_MAX:-$GSO_MAX}
gso_max() { ip -d link show $1 | grep -oE 'gso_(ipv4_)?max_size [0-9]+' | awk '{print $2}' | sort -u | paste -sd,; }
set_gso_max() { ip link set dev $1 gso_max_size $2 gso_ipv4_max_size $2; }
# NAPI's deferral of a port's receive interrupts, as napi_defer_hard_irqs
# and gro_flush_timeout in ns: a poll that completes leaves the ring masked
# and NAPI polls again from the timer, unmasking only after that many polls
# in a row find nothing.  2/10000 on port a since FLAMEGRAPH round 44 (Mike,
# 29 October): the rings 10.0k cycles a loaned WRITE fewer (7.1%), the
# receive interrupts 10.7 to 1.25 a WRITE, no rate lost and the region's
# peak not raised; 2/30000 fell to 34 GB/s for seconds at a time.  Port b
# too since 30 October (Mike): in copy mode on two ports (build 504, third
# boot, six drives, stack 64), 2/10000 on both took the rings 6% fewer
# cycles a WRITE than 0/0 and nfsd 3% fewer, at the same rate and with the
# region's pages in use unchanged, in two runs that count.  Both outlive an
# open of the port; place writes them all the same.
declare -A DEFER=([a]=2/10000 [b]=2/10000)
defer() { echo "$(cat /sys/class/net/$1/napi_defer_hard_irqs)/$(cat /sys/class/net/$1/gro_flush_timeout)"; }
set_defer() { echo ${2%/*} > /sys/class/net/$1/napi_defer_hard_irqs && echo ${2#*/} > /sys/class/net/$1/gro_flush_timeout; }
# NFS is kept out of conntrack (FLAMEGRAPH round 01, 23 October): a table
# that needs conntrack puts it on every packet.  On tardis2's one-port loan
# run, deleting the table and loading zc-notrack.nft took the rings from 92.6
# to 78.7 us a WRITE and nfsd from 14.5% to 13.4% busy.  podman's netavark leaves its inet netavark table
# (NAT chains) behind after a container's network goes, until a reboot; apply
# deletes it while no container runs, and zc-notrack.nft keeps port 2049's
# packets untracked when a container brings it back: loaded only while some
# table registers conntrack hooks, since its own chains cost the rings 2.5 us
# a loaned WRITE when there is nothing to skip (round 08, 24 October).
NOTRACK=$(dirname "$(readlink -f "$0")")/zc-notrack.nft
conntrack_hooks() { nft list hooks 2> /dev/null | grep -c conntrack; }
containers() { command -v podman > /dev/null && podman ps -q 2> /dev/null | wc -l || echo 0; }
SUNRPC=/sys/module/sunrpc/parameters
DRC=/sys/module/nfsd/parameters/drc_max_entries
XM=/sys/module/xeu/parameters/irq_msix_mask

pci_of() { basename "$(readlink -f $1)"; }	# pci_of <sysfs device link>
mrrs() {	# mrrs <pci address>: its PCIe MaxReadReq in bytes, from DevCtl bits 14:12
	local v; v=$(setpci -s $1 CAP_EXP+0x08.w 2> /dev/null) || { echo unreadable; return; }
	echo $(( 128 << ((0x$v >> 12) & 7) ))
}
set_mrrs() {	# set_mrrs <pci address> <bytes>
	local v c=0; v=$(setpci -s $1 CAP_EXP+0x08.w) || return 1
	while [ $(( 128 << c )) -lt $2 ]; do c=$(( c + 1 )); done
	setpci -s $1 CAP_EXP+0x08.w=$(printf %04x $(( (0x$v & ~(7 << 12)) | (c << 12) )))
}

# --- reading the live state -------------------------------------------------
port_irqs() {	# port_irqs <dev>: "<irq> <name>" for each of the port's interrupts
	local pci; pci=$(basename "$(readlink -f /sys/class/net/$1/device)")
	for i in $(ls /sys/bus/pci/devices/$pci/msi_irqs); do
		echo "$i $(awk -v i="$i:" '$1 == i {print $NF}' /proc/interrupts)"
	done
}
xps_cpu() {	# xps_cpu <mask file>: the one CPU a mask names, "none", or "many"
	local v; v=$(tr -d ',\n' < "$1"); v=$(( 16#${v:-0} ))
	[ $v = 0 ] && { echo none; return; }
	[ $(( v & (v - 1) )) != 0 ] && { echo many; return; }
	local c=0; while [ $(( (v >> c) & 1 )) = 0 ]; do c=$(( c + 1 )); done; echo $c
}
xeu_release() {	# the loaded xeu's kmod-xsight release, or why it cannot be told
	local f; f=$(modinfo -n xeu 2>/dev/null) || { echo "no xeu"; return; }
	[ "$(cat /sys/module/xeu/srcversion 2>/dev/null)" = "$(modinfo -F srcversion "$f")" ] ||
		{ echo "loaded xeu is not $f"; return; }
	# EXP_XEU_RELEASE: an xeu built from kernel-rpmtree's spec but not
	# installed from its RPM (FLAMEGRAPH round 153's Release 18 in updates/)
	# (rpm -qf prints "not owned" on stdout, so its status decides)
	local r; r=$(rpm -qf --qf '%{RELEASE}\n' "$f" 2>/dev/null) &&
		{ echo "$r" | head -1 | sed 's/\..*//'; return; }
	[ -n "${EXP_XEU_RELEASE:-}" ] && echo "$EXP_XEU_RELEASE" || echo "$f not from an RPM"
}
nfsd_cpus() {	# how many of nfsd's threads are allowed which CPUs
	for t in $(pgrep -x nfsd); do taskset -cp $t 2> /dev/null | awk '{print $NF}'; done | sort | uniq -c | awk '{printf "%s%s on %s", (NR > 1 ? ", " : ""), $1, $2}'
}

# --- the audit ----------------------------------------------------------------
BAD=0; OFF=""
ok()  { printf '  ok   %-34s %s\n' "$1" "$2"; }
bad() { printf '  BAD  %-34s %s (want %s)\n' "$1" "$2" "$3"; BAD=$(( BAD + 1 )); }
want() {	# want <item> <live> <expected>
	if [ "$2" = "$3" ]; then ok "$1" "$2"; else bad "$1" "$2" "$3"; fi
}

mode_expect() {	# fill EXPECT[] and ENTRIES[] for a mode, EXP_* applied over it
	local mode=$1 k
	declare -gA EXPECT=() ENTRIES=([a]=256 [b]=256) SETTLED=()
	for k in "${!REST[@]}"; do EXPECT[$k]=${REST[$k]}; done
	case $mode in
	rest|one) ;;
	two)	EXPECT[svc_tcp_rx_rcvbuf]=$TWO_RCVBUF; EXPECT[svc_tcp_rx_linger_us]=0
		ENTRIES=([a]=128 [b]=128) ;;
	cell)	: ;;	# its plan line, below
	*)	echo "unknown mode: $mode"; exit 2 ;;
	esac
	for k in "${!EXPECT[@]}"; do SETTLED[$k]=${EXPECT[$k]}; done
	SETTLED[entries_a]=${ENTRIES[a]}; SETTLED[entries_b]=${ENTRIES[b]}
	# What a run sets on purpose
	[ -n "${EXP_RCVBUF:-}" ] && EXPECT[svc_tcp_rx_rcvbuf]=$EXP_RCVBUF
	[ -n "${EXP_LINGER:-}" ] && EXPECT[svc_tcp_rx_linger_us]=$EXP_LINGER
	[ -n "${EXP_LOWAT:-}" ] && EXPECT[svc_tcp_rx_lowat]=$EXP_LOWAT
	[ -n "${EXP_COPY_THREADS:-}" ] && EXPECT[svc_tcp_rx_copy_threads]=$EXP_COPY_THREADS
	[ -n "${EXP_KEEP:-}" ] && EXPECT[svc_tcp_rx_keep]=$EXP_KEEP
	[ -n "${EXP_WANT_EIGHTHS:-}" ] && EXPECT[svc_tcp_rx_want_eighths]=$EXP_WANT_EIGHTHS
	[ -n "${EXP_SPARE:-}" ] && EXPECT[svc_tcp_spare_bytes_max]=$EXP_SPARE
	[ -n "${EXP_BUDGET:-}" ] && EXPECT[svc_tcp_rx_budget_pages]=$EXP_BUDGET
	[ -n "${EXP_BUDGET_RESERVE:-}" ] && EXPECT[svc_tcp_rx_budget_reserve]=$EXP_BUDGET_RESERVE
	[ -n "${EXP_TARGET_WINDOW:-}" ] && EXPECT[svc_tcp_rx_target_window]=$EXP_TARGET_WINDOW
	[ -n "${EXP_ENTRIES_A:-${EXP_ENTRIES:-}}" ] && ENTRIES[a]=${EXP_ENTRIES_A:-$EXP_ENTRIES}
	[ -n "${EXP_ENTRIES_B:-${EXP_ENTRIES:-}}" ] && ENTRIES[b]=${EXP_ENTRIES_B:-$EXP_ENTRIES}
	for k in "${!EXPECT[@]}"; do
		[ "${EXPECT[$k]}" = "${SETTLED[$k]}" ] || OFF="$OFF $k=${EXPECT[$k]}"
	done
	[ "${ENTRIES[a]}" = "${SETTLED[entries_a]}" ] || OFF="$OFF rings_a=${ENTRIES[a]}"
	[ "${ENTRIES[b]}" = "${SETTLED[entries_b]}" ] || OFF="$OFF rings_b=${ENTRIES[b]}"
	[ -n "${EXP_NFSD_CPUS:-}" ] && OFF="$OFF nfsd_cpus=$EXP_NFSD_CPUS"
	[ -n "${EXP_RTC_READ:-}" ] && [ "$EXP_RTC_READ" != "$RTC_READ_SETTLED" ] && OFF="$OFF rtc_read=$EXP_RTC_READ"
	[ "$RTC_CPUS" != "$RTC_CPUS_SETTLED" ] && OFF="$OFF svc_rtc_cpus=${RTC_CPUS:-none}"
	[ "$RTC_SPILL_CPUS" != "$RTC_SPILL_CPUS_SETTLED" ] && OFF="$OFF svc_rtc_spill_cpus=${RTC_SPILL_CPUS:-none}"
	[ "$RTC_SPILL_WEIGHT" != "$RTC_SPILL_WEIGHT_SETTLED" ] && OFF="$OFF svc_rtc_spill_weight=$RTC_SPILL_WEIGHT"
	[ "$RTC_SEND_MORE" != "$RTC_SEND_MORE_SETTLED" ] && OFF="$OFF svc_rtc_send_more=$RTC_SEND_MORE"
	[ "$RTC_REBALANCE_MS" != "$RTC_REBALANCE_MS_SETTLED" ] && OFF="$OFF svc_rtc_rebalance_ms=$RTC_REBALANCE_MS"
	[ "$RTC_REBALANCE_COUNT" != "$RTC_REBALANCE_COUNT_SETTLED" ] && OFF="$OFF svc_rtc_rebalance_count=$RTC_REBALANCE_COUNT"
	[ "$REPLY_RECYCLE" != "$REPLY_RECYCLE_SETTLED" ] && OFF="$OFF svc_reply_recycle=$REPLY_RECYCLE"
	[ "$REPLY_TX_VOLATILE" != "$REPLY_TX_VOLATILE_SETTLED" ] && OFF="$OFF svc_reply_tx_volatile=$REPLY_TX_VOLATILE"
	[ "$REPLY_TX_MIN_AGE_US" != "$REPLY_TX_MIN_AGE_US_SETTLED" ] && OFF="$OFF svc_reply_tx_min_age_us=$REPLY_TX_MIN_AGE_US"
	[ "$REPLY_TX_DISCARD" != "$REPLY_TX_DISCARD_SETTLED" ] && OFF="$OFF svc_reply_tx_discard=$REPLY_TX_DISCARD"
	[ "$RTC_BALANCE" != "$RTC_BALANCE_SETTLED" ] && OFF="$OFF svc_rtc_balance=$RTC_BALANCE"
	[ -n "$SVCAUTH_BORROW" ] && OFF="$OFF svcauth_borrow=$SVCAUTH_BORROW"
	[ -n "$EXPORT_BORROW_SLOTS" ] && OFF="$OFF export_borrow_slots=$EXPORT_BORROW_SLOTS"
	[ -n "$FH_BORROW_SLOTS" ] && OFF="$OFF fh_borrow_slots=$FH_BORROW_SLOTS"
	[ "$RTC_SEND_MAX" != "$RTC_SEND_MAX_SETTLED" ] && OFF="$OFF svc_rtc_send_max=$RTC_SEND_MAX"
	[ "$RFS" != "$RFS_SETTLED" ] && OFF="$OFF rfs=$RFS"
	[ -n "$RPS_CPUS" ] && OFF="$OFF rps=$RPS_CPUS"
	[ "$TX_DEFER" != 0 ] && OFF="$OFF skb_tx_defer_max=$TX_DEFER"
	[ -n "${EXP_REFILL:-}" ] && [ "$EXP_REFILL" != "${XEU[rx_refill_thresh]}" ] && OFF="$OFF rx_refill_thresh=$EXP_REFILL"
	[ "${EXP_NOTRACK:-}" = absent ] && OFF="$OFF zc_notrack=absent"
	[ "${EXP_NETAVARK:-}" = present ] && OFF="$OFF netavark=present"
	[ -n "${EXP_GRO_MAX:-}" ] && [ "$EXP_GRO_MAX" != "$GRO_MAX" ] && OFF="$OFF gro_max=$EXP_GRO_MAX"
	[ "$GSO" != "$GSO_MAX" ] && OFF="$OFF gso_max=$GSO"
	for k in $PORTS; do [ -n "${EXP_DEFER:-}" ] && [ "$EXP_DEFER" != "${DEFER[$k]}" ] && OFF="$OFF defer_$k=$EXP_DEFER"; done
	[ -n "${EXP_SRV_QDISC:-}" ] && [ "$EXP_SRV_QDISC" != "$SRV_QDISC" ] && OFF="$OFF srv_qdisc=$EXP_SRV_QDISC"
	[ -n "${EXP_SKB_DEFER_MAX:-}" ] && [ "$EXP_SKB_DEFER_MAX" != "${SYSCTL[net.core.skb_defer_max]}" ] && OFF="$OFF skb_defer_max=$EXP_SKB_DEFER_MAX"
	[ -n "${EXP_TCP_LOB:-}" ] && [ "$EXP_TCP_LOB" != "$TCP_LOB_SETTLED" ] && OFF="$OFF tcp_limit_output_bytes=$EXP_TCP_LOB"
	[ "$NFSD_THREADS" != "$NFSD_THREADS_SETTLED" ] && OFF="$OFF nfsd_threads=$NFSD_THREADS"
	[ "$NVME_COAL" != "$NVME_COAL_SETTLED" ] && OFF="$OFF nvme_coal=$NVME_COAL"
	for k in $(printf '%s\n' "${!SYSCTL[@]}" | sort); do
		[ $k = net.ipv4.tcp_limit_output_bytes ] && continue
		[ "${SYSCTL[$k]}" = "${SYSCTL_SETTLED[$k]}" ] || OFF="$OFF $k=${SYSCTL[$k]// /,}"
	done
	[ -n "${EXP_RODATA:-}" ] && [ "$EXP_RODATA" != "$RODATA" ] && OFF="$OFF rodata=$EXP_RODATA"
	[ -n "${EXP_RX_REGION_STACK:-}" ] && [ "$EXP_RX_REGION_STACK" != "$RX_REGION_STACK" ] && OFF="$OFF rx_region_stack=$EXP_RX_REGION_STACK"
	[ -n "${EXP_REGION_PAGES:-}" ] && [ "$EXP_REGION_PAGES" != "$REGION_PAGES" ] && OFF="$OFF region_pages=$EXP_REGION_PAGES"
	[ -n "${EXP_DRC_MAX_ENTRIES:-}" ] && [ "$EXP_DRC_MAX_ENTRIES" != "$DRC_MAX_ENTRIES" ] && OFF="$OFF drc_max_entries=$EXP_DRC_MAX_ENTRIES"
	local xk xv
	for xk in "${!XEU[@]}"; do
		xv=EXP_XEU_$xk
		[ -n "${!xv:-}" ] && [ "${!xv}" != "${XEU[$xk]}" ] && OFF="$OFF $xk=${!xv}"
	done
	[ -n "${EXP_LAYOUT:-}" ] && OFF="$OFF layout=$EXP_LAYOUT"
	[ -n "${EXP_XEU_RELEASE:-}" ] && OFF="$OFF xeu_release=$EXP_XEU_RELEASE"
	[ -n "${EXP_RINGS:-}" ] && [ "$EXP_RINGS" != "$RINGS" ] && OFF="$OFF rings=$EXP_RINGS"
	[ -n "${EXP_QDISC:-}" ] && [ "$EXP_QDISC" != fq_codel ] && OFF="$OFF client_qdisc=$EXP_QDISC"
	[ -n "${EXP_CLI_RX_RING:-}" ] && [ "$EXP_CLI_RX_RING" != "$CLI_RX_RING" ] && OFF="$OFF client_rx_ring=$EXP_CLI_RX_RING"
	[ -n "${EXP_QDISC_A:-}" ] && [ "$EXP_QDISC_A" != fq_codel ] && OFF="$OFF client_qdisc_a=$EXP_QDISC_A"
	[ -n "${EXP_QDISC_B:-}" ] && [ "$EXP_QDISC_B" != fq_codel ] && OFF="$OFF client_qdisc_b=$EXP_QDISC_B"
	return 0
}

audit_nfsd() {
	local n; n=$(pgrep -x nfsd | wc -l)
	want "nfsd threads" "$n" "$NFSD_THREADS"
	want "sunrpc pool_mode" "$(cat $PM 2>/dev/null)" "${EXP_POOL_MODE:-$POOL_MODE}"
	want "nfsd threads in each pool" "$(cat /proc/fs/nfsd/pool_threads 2>/dev/null)" "$(nfsd_pools)"
	want "nfsd threads' CPUs" "$(nfsd_cpus)" "$n on ${EXP_NFSD_CPUS:-$NFSD_CPUSET}"
	local k; for k in "${!NFSD_DBG[@]}"; do
		want "nfsd $k" "$(cat /sys/kernel/debug/nfsd/$k 2>/dev/null)" "${NFSD_DBG[$k]}"
	done
	if [ -e $SUNRPC/svc_rtc_cpus ]; then
		want "sunrpc svc_rtc_cpus" "$(cat $SUNRPC/svc_rtc_cpus)" "$RTC_CPUS"
	elif [ -n "$RTC_CPUS_SETTLED" ]; then
		bad "sunrpc svc_rtc_cpus" "not in this sunrpc" "a sunrpc with 2e2811d21f8c4"
	fi
	if [ -e $SUNRPC/svc_rtc_spill_cpus ]; then
		want "sunrpc svc_rtc_spill_cpus" "$(cat $SUNRPC/svc_rtc_spill_cpus)" "$RTC_SPILL_CPUS"
		want "sunrpc svc_rtc_spill_weight" "$(cat $SUNRPC/svc_rtc_spill_weight)" "$RTC_SPILL_WEIGHT"
	elif [ -n "$RTC_SPILL_CPUS" ]; then
		bad "sunrpc svc_rtc_spill_cpus" "not in this sunrpc" "a sunrpc with 219a15abdd219"
	fi
	if [ -e $SUNRPC/svc_rtc_send_more ]; then
		want "sunrpc svc_rtc_send_more" "$(cat $SUNRPC/svc_rtc_send_more)" "$RTC_SEND_MORE"
	elif [ "$RTC_SEND_MORE" = Y ]; then
		bad "sunrpc svc_rtc_send_more" "not in this sunrpc" "a sunrpc with 852fb67105d5b"
	fi
	if [ -e $SUNRPC/svc_rtc_rebalance_ms ]; then
		want "sunrpc svc_rtc_rebalance_ms" "$(cat $SUNRPC/svc_rtc_rebalance_ms)" "$RTC_REBALANCE_MS"
	elif [ "$RTC_REBALANCE_MS" != 0 ]; then
		bad "sunrpc svc_rtc_rebalance_ms" "not in this sunrpc" "a sunrpc with 4c084f9754fe1"
	fi
	# A sunrpc with the home placement ("sunrpc: give each run-to-completion
	# connection one home CPU by count", 8df2104de6ac; build 573) has no
	# svc_rtc_balance or svc_rtc_rebalance_count: their Y behaviour is built
	# in (svc_rtc_pick_least() for every placement, the count rule as the
	# whole rebalance pass), and the hash pick and the busy rule are gone.
	# Known by svc_rtc_rebalance_ms without svc_rtc_rebalance_gap, which
	# came in together (4c084f9754fe1) and 8df2104 took out alone.  There
	# Y is ok and N cannot be had (Mike, 11 December: "fix settled.sh").
	RTC_HOME=
	[ -e $SUNRPC/svc_rtc_rebalance_ms ] && [ ! -e $SUNRPC/svc_rtc_rebalance_gap ] && RTC_HOME=1
	if [ -e $SUNRPC/svc_rtc_rebalance_count ]; then
		want "sunrpc svc_rtc_rebalance_count" "$(cat $SUNRPC/svc_rtc_rebalance_count)" "$RTC_REBALANCE_COUNT"
	elif [ -n "$RTC_HOME" ] && [ "$RTC_REBALANCE_COUNT" = Y ]; then
		ok "sunrpc svc_rtc_rebalance_count" "Y, built in (8df2104de6ac)"
	elif [ -n "$RTC_HOME" ]; then
		bad "sunrpc svc_rtc_rebalance_count" "built in at Y" "a sunrpc before 8df2104de6ac"
	elif [ "$RTC_REBALANCE_COUNT" != N ]; then
		bad "sunrpc svc_rtc_rebalance_count" "not in this sunrpc" "a sunrpc with 8d133a8f23603"
	fi
	if [ -e $SUNRPC/svc_reply_recycle ]; then
		want "sunrpc svc_reply_recycle" "$(cat $SUNRPC/svc_reply_recycle)" "$REPLY_RECYCLE"
	elif [ "$REPLY_RECYCLE" != 0 ]; then
		bad "sunrpc svc_reply_recycle" "not in this sunrpc" "a sunrpc with 702d0bc4e9134"
	fi
	for _rt in "svc_reply_tx_volatile $REPLY_TX_VOLATILE N 620438ef6e15" \
		"svc_reply_tx_min_age_us $REPLY_TX_MIN_AGE_US 0 c896c8c214e0" \
		"svc_reply_tx_discard $REPLY_TX_DISCARD N 2df8f7d9b8a4"; do
		read -r _rn _rv _roff _rc <<< "$_rt"
		if [ -e $SUNRPC/$_rn ]; then
			want "sunrpc $_rn" "$(cat $SUNRPC/$_rn)" "$_rv"
		elif [ "$_rv" != "$_roff" ]; then
			bad "sunrpc $_rn" "not in this sunrpc" "a sunrpc with $_rc"
		else
			printf '  --   %-34s %s\n' "sunrpc $_rn" "not in this sunrpc"
		fi
	done
	if [ -e $SUNRPC/svc_rtc_balance ]; then
		want "sunrpc svc_rtc_balance" "$(cat $SUNRPC/svc_rtc_balance)" "$RTC_BALANCE"
	elif [ -n "$RTC_HOME" ] && [ "$RTC_BALANCE" = Y ]; then
		ok "sunrpc svc_rtc_balance" "Y, built in (8df2104de6ac)"
	elif [ -n "$RTC_HOME" ]; then
		bad "sunrpc svc_rtc_balance" "built in at Y" "a sunrpc before 8df2104de6ac"
	elif [ "$RTC_BALANCE" = Y ]; then
		bad "sunrpc svc_rtc_balance" "not in this sunrpc" "a sunrpc with fe25e474fa3de"
	fi
	if [ -n "$SVCAUTH_BORROW" ]; then
		if [ -e $SUNRPC/svcauth_borrow ]; then
			want "sunrpc svcauth_borrow" "$(cat $SUNRPC/svcauth_borrow)" "$SVCAUTH_BORROW"
		else
			bad "sunrpc svcauth_borrow" "not in this sunrpc" "a sunrpc with d8161366f11b2"
		fi
	fi
	if [ -n "$EXPORT_BORROW_SLOTS" ]; then
		if [ -e /sys/module/nfsd/parameters/export_borrow_slots ]; then
			want "nfsd export_borrow_slots" "$(cat /sys/module/nfsd/parameters/export_borrow_slots)" "$EXPORT_BORROW_SLOTS"
		else
			bad "nfsd export_borrow_slots" "not in this nfsd" "an nfsd with bbcc6e8d1389d"
		fi
	fi
	if [ -n "$FH_BORROW_SLOTS" ]; then
		if [ -e /sys/module/nfsd/parameters/fh_borrow_slots ]; then
			want "nfsd fh_borrow_slots" "$(cat /sys/module/nfsd/parameters/fh_borrow_slots)" "$FH_BORROW_SLOTS"
		else
			bad "nfsd fh_borrow_slots" "not in this nfsd" "an nfsd with ecd2a7522e0ee"
		fi
	fi
	if [ -e $SUNRPC/svc_rtc_send_max ]; then
		want "sunrpc svc_rtc_send_max" "$(cat $SUNRPC/svc_rtc_send_max)" "$RTC_SEND_MAX"
		if [ "$RTC_SEND_MAX" != 0 ] && ! grep -q '^send_nospace ' /sys/kernel/debug/nfsd/rtc_stats 2>/dev/null; then
			bad "sunrpc send bound's write space" "no send_nospace in rtc_stats" "a sunrpc with 6e2ea298a2dc3"
		fi
	elif [ "$RTC_SEND_MAX" != 0 ]; then
		bad "sunrpc svc_rtc_send_max" "not in this sunrpc" "a sunrpc with f379dad69c793 and its fixes"
	fi
	for k in "${!NFSD_DBG_OPT[@]}"; do
		if [ -e /sys/kernel/debug/nfsd/$k ]; then
			want "nfsd $k" "$(cat /sys/kernel/debug/nfsd/$k)" "${NFSD_DBG_OPT[$k]}"
			if [ $k = rtc_read ] && [ "${NFSD_DBG_OPT[$k]}" = Y ]; then
				if grep -q '^undiverted ' /sys/kernel/debug/nfsd/rtc_stats 2>/dev/null; then
					ok "sunrpc sends WRITEs past rtc" "undiverted in rtc_stats"
				else
					bad "sunrpc sends WRITEs past rtc" "no undiverted in rtc_stats" "a sunrpc with 278b74ad8a0d9"
				fi
			fi
		else
			printf '  --   %-34s %s\n' "nfsd $k" "not in this kernel"
		fi
	done
	want "nfsd max_block_size" "$(cat /proc/fs/nfsd/max_block_size 2>/dev/null)" "${EXP_MAX_BLOCK_SIZE:-$MAX_BLOCK_SIZE}"
	want "nfsd NFSv4" "$(nfsd_v4)" "${EXP_NFSD_V4:-off}"
	want "nfsdcld" "$(nfsdcld_state)" "masked, not running"
	local drc=${EXP_DRC_MAX_ENTRIES:-$DRC_MAX_ENTRIES}
	if [ -e $DRC ]; then
		want "nfsd drc_max_entries" "$(cat $DRC)" "$drc"
		# the size nfsd started with, which a change of the parameter waits on
		[ "$drc" = 0 ] || want "nfsd reply cache entries" "$(drc_live)" "$drc"
	else
		printf '  --   %-34s %s\n' "nfsd drc_max_entries" "not in this kernel"
	fi
}

audit_sysctl() {
	local k w
	local t; t=$(tuned-adm active 2>/dev/null | sed -n 's/^Current active profile: //p')
	want "tuned profile" "${t:-none}" "${TUNED:-none}"
	for k in $(printf '%s\n' "${!SYSCTL[@]}" | sort); do
		w=${SYSCTL[$k]}; [ $k = net.core.skb_defer_max ] && w=${EXP_SKB_DEFER_MAX:-$w}
		want "sysctl $k" "$(sysctl -n $k 2>/dev/null | tr -s ' \t' '  ')" "$w"
	done
	if [ -e /proc/sys/net/core/skb_tx_defer_max ]; then
		want "sysctl net.core.skb_tx_defer_max" "$(cat /proc/sys/net/core/skb_tx_defer_max)" "$TX_DEFER"
	elif [ "$TX_DEFER" != 0 ]; then
		bad "sysctl net.core.skb_tx_defer_max" "not in this kernel" "a kernel with 7bd353fb130ef"
	fi
}

audit_client() {	# read only: nothing on the client is changed from here
	local out k p
	out=$($SSHC "for k in ${!CLI_SYSCTL[*]}; do echo \"\$k \$(sysctl -n \$k | tr -s ' \\t' '  ')\"; done; for d in ${CLI_DEV[*]}; do echo \"qdisc_\$d \$(tc qdisc show dev \$d | awk '\$1 == \"qdisc\" && \$2 != \"mq\" {print \$2}' | sort -u | paste -sd,)\"; echo \"pause_\$d \$(ethtool -a \$d | awk '/^RX:/ {r = \$2} /^TX:/ {t = \$2} END {print r \"/\" t}')\"; echo \"ring_\$d \$(ethtool -g \$d | awk '/^RX:/ {v = \$2} END {print v}')\"; done" 2>/dev/null) ||
		{ bad "client reachable at $CLIMGMT" no yes; return; }
	for k in $(printf '%s\n' "${!CLI_SYSCTL[@]}" | sort); do
		want "client sysctl $k" "$(awk -v k=$k '$1 == k {$1 = ""; sub(/^ /, ""); print}' <<< "$out")" "${CLI_SYSCTL[$k]}"
	done
	for p in $PORTS; do
		local eq=EXP_QDISC_$(tr a-z A-Z <<< $p)
		want "client ${CLI_DEV[$p]} qdisc" "$(awk -v k=qdisc_${CLI_DEV[$p]} '$1 == k {print $2}' <<< "$out")" "${!eq:-${EXP_QDISC:-fq_codel}}"
		want "client ${CLI_DEV[$p]} pause rx/tx" "$(awk -v k=pause_${CLI_DEV[$p]} '$1 == k {print $2}' <<< "$out")" off/off
		want "client ${CLI_DEV[$p]} RX ring" "$(awk -v k=ring_${CLI_DEV[$p]} '$1 == k {print $2}' <<< "$out")" "${EXP_CLI_RX_RING:-$CLI_RX_RING}"
	done
	# the kernel, its command line, workqueues and modules (CLI_KERNEL above)
	out=$($SSHC "echo kernel \$(uname -r); echo cmdline \$(cat /proc/cmdline); \
		for k in ${!CLI_WQ[*]}; do echo wq_\$k \$(cat /sys/devices/virtual/workqueue/\$k 2>/dev/null || echo absent); done; \
		for k in ${!CLI_MOD[*]}; do echo mod_\$k \$( [ -d /sys/module/\${k%%/*} ] && { cat /sys/module/\${k%%/*}/parameters/\${k#*/} 2>/dev/null || echo absent; } || echo unloaded); done; \
		echo scope \$(cat /sys/module/workqueue/parameters/default_affinity_scope); echo irqbalance \$(systemctl is-active irqbalance); \
		for d in ${CLI_DEV[*]}; do echo mtu_\$d \$(cat /sys/class/net/\$d/mtu); done" 2>/dev/null) ||
		{ bad "client reachable at $CLIMGMT" no yes; return; }
	want "client kernel" "$(awk '$1 == "kernel" {print $2}' <<< "$out")" "${EXP_CLI_KERNEL:-$CLI_KERNEL}"
	local cl miss=; cl=$(awk '$1 == "cmdline" {$1 = ""; print}' <<< "$out")
	for k in $CLI_CMDLINE; do [[ " $cl " == *" $k "* ]] || miss="$miss $k"; done
	want "client kernel command line" "${miss:+missing$miss}${miss:-has $CLI_CMDLINE}" "has $CLI_CMDLINE"
	for k in $(printf '%s\n' "${!CLI_WQ[@]}" | sort); do
		local w=${CLI_WQ[$k]} e
		for e in ${EXP_CLI_WQ:-}; do [ "${e%%=*}" = "$k" ] && w=${e#*=}; done
		want "client workqueue $k" "$(awk -v k=wq_$k '$1 == k {print $2}' <<< "$out")" "$w"
	done
	for k in $(printf '%s\n' "${!CLI_MOD[@]}" | sort); do
		local v; v=$(awk -v k=mod_$k '$1 == k {print $2}' <<< "$out")
		local m=${CLI_MOD[$k]}
		for e in ${EXP_CLI_MOD:-}; do [ "${e%%=*}" = "$k" ] && m=${e#*=}; done
		if [ "$v" = unloaded ]; then printf '  --   %-34s %s\n' "client ${k%%/*}.${k#*/}" "module not loaded"; else want "client ${k%%/*}.${k#*/}" "$v" "$m"; fi
	done
	for p in $PORTS; do
		want "client ${CLI_DEV[$p]} MTU" "$(awk -v k=mtu_${CLI_DEV[$p]} '$1 == k {print $2}' <<< "$out")" "$CLI_MTU"
	done
	if [ "${mode:-}" = rest ]; then	# a run sets these, and puts them back after
		want "client workqueue scope" "$(awk '$1 == "scope" {print $2}' <<< "$out")" "$CLI_WQ_SCOPE_REST"
		want "client irqbalance" "$(awk '$1 == "irqbalance" {print $2}' <<< "$out")" active
		# twoport.sh's SRV_ALIAS addresses, removed after each run
		want "server alias addresses (SRV_ALIAS)" "$(for p in $PORTS; do ip -br -4 addr show dev ${PDEV[$p]}; done | grep -oE '192\.168\.[01]\.23[0-9]' | paste -sd ' ' | grep . || echo none)" none
	fi
}

audit_netfilter() {
	local c; c=$(containers)
	# zc_notrack only while some table registers conntrack (round 08):
	# with none, its chains cost every packet for nothing.
	local w=0; [ "$(conntrack_hooks)" != 0 ] && [ "${EXP_NOTRACK:-}" != absent ] && w=4
	want "NFS untracked while conntrack is on" "$(nft list table inet zc_notrack 2> /dev/null | grep -c 'port 2049 notrack')" $w
	if [ $c = 0 ]; then
		want "podman's leftover netavark table" "$(nft list table inet netavark > /dev/null 2>&1 && echo present || echo none)" ${EXP_NETAVARK:-none}
	else
		ok "podman's netavark table" "kept: $c container(s) running"
	fi
}

# No trim of the data drives (Mike, 2 December: "we need to disable all
# trims"; FLAMEGRAPH round 256): the rig's scripts trim only with TRIM=1,
# and systemd's weekly fstrim.timer (fstrim -a, every mounted drive) is
# held disabled.  Each fstrim discards a drive's whole free space again,
# and the passes after trims read slow.
audit_fstrim() {
	want "fstrim.timer disabled" "$(systemctl is-enabled fstrim.timer 2>/dev/null)" disabled
	want "fstrim.timer inactive" "$(systemctl is-active fstrim.timer 2>/dev/null)" inactive
}

audit_irqbalance() {
	local p; p=$(pidof irqbalance)
	want "irqbalance running" "${p:+yes}" yes
	[ -n "$p" ] || return
	want "irqbalance leaves xeu alone" "$(tr '\0' '\n' < /proc/$p/cmdline | grep -cx -- --banmod=xeu)" 1
	want "irqbalance kept off nfsd's CPUs" "$(tr '\0' '\n' < /proc/$p/environ | sed -n 's/^IRQBALANCE_BANNED_CPULIST=//p')" "$NFSD_CPUSET"
}

audit_wq() {
	if [ -n "$WQ_CPUS" ]; then
		want "unbound workqueues on CPUs $WQ_CPUS" "$(cat $WQM)" "$(wq_mask $WQ_CPUS)"
	else
		printf '  --   %-34s %s\n' "unbound workqueue CPUs" "$(cat $WQM) (not held on $HOST)"
	fi
}

srv_qdisc() {	# srv_qdisc <dev>: the qdiscs under the port's mq, one name if all alike
	tc qdisc show dev $1 | awk '$1 == "qdisc" && $2 != "mq" {print $2}' | sort -u | paste -sd,
}
set_srv_qdisc() {	# set_srv_qdisc <dev> <qdisc>: that qdisc on each of the port's transmit queues
	local c
	# noqueue cannot be a class's: as the root it is every queue's (FLAMEGRAPH round 31).
	if [ "$2" = noqueue ]; then tc qdisc replace dev $1 root noqueue; return; fi
	# A root of handle 0: cannot be named as a parent: give the mq one.
	tc qdisc replace dev $1 root handle 100: mq || return 1
	for c in $(tc qdisc show dev $1 | awk '$1 == "qdisc" && $2 != "mq" {sub(/^100:/, "", $5); print $5}'); do
		tc qdisc replace dev $1 parent 100:$c $2 || return 1
	done
}

audit_port() {	# audit_port <a|b>
	local p=$1 d=${PDEV[$1]} c0=${PCPU[$1]} irq name i want_cpu q
	want "$d mtu" "$(cat /sys/class/net/$d/mtu)" $MTU
	want "$d qdisc" "$(srv_qdisc $d)" "${EXP_SRV_QDISC:-$SRV_QDISC}"
	want "$d GRO max size" "$(gro_max $d)" "${EXP_GRO_MAX:-$GRO_MAX}"
	want "$d GSO max size" "$(gso_max $d)" "$GSO"
	want "$d NAPI deferral" "$(defer $d)" "${EXP_DEFER:-${DEFER[$p]}}"
	want "$d rings" "$(ethtool -l $d | awk '/^Combined:/ {v = $2} END {print v}')" ${EXP_RINGS:-$RINGS}
	want "$d ring depth" "$(ethtool -g $d | awk '/^RX:/ {v = $2} END {print v}')" "${ENTRIES[$p]}"
	want "$d threaded NAPI" "$(cat /sys/class/net/$d/threaded)" 0
	# Pause is off at both ends: it was left tx on from 11 October's pause
	# experiment until 15 October unseen (no pause frame ever reached the
	# client, so nothing measured changed, but the setting is off).
	want "$d pause rx/tx" "$(ethtool -a $d | awk '/^RX:/ {r = $2} /^TX:/ {t = $2} END {print r "/" t}')" off/off
	for q in /sys/class/net/$d/queues/rx-*; do
		if [ -n "$RPS_CPUS" ]; then
			want "$d $(basename $q) RPS" "$(cat $q/rps_cpus)" "$(rps_mask $RPS_CPUS)"
		elif [ "$RFS" = 0 ]; then
			want "$d $(basename $q) RPS" "$(xps_cpu $q/rps_cpus)" none
		else
			want "$d $(basename $q) RPS" "$(cat $q/rps_cpus)" "$(rps_mask $NFSD_CPUSET)"
		fi
		want "$d $(basename $q) RFS flows" "$(cat $q/rps_flow_cnt)" $(( RFS / 8 ))
	done
	[ $p = a ] && want "RFS flow table" "$(cat /proc/sys/net/core/rps_sock_flow_entries)" $RFS
	[ -n "${EXP_LAYOUT:-}" ] && { echo "  --   $d interrupts and XPS: not held ($EXP_LAYOUT)"; return; }
	while read -r irq name; do
		case "$name" in
		# More than four rings: ring-irqs.sh puts Rx-i and Tx-i on c0 + i
		$d-Rx-*) i=${name##*-}; [ ${EXP_RINGS:-$RINGS} -gt 4 ] && want_cpu=$(( c0 + i )) || want_cpu=$(( c0 + 2 * i )) ;;
		$d-Tx-*) i=${name##*-}; [ ${EXP_RINGS:-$RINGS} -gt 4 ] && want_cpu=$(( c0 + i )) || want_cpu=$(( c0 + 2 * i + 1 )) ;;
		$d-async) want_cpu=$(( c0 + 1 )) ;;	# with Tx-0
		*) continue ;;
		esac
		want "$name CPU" "$(cat /proc/irq/$irq/smp_affinity_list)/$(cat /proc/irq/$irq/effective_affinity_list)" "$want_cpu/$want_cpu"
	done < <(port_irqs $d | sort -k2 -V)
	for q in /sys/class/net/$d/queues/tx-*; do
		i=${q##*-}
		if [ $XPS_MAP = rxqs ]; then
			want "$d tx-$i XPS CPU" "$(xps_cpu $q/xps_cpus)" none
			want "$d tx-$i XPS by receive queue" "$(xps_cpu $q/xps_rxqs)" $i
		else
			want "$d tx-$i XPS CPU" "$(xps_cpu $q/xps_cpus)" $(( ${PXPS[$p]} + i ))
			want "$d tx-$i XPS by receive queue" "$(xps_cpu $q/xps_rxqs)" none
		fi
	done
}

audit() {
	local mode=$1 k
	mode_expect $mode
	echo "settled.sh audit $mode: kernel $(uname -r), $(date '+%F %T')"
	k=$(grep -oE '(^| )rodata=[^ ]*' /proc/cmdline | tail -1 | sed 's/.*=//' | grep . || echo default)
	if [ -n "${EXP_RODATA:-$RODATA}" ]; then
		want "kernel rodata" "$k" "${EXP_RODATA:-$RODATA}"
	else
		printf '  --   %-34s %s\n' "kernel rodata" "$k (not held on $HOST)"
	fi
	audit_nfsd
	audit_irqbalance
	audit_fstrim
	audit_wq
	audit_netfilter
	audit_sysctl
	if [ "${AUDIT_CLIENT:-1}" = 0 ]; then
		printf '  --   %-34s %s\n' "client" "not audited (AUDIT_CLIENT=0)"
	else
		audit_client
	fi
	for k in $PORTS; do audit_port $k; done
	for k in $(printf '%s\n' "${!EXPECT[@]}" | sort); do
		if [ ! -e $SUNRPC/$k ] && [ -n "${GONE_LATER[$k]:-}${NEW_LATER[$k]:-}" ]; then
			printf '  --   %-34s %s\n' "sunrpc $k" "not in this kernel"
			continue
		fi
		want "sunrpc $k" "$(rx_r $SUNRPC/$k)" "${EXPECT[$k]}"
	done
	if [ $XPS_MAP = rxqs ]; then
		k=$(xeu_release)
		if [[ "$k" =~ ^[0-9]+$ ]] && [ $k -ge $XEU_RXQ_RELEASE ]; then
			ok "xeu records the receive queue" "kmod-xsight release $k"
		else
			bad "xeu records the receive queue" "release $k" ">= $XEU_RXQ_RELEASE, for xps_rxqs"
		fi
	fi
	for k in $(printf '%s\n' "${!XEU[@]}" | sort); do
		w=${XEU[$k]}; [ $k = rx_refill_thresh ] && w=${EXP_REFILL:-$w}
		v=EXP_XEU_$k; w=${!v:-$w}
		if { { [ $k = rx_refill_mid ] && [ "$w" = 0 ]; } || { [ $k = tx_in_rx_napi ] && [ "$w" = N ]; }; } &&
		   [ ! -e /sys/module/xeu/parameters/$k ]; then
			printf '  --   %-34s %s\n' "xeu $k" "not in this xeu"
			continue
		fi
		if [ "$w" = absent ]; then	# a kmod from before the parameter, held to not having it
			want "xeu $k" "$(cat /sys/module/xeu/parameters/$k 2>/dev/null || echo absent)" absent
			continue
		fi
		want "xeu $k" "$(cat /sys/module/xeu/parameters/$k 2>/dev/null)" "$w"
	done
	want "receive region pages" "$(rx_r $PP/rx_region_pages)" ${EXP_REGION_PAGES:-$REGION_PAGES}
	want "receive region made" "$(awk '$1 == "pages" {print $2}' /sys/kernel/debug/page_pool_rx_region 2>/dev/null || echo none)" ${EXP_REGION_PAGES:-$REGION_PAGES}
	if [ -e $PP/rx_region_stack ]; then
		want "receive region stack" "$(rx_r $PP/rx_region_stack)" "${EXP_RX_REGION_STACK:-$RX_REGION_STACK}"
	else
		printf '  --   %-34s %s\n' "receive region stack" "not in this kernel"
	fi
	want "receive region devices" "$(tr ',' '\n' < $PP/rx_region_dev | grep . | sort | paste -sd ' ')" \
		"$(for p in $PORTS; do basename "$(readlink -f /sys/class/net/${PDEV[$p]}/device)"; done | sort | paste -sd ' ')"
	local drv; drv=$(data_drives) || bad "data drives" "$drv" "$DATA_DRIVES"
	for k in $drv; do
		want "$k cache" "$(cat /sys/block/$k/queue/write_cache)" "write through"
		[ "$(mounted_lazytime $k)" = unmounted ] || want "$k mount" "$(mounted_lazytime $k)" "${EXP_LAZYTIME:-$LAZYTIME}"
		want "$k PCIe MaxReadReq" "$(mrrs $(pci_of /sys/block/$k/device/device))" $MRRS
		want "$k interrupt coalescing" "$(nvme_coal $k)" "$NVME_COAL"
	done
	for k in $PORTS; do
		want "${PDEV[$k]} PCIe MaxReadReq" "$(mrrs $(pci_of /sys/class/net/${PDEV[$k]}/device))" $MRRS
	done
	[ $mode = rest ] && want "NFS connections" "$(ss -Htn state established '( sport = :2049 )' | wc -l)" 0
	if [ $BAD != 0 ]; then
		echo "settled.sh audit $mode: FAILED, $BAD item(s) BAD"
		return 1
	fi
	if [ -n "$OFF" ]; then
		echo "settled.sh audit $mode: as the run asks, which is off the settled setting in:$OFF"
	else
		echo "settled.sh audit $mode: the settled setting"
	fi
}

# --- putting it in place --------------------------------------------------------
place() {	# place [a] [b]: the CPU layout of nfsd and of the ports named (both)
	local n p d c0 irq name q i m
	n=$(pgrep -x nfsd | wc -l)
	# Without hammerspace-nfsd-tuning (tardis2) the count is /etc/nfs.conf's,
	# and is put back here; the pinning below is the same either way.
	if [ "$n" != $NFSD_THREADS ] && [ "$n" != 0 ] && ! systemctl cat hammerspace-nfsd-tuning.service > /dev/null 2>&1; then
		echo $NFSD_THREADS > /proc/fs/nfsd/threads; sleep 1; n=$(pgrep -x nfsd | wc -l)
	fi
	[ "$n" = $NFSD_THREADS ] || { echo "nfsd has $n threads, not $NFSD_THREADS: $(systemctl cat hammerspace-nfsd-tuning.service > /dev/null 2>&1 && echo systemctl restart hammerspace-nfsd-tuning || echo systemctl start nfs-server)"; return 1; }
	for t in $(pgrep -x nfsd); do taskset -pc $NFSD_CPUSET $t > /dev/null; done
	for p in ${*:-$PORTS}; do
		d=${PDEV[$p]:?port a or b}; c0=${PCPU[$p]}
		[ "$(ethtool -l $d | awk '/^Combined:/ {v = $2} END {print v}')" = ${EXP_RINGS:-$RINGS} ] ||
			{ echo "$d does not have ${EXP_RINGS:-$RINGS} rings: port-setup.sh (bringup.sh for port a on a fresh boot)"; return 1; }
		# The driver puts a port's interrupts, the async one too, back on
		# CPUs 0-7 at every open; XPS, RPS and threading outlive an open
		# but are set here all the same.
		"$RIG/ring-irqs.sh" $d $c0 > /dev/null
		while read -r irq name; do
			[ "$name" = $d-async ] && echo $(( c0 + 1 )) > /proc/irq/$irq/smp_affinity_list	# with Tx-0
		done < <(port_irqs $d)
		for q in /sys/class/net/$d/queues/tx-*; do
			i=${q##*-}
			if [ $XPS_MAP = rxqs ]; then
				echo 0 > $q/xps_cpus
				printf '%x\n' $(( 1 << i )) > $q/xps_rxqs
				continue
			fi
			m=$(( 1 << (${PXPS[$p]} + i) ))	# as the kernel prints a mask: 32-bit words, high first
			printf '%08x,%08x\n' $(( (m >> 32) & 0xffffffff )) $(( m & 0xffffffff )) > $q/xps_cpus
			echo 0 > $q/xps_rxqs
		done
		for q in /sys/class/net/$d/queues/rx-*; do
			if [ -n "$RPS_CPUS" ]; then rps_mask $RPS_CPUS > $q/rps_cpus
			elif [ "$RFS" = 0 ]; then echo 0 > $q/rps_cpus; else rps_mask $NFSD_CPUSET > $q/rps_cpus; fi
			echo $(( RFS / 8 )) > $q/rps_flow_cnt
		done
		echo $RFS > /proc/sys/net/core/rps_sock_flow_entries
		echo 0 > /sys/class/net/$d/threaded
		set_defer $d ${DEFER[$p]}
		# irq_tuning.service set this until it was masked (below); a reload
		# of xeu puts it back to the card's 256.
		set_mrrs $(pci_of /sys/class/net/$d/device) $MRRS
		ethtool -A $d rx off tx off 2> /dev/null
	done
}

drc_live() { awk -F: '/^max entries/ {print $2 + 0}' /proc/fs/nfsd/reply_cache_stats 2>/dev/null; }

# The two sizes read only when nfsd starts and when a pool is made, and
# xeu's irq_msix_mask, read when a port opens: put in place by restarting
# nfs-server and opening the ports again, so only with nothing connected.
# Before place, which both undo.  A value written to irq_msix_mask by hand
# without an open is not what the rings run; the audit cannot tell.
sizes() {
	local drc=${EXP_DRC_MAX_ENTRIES:-$DRC_MAX_ENTRIES} stk=${EXP_RX_REGION_STACK:-$RX_REGION_STACK} p
	local idle; [ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] && idle=1
	# NFSv3 only, nfsdcld masked and stopped (above, V3ONLY_CONF), but
	# for a run held to NFSv4 (EXP_NFSD_V4=on), whose v4 is left on
	if [ "${EXP_NFSD_V4:-off}" = on ]; then
		echo "nfsd's NFSv4 left on for this run (EXP_NFSD_V4=on)"
	elif [ ! -s $V3ONLY_CONF ]; then
		mkdir -p ${V3ONLY_CONF%/*} && printf '[nfsd]\nvers4=n\nvers4.0=n\nvers4.1=n\nvers4.2=n\n' > $V3ONLY_CONF || return 1
		echo "NFSv4 off at nfs-server's next start: $V3ONLY_CONF"
	fi
	if [ "$(systemctl is-enabled nfsdcld 2>/dev/null)" != masked ]; then
		echo "nfsdcld: masked"
		systemctl mask nfsdcld > /dev/null 2>&1 || return 1
	fi
	pgrep -x nfsdcld > /dev/null && { echo "nfsdcld: stopped"; systemctl stop nfsdcld; pkill -x nfsdcld; }
	if [ "$(nfsd_v4)" = on ] && [ "${EXP_NFSD_V4:-off}" != on ]; then
		if [ -n "${idle:-}" ]; then
			echo "nfsd has NFSv4 on: restarting nfs-server, v3 only"
			systemctl restart nfs-server || return 1
		else
			echo "NFS connections are up: nfsd's NFSv4 is left on"
		fi
	fi
	local fhb=/sys/module/nfsd/parameters/fh_borrow_slots
	if [ -n "$FH_BORROW_SLOTS" ] && [ -w $fhb ] && [ "$(cat $fhb)" != "$FH_BORROW_SLOTS" ]; then
		if [ -n "${idle:-}" ]; then
			# read as each thread and rtc rqst starts: restart them
			echo "nfsd fh_borrow_slots $FH_BORROW_SLOTS (was $(cat $fhb)): restarting nfs-server"
			echo "$FH_BORROW_SLOTS" > $fhb && systemctl restart nfs-server || return 1
		else
			echo "NFS connections are up: nfsd fh_borrow_slots is left at $(cat $fhb)"
		fi
	fi
	local pm=${EXP_POOL_MODE:-$POOL_MODE} cur; cur=$(cat $PM 2>/dev/null)
	if [ -n "$cur" ] && [ "$cur" != "$pm" ]; then
		if [ -n "${idle:-}" ]; then
			# -EBUSY while a pooled service holds the map: write it with nfsd stopped
			echo "sunrpc pool_mode $pm (was $cur): restarting nfs-server"
			systemctl stop nfs-server && echo "$pm" > $PM && systemctl start nfs-server || return 1
		else
			echo "NFS connections are up: sunrpc pool_mode is left at $cur"
		fi
	fi
	local mbs=${EXP_MAX_BLOCK_SIZE:-$MAX_BLOCK_SIZE}
	cur=$(cat /proc/fs/nfsd/max_block_size 2>/dev/null)
	if [ -n "$cur" ] && [ "$cur" != "$mbs" ]; then
		if [ -n "${idle:-}" ]; then
			echo "nfsd max_block_size $mbs (was $cur): restarting nfs-server"
			# the drop-in zc-max-block-size.conf writes it at each start
			if [ "$mbs" = "$MAX_BLOCK_SIZE" ]; then rm -f /run/zc-max-block-size; else echo "$mbs" > /run/zc-max-block-size; fi
			systemctl restart nfs-server || return 1
		else
			echo "NFS connections are up: nfsd max_block_size is left at $cur"
		fi
	fi
	if [ -e $DRC ] && { [ "$(cat $DRC)" != "$drc" ] || { [ "$drc" != 0 ] && [ "$(drc_live)" != "$drc" ]; }; }; then
		if [ -n "${idle:-}" ]; then
			echo "$drc" > $DRC
			echo "nfsd drc_max_entries $drc: restarting nfs-server"
			systemctl restart nfs-server || return 1
		else
			echo "NFS connections are up: nfsd's reply cache is left as it is"
		fi
	fi
	local msx=${EXP_XEU_irq_msix_mask:-${XEU[irq_msix_mask]}} why=
	[ -e $PP/rx_region_stack ] && [ "$(rx_r $PP/rx_region_stack)" != "$stk" ] && why="rx_region_stack $stk"
	[ -e $XM ] && [ "$(cat $XM)" != "$msx" ] && why="${why:+$why, }xeu irq_msix_mask $msx"
	if [ -n "$why" ]; then
		if [ -n "${idle:-}" ]; then
			[ -e $PP/rx_region_stack ] && echo "$stk" > $PP/rx_region_stack
			[ -e $XM ] && echo "$msx" > $XM
			for p in $PORTS; do
				echo "$why: opening ${PDEV[$p]} again"
				ip link set ${PDEV[$p]} down && sleep 2 && ip link set ${PDEV[$p]} up || return 1
			done
			sleep 10
		else
			echo "NFS connections are up: $why left as it is"
		fi
	fi
}

mounted_lazytime() {	# DRIVE: lazytime, nolazytime, or unmounted
	local o; o=$(findmnt -rn -o OPTIONS /dev/$1 | head -1)
	[ -n "$o" ] || { echo unmounted; return; }
	case ",$o," in *,lazytime,*) echo lazytime ;; *) echo nolazytime ;; esac
}
set_lazytime() {	# remount each mounted data drive to EXP_LAZYTIME or the settled option
	local k m w=${EXP_LAZYTIME:-$LAZYTIME}
	for k in $(data_drives); do
		m=$(findmnt -rn -o TARGET /dev/$k | head -1)
		[ -n "$m" ] && [ "$(mounted_lazytime $k)" != "$w" ] && mount -o remount,$w "$m"
	done
}
apply() {	# the sizes, the CPU layout, the resting module settings, and the audit
	local k
	sizes || return 1
	place || return 1
	for k in "${!SYSCTL[@]}"; do
		[ "$(sysctl -n $k | tr -s ' \t' '  ')" = "${SYSCTL[$k]}" ] || sysctl -qw "$k=${SYSCTL[$k]}"
	done
	[ -w /proc/sys/net/core/skb_tx_defer_max ] && echo $TX_DEFER > /proc/sys/net/core/skb_tx_defer_max
	[ -n "$WQ_CPUS" ] && [ "$(cat $WQM)" != "$(wq_mask $WQ_CPUS)" ] && echo "$(wq_mask $WQ_CPUS)" > $WQM
	for k in $PORTS; do [ "$(srv_qdisc ${PDEV[$k]})" = "$SRV_QDISC" ] || set_srv_qdisc ${PDEV[$k]} $SRV_QDISC; done
	for k in $PORTS; do [ "$(gro_max ${PDEV[$k]})" = "$GRO_MAX" ] || set_gro_max ${PDEV[$k]} $GRO_MAX; done
	for k in $PORTS; do [ "$(gso_max ${PDEV[$k]})" = "$GSO" ] || set_gso_max ${PDEV[$k]} $GSO; done
	k=${EXP_XEU_rx_prefetch:-${XEU[rx_prefetch]}}
	[ -w $XP ] && [ "$(cat $XP)" != "$k" ] && echo "$k" > $XP
	k=${EXP_XEU_rx_gro_frags:-${XEU[rx_gro_frags]}}
	[ -w $XG ] && [ "$(cat $XG)" != "$k" ] && echo "$k" > $XG
	k=${EXP_XEU_rx_refill_mid:-${XEU[rx_refill_mid]}}
	[ -w $XR ] && [ "$(cat $XR)" != "$k" ] && echo "$k" > $XR
	[ "$(containers)" = 0 ] && nft list table inet netavark > /dev/null 2>&1 && nft delete table inet netavark
	if [ "$(conntrack_hooks)" != 0 ]; then
		[ "$(nft list table inet zc_notrack 2> /dev/null | grep -c 'port 2049 notrack')" = 4 ] || nft -f "$NOTRACK"
	else
		nft delete table inet zc_notrack 2> /dev/null
	fi
	if [ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ]; then
		for k in "${!REST[@]}"; do
			[ -w $SUNRPC/$k ] && [ "$(rx_r $SUNRPC/$k)" != "${REST[$k]}" ] && rx_w $SUNRPC/$k "${REST[$k]}"
		done
		for k in "${!NFSD_DBG[@]}"; do
			[ "$(cat /sys/kernel/debug/nfsd/$k 2>/dev/null)" = "${NFSD_DBG[$k]}" ] || echo "${NFSD_DBG[$k]}" > /sys/kernel/debug/nfsd/$k
		done
		[ -w $SUNRPC/svc_rtc_cpus ] && [ "$(cat $SUNRPC/svc_rtc_cpus)" != "$RTC_CPUS" ] && echo "${RTC_CPUS:-}" > $SUNRPC/svc_rtc_cpus
		[ -w $SUNRPC/svc_rtc_balance ] && [ "$(cat $SUNRPC/svc_rtc_balance)" != "$RTC_BALANCE" ] && echo $RTC_BALANCE > $SUNRPC/svc_rtc_balance
		[ -w $SUNRPC/svc_rtc_spill_cpus ] && [ "$(cat $SUNRPC/svc_rtc_spill_cpus)" != "$RTC_SPILL_CPUS" ] && echo "${RTC_SPILL_CPUS:-}" > $SUNRPC/svc_rtc_spill_cpus
		[ -w $SUNRPC/svc_rtc_spill_weight ] && [ "$(cat $SUNRPC/svc_rtc_spill_weight)" != "$RTC_SPILL_WEIGHT" ] && echo $RTC_SPILL_WEIGHT > $SUNRPC/svc_rtc_spill_weight
		[ -w $SUNRPC/svc_rtc_send_more ] && [ "$(cat $SUNRPC/svc_rtc_send_more)" != "$RTC_SEND_MORE" ] && echo $RTC_SEND_MORE > $SUNRPC/svc_rtc_send_more
		[ -w $SUNRPC/svc_rtc_rebalance_ms ] && [ "$(cat $SUNRPC/svc_rtc_rebalance_ms)" != "$RTC_REBALANCE_MS" ] && echo $RTC_REBALANCE_MS > $SUNRPC/svc_rtc_rebalance_ms
		[ -w $SUNRPC/svc_rtc_rebalance_count ] && [ "$(cat $SUNRPC/svc_rtc_rebalance_count)" != "$RTC_REBALANCE_COUNT" ] && echo $RTC_REBALANCE_COUNT > $SUNRPC/svc_rtc_rebalance_count
		[ -w $SUNRPC/svc_reply_recycle ] && [ "$(cat $SUNRPC/svc_reply_recycle)" != "$REPLY_RECYCLE" ] && echo $REPLY_RECYCLE > $SUNRPC/svc_reply_recycle
		[ -w $SUNRPC/svc_reply_tx_volatile ] && [ "$(cat $SUNRPC/svc_reply_tx_volatile)" != "$REPLY_TX_VOLATILE" ] && echo $REPLY_TX_VOLATILE > $SUNRPC/svc_reply_tx_volatile
		[ -w $SUNRPC/svc_reply_tx_min_age_us ] && [ "$(cat $SUNRPC/svc_reply_tx_min_age_us)" != "$REPLY_TX_MIN_AGE_US" ] && echo $REPLY_TX_MIN_AGE_US > $SUNRPC/svc_reply_tx_min_age_us
		[ -w $SUNRPC/svc_reply_tx_discard ] && [ "$(cat $SUNRPC/svc_reply_tx_discard)" != "$REPLY_TX_DISCARD" ] && echo $REPLY_TX_DISCARD > $SUNRPC/svc_reply_tx_discard
		[ -n "$SVCAUTH_BORROW" ] && [ -w $SUNRPC/svcauth_borrow ] && [ "$(cat $SUNRPC/svcauth_borrow)" != "$SVCAUTH_BORROW" ] && echo $SVCAUTH_BORROW > $SUNRPC/svcauth_borrow
		_ebs=/sys/module/nfsd/parameters/export_borrow_slots
		[ -n "$EXPORT_BORROW_SLOTS" ] && [ -w $_ebs ] && [ "$(cat $_ebs)" != "$EXPORT_BORROW_SLOTS" ] && echo $EXPORT_BORROW_SLOTS > $_ebs
		[ -w $SUNRPC/svc_rtc_send_max ] && [ "$(cat $SUNRPC/svc_rtc_send_max)" != "$RTC_SEND_MAX" ] && echo $RTC_SEND_MAX > $SUNRPC/svc_rtc_send_max
		for k in "${!NFSD_DBG_OPT[@]}"; do
			[ -e /sys/kernel/debug/nfsd/$k ] || continue
			[ "$(cat /sys/kernel/debug/nfsd/$k)" = "${NFSD_DBG_OPT[$k]}" ] || echo "${NFSD_DBG_OPT[$k]}" > /sys/kernel/debug/nfsd/$k
		done
	else
		echo "NFS connections are up: the sunrpc settings are left as they are"
	fi
	set_lazytime
	[ "$(systemctl is-enabled fstrim.timer 2>/dev/null)" = disabled ] || systemctl disable --now fstrim.timer > /dev/null 2>&1
	set_nvme_coal
	audit rest
}

show() {
	BAD=0; audit "${1:-rest}" 2>&1 | sed -n 's/^  \(ok\|BAD\) *//p'
}

case "${1:-}" in
audit) audit "${2:?mode: rest, two, one or cell}" ;;
apply) apply ;;
place) shift; place "$@" ;;
gro)   set_gro_max "${2:?dev}" "${3:-$GRO_MAX}" ;;	# no size: the settled one
defer) set_defer "${2:?dev}" "${3:?napi_defer_hard_irqs/gro_flush_timeout}" ;;
srvq)  set_srv_qdisc "${2:?dev}" "${3:-$SRV_QDISC}" ;;	# no qdisc: the settled one
show)  show "${2:-rest}" ;;
*)     sed -n '2,36p' "$0"; exit 2 ;;
esac
