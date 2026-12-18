/* SPDX-License-Identifier: GPL-2.0 */
/*
 * DAMON sysfs Interface Unit Tests
 */

#ifdef CONFIG_DAMON_SYSFS_KUNIT_TEST

#ifndef _DAMON_SYSFS_TEST_H
#define _DAMON_SYSFS_TEST_H

#include <kunit/test.h>

static unsigned int nr_damon_targets(struct damon_ctx *ctx)
{
	struct damon_target *t;
	unsigned int nr_targets = 0;

	damon_for_each_target(t, ctx)
		nr_targets++;

	return nr_targets;
}

static int __damon_sysfs_test_get_any_pid(int min, int max)
{
	struct pid *pid;
	int i;

	for (i = min; i <= max; i++) {
		pid = find_get_pid(i);
		if (pid) {
			put_pid(pid);
			return i;
		}
	}
	return -1;
}

static void damon_sysfs_test_add_targets(struct kunit *test)
{
	struct damon_sysfs_targets *sysfs_targets;
	struct damon_sysfs_target *sysfs_target;
	struct damon_ctx *ctx;

	sysfs_targets = damon_sysfs_targets_alloc();
	if (!sysfs_targets)
		kunit_skip(test, "sysfs_targets alloc fail");
	sysfs_targets->nr = 1;
	sysfs_targets->targets_arr = kmalloc_objs(*sysfs_targets->targets_arr,
						  1);
	if (!sysfs_targets->targets_arr) {
		kfree(sysfs_targets);
		kunit_skip(test, "targets_arr alloc fail");
	}

	sysfs_target = damon_sysfs_target_alloc();
	if (!sysfs_target) {
		kfree(sysfs_targets->targets_arr);
		kfree(sysfs_targets);
		kunit_skip(test, "sysfs_target alloc fail");
	}
	sysfs_target->pid = __damon_sysfs_test_get_any_pid(12, 100);
	sysfs_target->regions = damon_sysfs_regions_alloc();
	if (!sysfs_target->regions) {
		kfree(sysfs_targets->targets_arr);
		kfree(sysfs_targets);
		kfree(sysfs_target);
		kunit_skip(test, "sysfs_regions alloc fail");
	}

	sysfs_targets->targets_arr[0] = sysfs_target;

	ctx = damon_new_ctx();
	if (!ctx) {
		kfree(sysfs_targets->targets_arr);
		kfree(sysfs_targets);
		kfree(sysfs_target->regions);
		kfree(sysfs_target);
		kunit_skip(test, "ctx alloc fail");
	}

	if (damon_select_ops(ctx, DAMON_OPS_VADDR)) {
		damon_destroy_ctx(ctx);
		kfree(sysfs_targets->targets_arr);
		kfree(sysfs_targets);
		kfree(sysfs_target->regions);
		kfree(sysfs_target);
		kunit_skip(test, "vaddr ops not registered");
	}

	damon_sysfs_add_targets(ctx, sysfs_targets);
	KUNIT_EXPECT_EQ(test, 1u, nr_damon_targets(ctx));

	sysfs_target->pid = __damon_sysfs_test_get_any_pid(
			sysfs_target->pid + 1, 200);
	damon_sysfs_add_targets(ctx, sysfs_targets);
	KUNIT_EXPECT_EQ(test, 2u, nr_damon_targets(ctx));

	damon_destroy_ctx(ctx);
	kfree(sysfs_targets->targets_arr);
	kfree(sysfs_targets);
	kfree(sysfs_target->regions);
	kfree(sysfs_target);
}


static void damon_sysfs_test_perf_event_names(struct kunit *test)
{
	struct damon_sysfs_perf_event pe = {};
	const char * const *names;
	size_t count;

	names = perf_event_names(&pe,
			offsetof(struct damon_perf_producer_cfg, type),
			&count);
	KUNIT_EXPECT_EQ(test, count, ARRAY_SIZE(perf_type_names));
	KUNIT_EXPECT_STREQ(test, names[PERF_TYPE_SOFTWARE], "software");
	pe.cfg.type = PERF_TYPE_SOFTWARE;
	names = perf_event_names(&pe,
			offsetof(struct damon_perf_producer_cfg, config),
			&count);
	KUNIT_EXPECT_STREQ(test, names[PERF_COUNT_SW_PAGE_FAULTS_MIN],
			"minor-faults");
	pe.cfg.type = PERF_TYPE_RAW;
	names = perf_event_names(&pe,
			offsetof(struct damon_perf_producer_cfg, config),
			&count);
	KUNIT_EXPECT_EQ(test, count, 0UL);
	KUNIT_EXPECT_NULL(test, names);
}

