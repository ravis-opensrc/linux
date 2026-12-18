/* SPDX-License-Identifier: GPL-2.0 */
/*
 * DAMON Perf Sample Producer Unit Tests
 */

#ifdef CONFIG_DAMON_PERF_SOURCE_KUNIT_TEST

#ifndef _DAMON_PERF_PRODUCER_TEST_H
#define _DAMON_PERF_PRODUCER_TEST_H

#include <kunit/test.h>

static void damon_perf_producer_test_validate_cfg(struct kunit *test)
{
	struct damon_perf_producer_cfg cfg = {
		.sample_period = DAMON_PERF_PRODUCER_MIN_SAMPLE_PERIOD,
	};

	KUNIT_EXPECT_EQ(test, damon_perf_producer_validate_cfg(&cfg), 0);

	/* Period rails: minimum and the reserved top bit. */
	cfg.sample_period = DAMON_PERF_PRODUCER_MIN_SAMPLE_PERIOD - 1;
	KUNIT_EXPECT_EQ(test, damon_perf_producer_validate_cfg(&cfg),
			-EINVAL);
	cfg.sample_period = (1ULL << 63) | 1000;
	KUNIT_EXPECT_EQ(test, damon_perf_producer_validate_cfg(&cfg),
			-EINVAL);
	cfg.sample_period = (1ULL << 63) - 1;
	KUNIT_EXPECT_EQ(test, damon_perf_producer_validate_cfg(&cfg), 0);

	/* Boolean and precise_ip rails. */
	cfg.freq = 2;
	KUNIT_EXPECT_EQ(test, damon_perf_producer_validate_cfg(&cfg),
			-EINVAL);
	cfg.freq = 0;
	cfg.precise_ip = 4;
	KUNIT_EXPECT_EQ(test, damon_perf_producer_validate_cfg(&cfg),
			-EINVAL);
	cfg.precise_ip = 3;
	cfg.exclude_kernel = 2;
	KUNIT_EXPECT_EQ(test, damon_perf_producer_validate_cfg(&cfg),
			-EINVAL);
	cfg.exclude_kernel = 1;
	cfg.exclude_hv = 2;
	KUNIT_EXPECT_EQ(test, damon_perf_producer_validate_cfg(&cfg),
			-EINVAL);
	cfg.exclude_hv = 1;
	cfg.single_instance = 2;
	KUNIT_EXPECT_EQ(test, damon_perf_producer_validate_cfg(&cfg),
			-EINVAL);
	cfg.single_instance = 1;
	KUNIT_EXPECT_EQ(test, damon_perf_producer_validate_cfg(&cfg), 0);

	/* Frequency mode ignores the period, bounds the frequency. */
	cfg.freq = 1;
	cfg.sample_period = 0;
	cfg.sample_freq = 0;
	KUNIT_EXPECT_EQ(test, damon_perf_producer_validate_cfg(&cfg),
			-EINVAL);
	cfg.sample_freq = sysctl_perf_event_sample_rate;
	KUNIT_EXPECT_EQ(test, damon_perf_producer_validate_cfg(&cfg), 0);
	cfg.sample_freq = sysctl_perf_event_sample_rate + 1;
	KUNIT_EXPECT_EQ(test, damon_perf_producer_validate_cfg(&cfg),
			-EINVAL);
}

