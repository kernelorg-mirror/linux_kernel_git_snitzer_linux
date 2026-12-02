/*
 * wake246 <cpu> <usec> <seconds>: pinned to <cpu>, sleeps <usec> with
 * clock_nanosleep (timer slack 1 ns) until <seconds> have passed, then
 * prints the wakes and the wall nanoseconds a wake.  Round 246 runs it
 * on an idle nfsd CPU under perf stat, so that the cycles counted a
 * wake can be set against how long each sleep was.
 */
#define _GNU_SOURCE
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/prctl.h>
#include <time.h>

int main(int argc, char **argv)
{
	struct timespec t0, t, d;
	cpu_set_t set;
	long us, n = 0;
	double secs, el;

	if (argc != 4)
		return 2;
	CPU_ZERO(&set);
	CPU_SET(atoi(argv[1]), &set);
	if (sched_setaffinity(0, sizeof(set), &set))
		return 1;
	us = atol(argv[2]);
	secs = atof(argv[3]);
	prctl(PR_SET_TIMERSLACK, 1UL);
	d.tv_sec = us / 1000000;
	d.tv_nsec = (us % 1000000) * 1000;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	do {
		clock_nanosleep(CLOCK_MONOTONIC, 0, &d, NULL);
		n++;
		clock_gettime(CLOCK_MONOTONIC, &t);
		el = (t.tv_sec - t0.tv_sec) + (t.tv_nsec - t0.tv_nsec) / 1e9;
	} while (el < secs);
	printf("%ld %.1f\n", n, el * 1e9 / n);
	return 0;
}