static ssize_t damon_sysfs_test_perf_store(
		struct damon_sysfs_perf_event *pe, int idx,
		const char *buf)
{
	struct kobj_attribute *attr =
		&damon_sysfs_perf_event_attrs[idx].attr;

	return perf_event_attr_store(&pe->kobj, attr, buf,
			strlen(buf));
}

static ssize_t damon_sysfs_test_perf_show(
		struct damon_sysfs_perf_event *pe, int idx, char *buf)
{
	struct kobj_attribute *attr =
		&damon_sysfs_perf_event_attrs[idx].attr;

	return perf_event_attr_show(&pe->kobj, attr, buf);
}

/* Indices into damon_sysfs_perf_event_attrs[]. */
#define DAMON_SYSFS_TEST_PERF_TYPE	0
#define DAMON_SYSFS_TEST_PERF_CONFIG	1
#define DAMON_SYSFS_TEST_PERF_PERIOD	4
#define DAMON_SYSFS_TEST_PERF_FREQ	5
#define DAMON_SYSFS_TEST_PERF_NR_ATTRS	12

static void damon_sysfs_test_perf_event_staging(struct kunit *test)
{
	struct damon_sysfs_producer producer = {};
	struct damon_sysfs_perf_event pe = { .producer = &producer };
	/* sysfs_emit() requires a page-aligned buffer. */
	char *buf = (char *)__get_free_page(GFP_KERNEL);

	if (!buf)
		kunit_skip(test, "buf alloc fail");

	/* Defaults and numeric round trips. */
	KUNIT_EXPECT_GT(test, damon_sysfs_test_perf_show(
			&pe, DAMON_SYSFS_TEST_PERF_TYPE, buf), 0);
	KUNIT_EXPECT_STREQ(test, buf, "hardware\n");
	KUNIT_EXPECT_EQ(test, damon_sysfs_test_perf_store(
			&pe, DAMON_SYSFS_TEST_PERF_PERIOD, "1009\n"),
			(ssize_t)5);
	KUNIT_EXPECT_EQ(test, pe.cfg.sample_period, 1009ULL);
	KUNIT_EXPECT_GT(test, damon_sysfs_test_perf_show(
			&pe, DAMON_SYSFS_TEST_PERF_PERIOD, buf), 0);
	KUNIT_EXPECT_STREQ(test, buf, "1009\n");
	KUNIT_EXPECT_EQ(test, damon_sysfs_test_perf_store(
			&pe, DAMON_SYSFS_TEST_PERF_FREQ, "1\n"),
			(ssize_t)2);
	KUNIT_EXPECT_EQ(test, pe.cfg.freq, 1U);

	/* Every remaining staging attribute round-trips. */
	{
		static const struct {
			int idx;
			const char *input;
			const char *output;
		} attrs[] = {
			{ 2, "11\n", "11\n" },	/* config1 */
			{ 3, "22\n", "22\n" },	/* config2 */
			{ 6, "100\n", "100\n" },	/* sample_freq */
			{ 7, "2\n", "2\n" },		/* precise_ip */
			{ 8, "7\n", "7\n" },		/* wakeup_events */
			{ 9, "1\n", "1\n" },		/* exclude_kernel */
			{ 10, "1\n", "1\n" },	/* exclude_hv */
			{ 11, "1\n", "1\n" },	/* single_instance */
		};
		int i;

		KUNIT_EXPECT_EQ(test,
				ARRAY_SIZE(damon_sysfs_perf_event_attrs),
				(size_t)DAMON_SYSFS_TEST_PERF_NR_ATTRS);
		for (i = 0; i < ARRAY_SIZE(attrs); i++) {
			KUNIT_EXPECT_EQ(test,
				damon_sysfs_test_perf_store(
					&pe, attrs[i].idx, attrs[i].input),
				(ssize_t)strlen(attrs[i].input));
			KUNIT_EXPECT_GT(test,
				damon_sysfs_test_perf_show(
					&pe, attrs[i].idx, buf), 0);
			KUNIT_EXPECT_STREQ(test, buf, attrs[i].output);
		}
		KUNIT_EXPECT_EQ(test, pe.cfg.config1, 11ULL);
		KUNIT_EXPECT_EQ(test, pe.cfg.config2, 22ULL);
		KUNIT_EXPECT_EQ(test, pe.cfg.sample_freq, 100ULL);
		KUNIT_EXPECT_EQ(test, pe.cfg.precise_ip, 2U);
		KUNIT_EXPECT_EQ(test, pe.cfg.wakeup_events, 7U);
		KUNIT_EXPECT_EQ(test, pe.cfg.exclude_kernel, 1U);
		KUNIT_EXPECT_EQ(test, pe.cfg.exclude_hv, 1U);
		KUNIT_EXPECT_EQ(test, pe.cfg.single_instance, 1U);
	}

	/* Name-to-value parsing and readback. */
	KUNIT_EXPECT_EQ(test, damon_sysfs_test_perf_store(
			&pe, DAMON_SYSFS_TEST_PERF_TYPE, "software\n"),
			(ssize_t)9);
	KUNIT_EXPECT_EQ(test, pe.cfg.type, (u32)PERF_TYPE_SOFTWARE);
	KUNIT_EXPECT_EQ(test, damon_sysfs_test_perf_store(
			&pe, DAMON_SYSFS_TEST_PERF_CONFIG,
			"minor-faults\n"), (ssize_t)13);
	KUNIT_EXPECT_EQ(test, pe.cfg.config,
			(u64)PERF_COUNT_SW_PAGE_FAULTS_MIN);
	KUNIT_EXPECT_GT(test, damon_sysfs_test_perf_show(
			&pe, DAMON_SYSFS_TEST_PERF_CONFIG, buf), 0);
	KUNIT_EXPECT_STREQ(test, buf, "minor-faults\n");

	/* Config readback uses the type staged at read time. */
	KUNIT_EXPECT_EQ(test, damon_sysfs_test_perf_store(
			&pe, DAMON_SYSFS_TEST_PERF_TYPE, "raw\n"),
			(ssize_t)4);
	KUNIT_EXPECT_GT(test, damon_sysfs_test_perf_show(
			&pe, DAMON_SYSFS_TEST_PERF_CONFIG, buf), 0);
	KUNIT_EXPECT_STREQ(test, buf, "5\n");
	KUNIT_EXPECT_EQ(test, damon_sysfs_test_perf_store(
			&pe, DAMON_SYSFS_TEST_PERF_TYPE, "software\n"),
			(ssize_t)9);
	KUNIT_EXPECT_GT(test, damon_sysfs_test_perf_show(
			&pe, DAMON_SYSFS_TEST_PERF_CONFIG, buf), 0);
	KUNIT_EXPECT_STREQ(test, buf, "minor-faults\n");

	/* Unknown names are rejected, values unchanged. */
	KUNIT_EXPECT_EQ(test, damon_sysfs_test_perf_store(
			&pe, DAMON_SYSFS_TEST_PERF_TYPE, "bogus\n"),
			(ssize_t)-EINVAL);
	KUNIT_EXPECT_EQ(test, pe.cfg.type, (u32)PERF_TYPE_SOFTWARE);
	KUNIT_EXPECT_EQ(test, damon_sysfs_test_perf_store(
			&pe, DAMON_SYSFS_TEST_PERF_CONFIG, "bogus\n"),
			(ssize_t)-EINVAL);
	KUNIT_EXPECT_EQ(test, pe.cfg.config,
			(u64)PERF_COUNT_SW_PAGE_FAULTS_MIN);

	/* Values wider than the field are rejected. */
	KUNIT_EXPECT_EQ(test, damon_sysfs_test_perf_store(
			&pe, DAMON_SYSFS_TEST_PERF_FREQ,
			"4294967296\n"), (ssize_t)-ERANGE);
	KUNIT_EXPECT_EQ(test, pe.cfg.freq, 1U);
	KUNIT_EXPECT_EQ(test, damon_sysfs_test_perf_store(
			&pe, DAMON_SYSFS_TEST_PERF_PERIOD,
			"18446744073709551616\n"), (ssize_t)-ERANGE);
	KUNIT_EXPECT_EQ(test, pe.cfg.sample_period, 1009ULL);

	/* Config writes while enabled return -EBUSY. */
	producer.enabled = true;
	KUNIT_EXPECT_EQ(test, damon_sysfs_test_perf_store(
			&pe, DAMON_SYSFS_TEST_PERF_PERIOD, "2000\n"),
			(ssize_t)-EBUSY);
	KUNIT_EXPECT_EQ(test, pe.cfg.sample_period, 1009ULL);
	producer.enabled = false;

	/* All stats read zero while off (no perf producer). */
	{
		static ssize_t (* const shows[])(struct kobject *,
			struct kobj_attribute *, char *) = {
			submit_ok_show, submit_busy_show,
			submit_inval_show, no_addr_show,
			ring_dropped_show, ring_hwm_max_show,
			cpus_armed_show,
		};
		int i;

		for (i = 0; i < ARRAY_SIZE(shows); i++) {
			KUNIT_EXPECT_GT(test, shows[i](&pe.kobj, NULL,
							buf), 0);
			KUNIT_EXPECT_STREQ(test, buf, "0\n");
		}
	}

	/* Contended damon_sysfs_lock returns -EBUSY. */
	mutex_lock(&damon_sysfs_lock);
	KUNIT_EXPECT_EQ(test, damon_sysfs_test_perf_show(
			&pe, DAMON_SYSFS_TEST_PERF_TYPE, buf),
			(ssize_t)-EBUSY);
	KUNIT_EXPECT_EQ(test, damon_sysfs_test_perf_store(
			&pe, DAMON_SYSFS_TEST_PERF_PERIOD, "2000\n"),
			(ssize_t)-EBUSY);
	KUNIT_EXPECT_EQ(test, submit_ok_show(&pe.kobj,
			&damon_sysfs_perf_event_submit_ok, buf),
			(ssize_t)-EBUSY);
	mutex_unlock(&damon_sysfs_lock);
	KUNIT_EXPECT_EQ(test, pe.cfg.sample_period, 1009ULL);

	/* filter_producer_id round trip and rejection. */
	{
		struct damon_sysfs_filter filter = {};

		KUNIT_EXPECT_GT(test, filter_producer_id_show(
				&filter.kobj, NULL, buf), 0);
		KUNIT_EXPECT_STREQ(test, buf, "0\n");
		KUNIT_EXPECT_EQ(test, filter_producer_id_store(
				&filter.kobj, NULL, "42\n", 3),
				(ssize_t)3);
		KUNIT_EXPECT_EQ(test, filter.report_producer_id, 42ULL);
		KUNIT_EXPECT_GT(test, filter_producer_id_show(
				&filter.kobj, NULL, buf), 0);
		KUNIT_EXPECT_STREQ(test, buf, "42\n");
		KUNIT_EXPECT_LT(test, filter_producer_id_store(
				&filter.kobj, NULL, "bogus\n", 6), 0);
		KUNIT_EXPECT_EQ(test, filter.report_producer_id, 42ULL);
	}

	/* producer_id show reports the assigned ID. */
	producer.producer_id = 7;
	KUNIT_EXPECT_GT(test, producer_id_show(&producer.kobj, NULL,
			buf), 0);
	KUNIT_EXPECT_STREQ(test, buf, "7\n");

	/* submit requires an enabled user_report producer. */
	producer.enabled = false;
	producer.report_type = DAMON_REPORT_TYPE_USER_REPORT;
	KUNIT_EXPECT_EQ(test, producer_state_store(&producer.kobj,
			NULL, "submit\n", 7), (ssize_t)-EINVAL);
	producer.enabled = true;
	producer.report_type = DAMON_REPORT_TYPE_HW_SAMPLE;
	KUNIT_EXPECT_EQ(test, producer_state_store(&producer.kobj,
			NULL, "submit\n", 7), (ssize_t)-EINVAL);
	KUNIT_EXPECT_EQ(test, producer_state_store(&producer.kobj,
			NULL, "bogus\n", 6), (ssize_t)-EINVAL);
	free_page((unsigned long)buf);
}