static void damon_perf_producer_test_init_attr(struct kunit *test)
{
	struct damon_perf_producer_cfg cfg = {
		.type = PERF_TYPE_SOFTWARE,
		.config = PERF_COUNT_SW_PAGE_FAULTS_MIN,
		.sample_period = 1009,
		.precise_ip = 2,
		.exclude_kernel = 1,
	};
	struct perf_event_attr attr;

	damon_perf_producer_init_attr(&attr, &cfg);
	KUNIT_EXPECT_EQ(test, attr.size, (u32)sizeof(attr));
	KUNIT_EXPECT_EQ(test, attr.type, (u32)PERF_TYPE_SOFTWARE);
	KUNIT_EXPECT_EQ(test, attr.sample_period, 1009ULL);
	KUNIT_EXPECT_EQ(test, attr.sample_type,
			(u64)PERF_SAMPLE_PHYS_ADDR);
	KUNIT_EXPECT_EQ(test, (unsigned int)attr.precise_ip, 2U);
	KUNIT_EXPECT_EQ(test, (unsigned int)attr.exclude_kernel, 1U);
	KUNIT_EXPECT_EQ(test, (unsigned int)attr.disabled, 1U);
	KUNIT_EXPECT_EQ(test, (unsigned int)attr.watermark, 0U);
	/* Zero wakeup_events arms as one sample per wakeup. */
	KUNIT_EXPECT_EQ(test, attr.wakeup_events, 1U);

	cfg.freq = 1;
	cfg.sample_freq = 100;
	cfg.wakeup_events = 7;
	damon_perf_producer_init_attr(&attr, &cfg);
	KUNIT_EXPECT_EQ(test, (unsigned int)attr.freq, 1U);
	KUNIT_EXPECT_EQ(test, attr.sample_freq, 100ULL);
	KUNIT_EXPECT_EQ(test, attr.wakeup_events, 7U);
}

static void damon_perf_producer_test_helpers(struct kunit *test)
{
	struct perf_sample_data data = {};

	/* Only the per-CPU skip errors are skipped. */
	KUNIT_EXPECT_TRUE(test, damon_perf_producer_skip_err(-ENOENT));
	KUNIT_EXPECT_TRUE(test, damon_perf_producer_skip_err(-ENODEV));
	KUNIT_EXPECT_TRUE(test, damon_perf_producer_skip_err(-EINVAL));
	KUNIT_EXPECT_TRUE(test,
			damon_perf_producer_skip_err(-EOPNOTSUPP));
	KUNIT_EXPECT_FALSE(test, damon_perf_producer_skip_err(-EPERM));
	KUNIT_EXPECT_FALSE(test, damon_perf_producer_skip_err(-EACCES));
	KUNIT_EXPECT_FALSE(test, damon_perf_producer_skip_err(-ENOMEM));
	KUNIT_EXPECT_FALSE(test, damon_perf_producer_skip_err(-EBUSY));

	/* Samples need a usable physical address. */
	data.phys_addr = PAGE_SIZE;
	KUNIT_EXPECT_EQ(test, damon_perf_producer_sample_addr(&data),
			0ULL);
	data.sample_flags = PERF_SAMPLE_PHYS_ADDR;
	KUNIT_EXPECT_EQ(test, damon_perf_producer_sample_addr(&data),
			(u64)PAGE_SIZE);
	data.phys_addr = 0;
	KUNIT_EXPECT_EQ(test, damon_perf_producer_sample_addr(&data),
			0ULL);
	data.phys_addr = U64_MAX - PAGE_SIZE + 1;
	KUNIT_EXPECT_EQ(test, damon_perf_producer_sample_addr(&data),
			0ULL);
	data.phys_addr = U64_MAX - PAGE_SIZE;
	KUNIT_EXPECT_EQ(test, damon_perf_producer_sample_addr(&data),
			U64_MAX - PAGE_SIZE);
}

static struct kunit_case damon_perf_producer_test_cases[] = {
	KUNIT_CASE(damon_perf_producer_test_validate_cfg),
	KUNIT_CASE(damon_perf_producer_test_init_attr),
	KUNIT_CASE(damon_perf_producer_test_helpers),
	{},
};

static struct kunit_suite damon_perf_producer_test_suite = {
	.name = "damon-perf-producer",
	.test_cases = damon_perf_producer_test_cases,
};

kunit_test_suite(damon_perf_producer_test_suite);

#endif /* _DAMON_PERF_PRODUCER_TEST_H */

#endif /* CONFIG_DAMON_PERF_SOURCE_KUNIT_TEST */
