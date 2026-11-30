// SPDX-License-Identifier: GPL-2.0
/*
 * ntstore.c: FLAMEGRAPH round 212.  What a locked instruction right
 * after a 4 KiB copy into lines the CPU does not hold costs, with the
 * copy done by rep movsb (the kernel's memcpy on this CPU) and with
 * non-temporal AVX-512 stores.  One thread, pinned, on an idle client.
 *
 *   ntstore <cpu> [iterations]
 *
 * Each iteration copies 4 KiB from a block the CPU holds to a block of
 * a 1 GiB region taken in random order (cold), times the copy's issue
 * (rdtsc after an lfence) and then the lock xadd that follows it, and
 * reports the median and mean of each in ns.  Then the same copy with
 * spin(n) of work that takes no lock between the copy and the lock, to
 * see how much of the stall each amount of work hides (7: the work's
 * own time; 8: the copy, the work, then the lock).
 */
#define _GNU_SOURCE
#include <immintrin.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <x86intrin.h>

#define BLK	4096UL
#define REGION	(1UL << 30)
#define NBLK	(REGION / BLK)

static double tsc_ns;
static double work_mean;
static volatile long lockword;

static inline uint64_t tsc(void)
{
	_mm_lfence();
	uint64_t t = __rdtsc();
	_mm_lfence();
	return t;
}

static inline void copy_movsb(void *d, const void *s, size_t n)
{
	asm volatile("rep movsb" : "+D"(d), "+S"(s), "+c"(n) : : "memory");
}

static inline void copy_nt(void *d, const void *s, size_t n)
{
	for (size_t i = 0; i < n; i += 64)
		_mm512_stream_si512((__m512i *)((char *)d + i),
				    _mm512_load_si512((const char *)s + i));
}

/* The 4x8 movnti loop of the kernel's __memcpy_flushcache() on x86-64 */
static inline void copy_movnti(void *d, const void *s, size_t n)
{
	for (size_t i = 0; i < n; i += 32)
		asm volatile("movq    (%0), %%r8\n"
			     "movq   8(%0), %%r9\n"
			     "movq  16(%0), %%r10\n"
			     "movq  24(%0), %%r11\n"
			     "movnti  %%r8,   (%1)\n"
			     "movnti  %%r9,  8(%1)\n"
			     "movnti %%r10, 16(%1)\n"
			     "movnti %%r11, 24(%1)\n"
			     :: "r" ((const char *)s + i), "r" ((char *)d + i)
			     : "memory", "r8", "r9", "r10", "r11");
}

static inline void locked(void)
{
	__atomic_fetch_add(&lockword, 1, __ATOMIC_SEQ_CST);
}

static void spin(int n)
{
	for (volatile int i = 0; i < n; i++)
		;
}

static int cmp(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;

	return x < y ? -1 : x > y;
}

static void report(const char *name, uint64_t *c, uint64_t *l, long n)
{
	double sc = 0, sl = 0;

	for (long i = 0; i < n; i++) {
		sc += c[i];
		sl += l[i];
	}
	qsort(c, n, sizeof(*c), cmp);
	qsort(l, n, sizeof(*l), cmp);
	printf("%-34s copy median %6.1f mean %6.1f ns | work mean %6.1f ns | locked op median %6.1f mean %6.1f ns | sum of means %6.1f ns\n",
	       name, c[n / 2] * tsc_ns, sc / n * tsc_ns, work_mean,
	       l[n / 2] * tsc_ns, sl / n * tsc_ns,
	       (sc + sl) / n * tsc_ns + work_mean);
}