static void damon_sysfs_test_producer_id(struct kunit *test)
{
	struct damon_sysfs_producer *p1, *p2;
	/* sysfs_emit() requires a page-aligned buffer. */
	char *buf = (char *)__get_free_page(GFP_KERNEL);
	u64 shown = 0;

	if (!buf)
		kunit_skip(test, "buf alloc fail");
	p1 = damon_sysfs_producer_alloc();
	p2 = damon_sysfs_producer_alloc();
	if (!p1 || !p2) {
		kfree(p1);
		kfree(p2);
		free_page((unsigned long)buf);
		kunit_skip(test, "producer alloc fail");
	}

	/* Sequentially allocated IDs are non-zero and increasing. */
	KUNIT_EXPECT_GT(test, p1->producer_id, 0ULL);
	KUNIT_EXPECT_GT(test, p2->producer_id, p1->producer_id);
	KUNIT_EXPECT_GT(test, producer_id_show(&p2->kobj, NULL, buf), 0);
	KUNIT_EXPECT_EQ(test, kstrtou64(buf, 0, &shown), 0);
	KUNIT_EXPECT_EQ(test, shown, p2->producer_id);

	kfree(p1);
	kfree(p2);
	free_page((unsigned long)buf);
}

static struct kunit_case damon_sysfs_test_cases[] = {
	KUNIT_CASE(damon_sysfs_test_add_targets),
	KUNIT_CASE(damon_sysfs_test_producer_id),
	KUNIT_CASE(damon_sysfs_test_perf_event_names),
	KUNIT_CASE(damon_sysfs_test_perf_event_staging),
	{},
};

static struct kunit_suite damon_sysfs_test_suite = {
	.name = "damon-sysfs",
	.test_cases = damon_sysfs_test_cases,
};
kunit_test_suite(damon_sysfs_test_suite);

#endif /* _DAMON_SYSFS_TEST_H */

#endif /* CONFIG_DAMON_SYSFS_KUNIT_TEST */
