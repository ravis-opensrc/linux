/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _DAMON_PERF_PRODUCER_H
#define _DAMON_PERF_PRODUCER_H

#include <linux/atomic.h>
#include <linux/cache.h>
#include <linux/cpumask.h>
#include <linux/cred.h>
#include <linux/damon.h>
#include <linux/list.h>
#include <linux/perf_event.h>
#include <linux/types.h>
#include <linux/workqueue.h>

#define DAMON_PERF_PRODUCER_RING_SIZE		4096
#define DAMON_PERF_PRODUCER_DRAIN_BATCH		256
#define DAMON_PERF_PRODUCER_DRAIN_INTERVAL_MS	20
#define DAMON_PERF_PRODUCER_MIN_SAMPLE_PERIOD	1000ULL

/*
 * Each CPU publishes entries to its own ring. Nested overflows drop the
 * new sample while its writer is busy. drain_work consumes published slots.
 */
struct damon_perf_producer_ring {
	u64 phys_addrs[DAMON_PERF_PRODUCER_RING_SIZE];
	unsigned int head;
	unsigned int hwm;
	atomic_t writer;
	atomic64_t dropped;
	unsigned int tail ____cacheline_aligned_in_smp;
};

struct damon_perf_producer {
	struct list_head list;
	u64 producer_id;
	struct perf_event_attr attr;
	const struct cred *cred;
	struct perf_event **events;
	unsigned int *event_gens;
	struct damon_perf_producer_ring **rings;
	struct delayed_work drain_work;
	bool armed;
	bool single_instance;
	atomic64_t submit_ok;
	atomic64_t submit_busy;
	atomic64_t submit_inval;
	atomic64_t no_addr;
};

#endif /* _DAMON_PERF_PRODUCER_H */
