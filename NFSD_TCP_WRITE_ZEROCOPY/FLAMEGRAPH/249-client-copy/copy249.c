/*
 * copy249 <cpu> <src MiB> <dst MiB> <seconds>: on the client, pinned to
 * <cpu> with its buffers first touched there, copies 256 KiB at a time
 * with rep movsb (the kernel's memcpy on this CPU, FSRM), walking a
 * source pool of <src MiB> and a destination pool of <dst MiB>, and
 * prints ns a 256 KiB copy and GB/s.  A pool far larger than the L3
 * (60 MiB a socket) is read from DRAM; one of 16 MiB, larger than the
 * L2 (2 MiB) but within the L3, is read from the L3 once the first walk
 * has put it there.  FLAMEGRAPH round 249 sets the READ pass's memcpy
 * a READ against these.
 */
#define _GNU_SOURCE
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>

#define CHUNK (256UL << 10)

static void copy(void *d, const void *s, size_t n)
{
	asm volatile("rep movsb" : "+D"(d), "+S"(s), "+c"(n) : : "memory");
}

static double now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

int main(int argc, char **argv)
{
	size_t sn, dn, si = 0, di = 0;
	unsigned long n = 0;
	double t0, t, secs;
	cpu_set_t set;
	char *s, *d;

	if (argc != 5)
		return 2;
	CPU_ZERO(&set);
	CPU_SET(atoi(argv[1]), &set);
	if (sched_setaffinity(0, sizeof(set), &set))
		return 1;
	sn = (size_t)atol(argv[2]) << 20;
	dn = (size_t)atol(argv[3]) << 20;
	secs = atof(argv[4]);
	s = mmap(NULL, sn, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	d = mmap(NULL, dn, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (s == MAP_FAILED || d == MAP_FAILED)
		return 1;
	madvise(s, sn, MADV_NOHUGEPAGE);
	madvise(d, dn, MADV_NOHUGEPAGE);
	memset(s, 1, sn);
	memset(d, 2, dn);
	/* one walk of each pool before timing */
	for (size_t i = 0; i < (sn > dn ? sn : dn) / CHUNK; i++) {
		copy(d + di, s + si, CHUNK);
		si = (si + CHUNK) % sn;
		di = (di + CHUNK) % dn;
	}
	t0 = now();
	do {
		for (int k = 0; k < 64; k++, n++) {
			copy(d + di, s + si, CHUNK);
			si = (si + CHUNK) % sn;
			di = (di + CHUNK) % dn;
		}
		t = now();
	} while (t - t0 < secs);
	printf("%.0f %.2f\n", (t - t0) * 1e9 / n, n * (double)CHUNK / (t - t0) / 1e9);
	return 0;
}
