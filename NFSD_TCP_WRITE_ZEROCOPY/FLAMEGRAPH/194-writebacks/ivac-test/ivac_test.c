// SPDX-License-Identifier: GPL-2.0
/*
 * ivac_test: FLAMEGRAPH round 194, whether dc ivac (arch_invalidate_pmem())
 * drops dirty lines from the system cache without writing them back, and
 * what it costs per 256 KiB.  At load, on the CPU insmod runs on, for
 * secs seconds: write 256 KiB chunks of a 256 MiB buffer in turn, and with
 * mode=1 invalidate the chunk written lag chunks before (out of the core's
 * 512 KiB L2, still in the 32 MiB system cache).  Count the memory traffic
 * around it with the mesh's counters: if mode 1's is the writes' less, the
 * lines were dropped; if it is the same, dc ivac wrote them back.  Prints
 * one line and fails the load, so nothing stays loaded.
 */
#include <linux/module.h>
#include <linux/vmalloc.h>
#include <linux/ktime.h>
#include <linux/string.h>
#include <linux/sched.h>
#include <linux/libnvdimm.h>

static int mode;
module_param(mode, int, 0444);
static int secs = 3;
module_param(secs, int, 0444);
static int lag = 8;
module_param(lag, int, 0444);
/*
 * stride=1: write one byte a 64-byte line instead of memset(), so that a
 * line is read for ownership and left dirty in L2, not written by the
 * core's write streaming around L1 and L2.
 */
static int stride;
module_param(stride, int, 0444);

#define CHUNK	(256 * 1024)
#define NCHUNK	1024

static int __init ivac_test_init(void)
{
	size_t len = (size_t)CHUNK * NCHUNK;
	u64 end, inv_ns = 0, chunks = 0, start;
	char *buf = vmalloc(len);
	int i = 0;

	if (!buf)
		return -ENOMEM;
	memset(buf, 1, len);
	start = ktime_get_ns();
	end = start + (u64)secs * NSEC_PER_SEC;
	while (ktime_get_ns() < end) {
		if (stride) {
			char *p = buf + (size_t)i * CHUNK;
			int k;

			for (k = 0; k < CHUNK; k += 64)
				WRITE_ONCE(p[k], (chunks & 0x7f) | 1);
		} else {
			memset(buf + (size_t)i * CHUNK, (chunks & 0x7f) | 1, CHUNK);
		}
		if (mode == 1) {
			int j = (i - lag + NCHUNK) % NCHUNK;
			u64 a = ktime_get_ns();

			arch_invalidate_pmem(buf + (size_t)j * CHUNK, CHUNK);
			inv_ns += ktime_get_ns() - a;
		}
		i = (i + 1) % NCHUNK;
		chunks++;
		if (!(chunks & 63))
			cond_resched();
	}
	pr_info("ivac_test: cpu %d mode %d lag %d stride %d: %llu chunks of 256 KiB in %d s, %llu MB/s written; invalidate %llu ns a chunk\n",
		raw_smp_processor_id(), mode, lag, stride, chunks, secs,
		chunks * CHUNK / 1000000 / secs, chunks ? inv_ns / chunks : 0);
	vfree(buf);
	return -EAGAIN;
}
module_init(ivac_test_init);
MODULE_DESCRIPTION("dc ivac write-back and cost test");
MODULE_LICENSE("GPL");
