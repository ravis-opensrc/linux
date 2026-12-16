/* SPDX-License-Identifier: GPL-2.0 */
/* Internal definitions for the DAMON perf sample producer. */
#ifndef _DAMON_PERF_SOURCE_H
#define _DAMON_PERF_SOURCE_H

#include <linux/atomic.h>
#include <linux/cpumask.h>
#include <linux/damon.h>
#include <linux/perf_event.h>
#include <linux/types.h>
#include <linux/workqueue.h>

#define DPS_RING_SIZE		4096
#define DPS_DRAIN_INTERVAL_MS	20
#define DPS_MIN_SAMPLE_PERIOD	1000ULL

struct dps_ring_entry {
	phys_addr_t phys_addr;
	unsigned int cpu;
	bool is_write;
};

/*
 * Per-CPU SPSC ring: NMI overflow is the single producer and drain_work is
 * the single consumer.  head advances on produce and tail on drain.
 */
struct dps_ring {
	struct dps_ring_entry entries[DPS_RING_SIZE];
	unsigned int head;
	unsigned int tail;
	unsigned int hwm;
	unsigned long dropped;
};

struct damon_perf_backend_ops;
struct damon_perf_producer;

struct damon_aux_drain_work {
	struct work_struct work;
	struct damon_perf_producer *prod;
	struct perf_event *perf_event;
	int cpu;
	unsigned long released;
};

struct damon_perf_producer {
	u64 producer_id;
	struct perf_event **events;
	struct dps_ring **rings;
	struct delayed_work drain_work;
	bool armed;
	bool single_instance;
	int single_cpu;
	atomic_long_t submit_ok;
	atomic_long_t submit_busy;
	atomic_long_t submit_inval;
	atomic_long_t no_addr;
	atomic_long_t no_ring;
	/* AUX backend state; aux_ops == NULL for overflow-handler PMUs. */
	const struct damon_perf_backend_ops *aux_ops;
	struct damon_aux_drain_work __percpu *aux_work;
	struct delayed_work aux_poll_work;
	void *aux_priv;
	cpumask_t aux_cpumask;
};

#endif /* _DAMON_PERF_SOURCE_H */
