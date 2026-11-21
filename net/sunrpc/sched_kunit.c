// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit test for the rpciod workqueue's CPU binding.
 *
 * rpciod is unbound by default (rpciod_per_cpu=N): a per-CPU rpciod runs
 * every work item on the one CPU that queued it, so a worker's cpus_allowed
 * holds exactly one CPU.  An unbound worker is allowed on every CPU of the
 * workqueue's cpumask.
 *
 * The case asserts the default, so it fails when rpciod_per_cpu=Y is set.
 * It assumes rpciod's own sysfs cpumask and affinity_strict (rpciod is
 * WQ_SYSFS) are at their defaults.  A probe on system_dfl_wq, a plain
 * unbound workqueue, measures what an unbound worker may use here
 * (isolcpus, workqueue.unbound_cpus, the global workqueue cpumask, a
 * single CPU) and the case skips if that is fewer than two CPUs.
 */

#include <kunit/test.h>
#include <kunit/visibility.h>

#include <linux/module.h>
#include <linux/sched.h>
#include <linux/sunrpc/sched.h>
#include <linux/workqueue.h>

struct rpciod_probe {
	struct work_struct work;
	int nr_cpus_allowed;
};

static void rpciod_probe_fn(struct work_struct *work)
{
	struct rpciod_probe *probe = container_of(work, struct rpciod_probe, work);

	probe->nr_cpus_allowed = current->nr_cpus_allowed;
}

/* Run one work item on @wq and return its worker's nr_cpus_allowed. */
static int rpciod_probe_run(struct kunit *test, struct workqueue_struct *wq)
{
	struct rpciod_probe probe = { .nr_cpus_allowed = 0 };

	INIT_WORK_ONSTACK(&probe.work, rpciod_probe_fn);
	KUNIT_ASSERT_TRUE(test, queue_work(wq, &probe.work));
	flush_work(&probe.work);
	destroy_work_on_stack(&probe.work);
	return probe.nr_cpus_allowed;
}

static void rpciod_work_is_not_pinned_to_one_cpu(struct kunit *test)
{
	if (rpciod_probe_run(test, system_dfl_wq) < 2)
		kunit_skip(test, "unbound workers are allowed on fewer than two CPUs");

	KUNIT_EXPECT_GT(test, rpciod_probe_run(test, rpciod_workqueue), 1);
}

static struct kunit_case rpciod_test_cases[] = {
	KUNIT_CASE(rpciod_work_is_not_pinned_to_one_cpu),
	{}
};

static struct kunit_suite rpciod_test_suite = {
	.name = "sunrpc_rpciod",
	.test_cases = rpciod_test_cases,
};

kunit_test_suite(rpciod_test_suite);

MODULE_DESCRIPTION("KUnit test for the SUNRPC rpciod workqueue CPU binding");
MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");
MODULE_LICENSE("GPL");