int main(int argc, char **argv)
{
	int cpu = argc > 1 ? atoi(argv[1]) : 10;
	long n = argc > 2 ? atol(argv[2]) : 200000;
	cpu_set_t set;
	char *region, *src, *hot;
	uint32_t *order;
	uint64_t *c, *l;
	struct timespec a, b;
	uint64_t t0, t1;

	CPU_ZERO(&set);
	CPU_SET(cpu, &set);
	if (sched_setaffinity(0, sizeof(set), &set))
		return perror("sched_setaffinity"), 1;

	clock_gettime(CLOCK_MONOTONIC, &a);
	t0 = __rdtsc();
	do
		clock_gettime(CLOCK_MONOTONIC, &b);
	while ((b.tv_sec - a.tv_sec) * 1e9 + (b.tv_nsec - a.tv_nsec) < 2e8);
	t1 = __rdtsc();
	tsc_ns = ((b.tv_sec - a.tv_sec) * 1e9 + (b.tv_nsec - a.tv_nsec)) / (t1 - t0);

	region = mmap(NULL, REGION, PROT_READ | PROT_WRITE,
		      MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);
	if (region == MAP_FAILED)
		return perror("mmap"), 1;
	madvise(region, REGION, MADV_HUGEPAGE);
	memset(region, 1, REGION);
	src = aligned_alloc(64, BLK);
	hot = aligned_alloc(64, BLK);
	memset(src, 2, BLK);
	memset(hot, 3, BLK);
	order = malloc(NBLK * sizeof(*order));
	for (uint32_t i = 0; i < NBLK; i++)
		order[i] = i;
	srand(212);
	for (uint32_t i = NBLK - 1; i > 0; i--) {
		uint32_t j = rand() % (i + 1), t = order[i];

		order[i] = order[j];
		order[j] = t;
	}
	c = malloc(n * sizeof(*c));
	l = malloc(n * sizeof(*l));
	printf("cpu %d, %ld iterations, tsc %.3f GHz, region %lu MiB\n",
	       cpu, n, 1 / tsc_ns, REGION >> 20);

#define RUN(name, dst, COPY, BETWEEN)					\
	do {								\
		double w_ = 0;						\
		for (long i = 0; i < n; i++) {				\
			char *d = (dst);				\
			uint64_t x0 = tsc();				\
			COPY;						\
			uint64_t x1 = tsc();				\
			BETWEEN;					\
			uint64_t x2 = tsc();				\
			locked();					\
			uint64_t x3 = tsc();				\
			c[i] = x1 - x0;					\
			l[i] = x3 - x2;					\
			w_ += x2 - x1;					\
		}							\
		work_mean = w_ / n * tsc_ns;				\
		report(name, c, l, n);					\
	} while (0)

	RUN("1 movsb, cold, then lock", region + order[i % NBLK] * BLK,
	    copy_movsb(d, src, BLK), );
	RUN("2 movsb, held, then lock", hot, copy_movsb(d, src, BLK), );
	RUN("3 movsb, cold, ~1 us work, lock", region + order[i % NBLK] * BLK,
	    copy_movsb(d, src, BLK), spin(400));
	RUN("4 nt avx512, cold, then lock", region + order[i % NBLK] * BLK,
	    copy_nt(d, src, BLK), );
	RUN("5 nt avx512, cold, sfence, lock", region + order[i % NBLK] * BLK,
	    copy_nt(d, src, BLK), _mm_sfence());
	RUN("6 lock alone", region, (void)d, );
	RUN("9 movnti 4x8 (kernel's), cold, lock", region + order[i % NBLK] * BLK,
	    copy_movnti(d, src, BLK), );
	RUN("10 movnti 4x8, cold, sfence, lock", region + order[i % NBLK] * BLK,
	    copy_movnti(d, src, BLK), _mm_sfence());
	{
		static const int w[] = { 0, 20, 40, 80, 160, 400 };

		for (unsigned int k = 0; k < sizeof(w) / sizeof(w[0]); k++) {
			char name[40];

			snprintf(name, sizeof(name), "7 work spin(%d) alone", w[k]);
			RUN(name, region, (void)d, spin(w[k]));
			snprintf(name, sizeof(name), "8 movsb, cold, spin(%d), lock", w[k]);
			RUN(name, region + order[i % NBLK] * BLK,
			    copy_movsb(d, src, BLK), spin(w[k]));
		}
	}
	return 0;
}
