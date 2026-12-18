// SPDX-License-Identifier: GPL-2.0
/* Collect physical memory access samples from perf for DAMON. */
#define pr_fmt(fmt) "damon-perf-producer: " fmt

#include <linux/atomic.h>
#include <linux/cpu.h>
#include <linux/cpumask.h>
#include <linux/damon.h>
#include <linux/err.h>
#include <linux/kernel.h>
#include <linux/percpu.h>
#include <linux/perf_event.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/types.h>
#include <linux/workqueue.h>

#include "perf_producer.h"

static u64 damon_perf_producer_sample_addr(const struct perf_sample_data *data)
{
	if (!(data->sample_flags & PERF_SAMPLE_PHYS_ADDR) ||
	    data->phys_addr > U64_MAX - PAGE_SIZE)
		return 0;
	return data->phys_addr;
}

static void damon_perf_producer_perf_overflow(struct perf_event *event,
			      struct perf_sample_data *data,
			      struct pt_regs *regs)
{
	struct damon_perf_producer *p = event->overflow_handler_context;
	struct damon_perf_producer_ring *r;
	u64 phys;
	unsigned int head, next, tail, used;

	if (!p || !p->rings)
		return;

	/*
	 * Populate derived sample fields such as PERF_SAMPLE_PHYS_ADDR (for
	 * PMUs like Intel PEBS that provide linear addresses).
	 */
	perf_prepare_sample(data, event, regs);

	phys = damon_perf_producer_sample_addr(data);
	if (!phys) {
		atomic_long_inc(&p->no_addr);
		return;
	}

	r = p->rings[smp_processor_id()];
	if (!r) {
		atomic_long_inc(&p->no_ring);
		return;
	}
	if (atomic_cmpxchg_acquire(&r->writer, 0, 1)) {
		atomic_long_inc(&r->dropped);
		return;
	}
	head = r->head;
	next = (head + 1) % DAMON_PERF_PRODUCER_RING_SIZE;
	/* Pairs with the smp_store_release(&r->tail) in the drain path. */
	tail = smp_load_acquire(&r->tail);
	if (next == tail) {
		atomic_long_inc(&r->dropped);
		goto out;
	}
	r->phys_addrs[head] = phys;
	/* Pairs with the smp_load_acquire(&r->head) in the drain path. */
	smp_store_release(&r->head, next);

	used = (next - tail) % DAMON_PERF_PRODUCER_RING_SIZE;
	if (used > r->hwm)
		WRITE_ONCE(r->hwm, used);
out:
	atomic_set_release(&r->writer, 0);
}

static unsigned long
	damon_perf_producer_drain_one_cpu(struct damon_perf_producer *p, int cpu)
{
	struct damon_perf_producer_ring *r = p->rings[cpu];
	unsigned int head, tail;
	unsigned long drained = 0;

	if (!r)
		return 0;

	/* Pairs with the smp_store_release(&r->head) in the overflow path. */
	head = smp_load_acquire(&r->head);
	tail = r->tail;

	while (tail != head) {
		u64 start = round_down(r->phys_addrs[tail], PAGE_SIZE);
		struct damon_report report = {
			.type = DAMON_REPORT_TYPE_HW_SAMPLE,
			.producer_id = p->producer_id,
			.addr_range = {
				.start = start,
				.end = start + PAGE_SIZE,
			},
		};
		int rc = damon_submit_report(&report);

		if (rc == 0)
			atomic_long_inc(&p->submit_ok);
		else if (rc == -EBUSY)
			atomic_long_inc(&p->submit_busy);
		else
			atomic_long_inc(&p->submit_inval);

		tail = (tail + 1) % DAMON_PERF_PRODUCER_RING_SIZE;
		drained++;
		if (!(drained % DAMON_PERF_PRODUCER_DRAIN_BATCH)) {
			/* Pairs with the producer's acquire load of tail. */
			smp_store_release(&r->tail, tail);
			cond_resched();
		}
	}
	/* Pairs with the smp_load_acquire(&r->tail) in the overflow path. */
	smp_store_release(&r->tail, tail);
	return drained;
}

static void damon_perf_producer_drain_work_fn(struct work_struct *work)
{
	struct damon_perf_producer *p =
		container_of(to_delayed_work(work),
			     struct damon_perf_producer, drain_work);
	int cpu;

	for_each_possible_cpu(cpu)
		damon_perf_producer_drain_one_cpu(p, cpu);

	if (READ_ONCE(p->armed))
		schedule_delayed_work(&p->drain_work,
				      msecs_to_jiffies(DAMON_PERF_PRODUCER_DRAIN_INTERVAL_MS));
}

static void damon_perf_producer_free_rings(struct damon_perf_producer *p)
{
	int cpu;

	if (!p->rings)
		return;
	for_each_possible_cpu(cpu)
		kvfree(p->rings[cpu]);
	kfree(p->rings);
	p->rings = NULL;
}

static int damon_perf_producer_alloc_rings(struct damon_perf_producer *p)
{
	int cpu;

	p->rings = kcalloc(nr_cpu_ids, sizeof(*p->rings), GFP_KERNEL);
	if (!p->rings)
		return -ENOMEM;

	/* A single-instance event can migrate after arming. */
	for_each_possible_cpu(cpu) {
		if (!p->single_instance && !p->events[cpu])
			continue;
		p->rings[cpu] = kvzalloc_node(sizeof(*p->rings[cpu]),
					      GFP_KERNEL, cpu_to_node(cpu));
		if (!p->rings[cpu]) {
			damon_perf_producer_free_rings(p);
			return -ENOMEM;
		}
	}
	return 0;
}

static void damon_perf_producer_release_events(struct damon_perf_producer *p)
{
	int cpu;

	if (!p->events)
		return;
	for_each_possible_cpu(cpu) {
		struct perf_event *e = p->events[cpu];

		if (!e)
			continue;
		perf_event_release_kernel(e);
		p->events[cpu] = NULL;
	}
	kfree(p->events);
	p->events = NULL;
}

static int
damon_perf_producer_validate_cfg(const struct damon_perf_producer_cfg *cfg)
{
	if (cfg->freq > 1 ||
	    cfg->precise_ip > 3 || cfg->exclude_kernel > 1 ||
	    cfg->exclude_hv > 1 || cfg->single_instance > 1)
		return -EINVAL;
	if (cfg->freq) {
		if (!cfg->sample_freq ||
		    cfg->sample_freq > sysctl_perf_event_sample_rate)
			return -EINVAL;
	} else {
		if (cfg->sample_period < DAMON_PERF_PRODUCER_MIN_SAMPLE_PERIOD ||
		    (cfg->sample_period & (1ULL << 63)))
			return -EINVAL;
	}
	return 0;
}

static void damon_perf_producer_init_attr(struct perf_event_attr *attr,
			  const struct damon_perf_producer_cfg *cfg)
{
	memset(attr, 0, sizeof(*attr));
	attr->size = sizeof(*attr);
	attr->type = cfg->type;
	attr->config = cfg->config;
	attr->config1 = cfg->config1;
	attr->config2 = cfg->config2;
	if (cfg->freq) {
		attr->freq = 1;
		attr->sample_freq = cfg->sample_freq;
	} else {
		attr->sample_period = cfg->sample_period;
	}
	attr->sample_type = PERF_SAMPLE_PHYS_ADDR;
	attr->precise_ip = cfg->precise_ip;
	/*
	 * Ensure wakeup_events >= 1 with watermark = 0 so Intel PEBS does not
	 * enable PERF_X86_EVENT_LARGE_PEBS and bypass the overflow handler
	 * via direct perf_event_output().
	 */
	attr->watermark = 0;
	attr->wakeup_events = cfg->wakeup_events ? : 1;
	attr->exclude_kernel = cfg->exclude_kernel;
	attr->exclude_hv = cfg->exclude_hv;
	attr->disabled = 1;
}

static int damon_perf_producer_open_events(struct damon_perf_producer *p,
			   struct perf_event_attr *attr)
{
	cpumask_var_t candidates;
	int cpu, count = 0, err = -ENODEV;
	bool invalid = false;

	if (!alloc_cpumask_var(&candidates, GFP_KERNEL))
		return -ENOMEM;

	cpus_read_lock();
	cpumask_copy(candidates, cpu_online_mask);
	cpus_read_unlock();

	for_each_cpu(cpu, candidates) {
		struct perf_event *event;

		event = perf_event_create_kernel_phys_counter(attr, cpu,
							      damon_perf_producer_perf_overflow, p);
		if (IS_ERR(event)) {
			err = PTR_ERR(event);
			if (err == -ENOENT || err == -ENODEV)
				continue;
			if (err == -EINVAL) {
				invalid = true;
				continue;
			}
			goto out;
		}
		if (!p->single_instance &&
		    (READ_ONCE(event->cpu) != cpu ||
		     (event->event_caps & PERF_EV_CAP_READ_SCOPE))) {
			perf_event_release_kernel(event);
			err = -EOPNOTSUPP;
			goto out;
		}
		p->events[cpu] = event;
		count++;
		if (p->single_instance)
			break;
	}
	if (count)
		err = count;
	else if (invalid)
		err = -EINVAL;
out:
	free_cpumask_var(candidates);
	return err;
}

int damon_perf_producer_arm(struct damon_perf_producer **prod,
			    const struct damon_perf_producer_cfg *cfg,
			    u64 producer_id)
{
	struct perf_event_attr attr;
	struct damon_perf_producer *p;
	int cpu, armed, err;

	if (*prod)
		return -EBUSY;

	err = damon_perf_producer_validate_cfg(cfg);
	if (err)
		return err;

	p = kzalloc_obj(*p, GFP_KERNEL);
	if (!p)
		return -ENOMEM;

	p->producer_id = producer_id;
	p->single_instance = !!cfg->single_instance;
	INIT_DELAYED_WORK(&p->drain_work, damon_perf_producer_drain_work_fn);

	p->events = kcalloc(nr_cpu_ids, sizeof(*p->events), GFP_KERNEL);
	if (!p->events) {
		err = -ENOMEM;
		goto err_free_p;
	}

	damon_perf_producer_init_attr(&attr, cfg);

	armed = damon_perf_producer_open_events(p, &attr);
	if (armed < 0) {
		err = armed;
		goto err_release;
	}
	err = damon_perf_producer_alloc_rings(p);
	if (err)
		goto err_release;
	WRITE_ONCE(p->armed, true);
	for_each_possible_cpu(cpu) {
		if (p->events[cpu])
			perf_event_enable(p->events[cpu]);
	}
	schedule_delayed_work(&p->drain_work,
			      msecs_to_jiffies(DAMON_PERF_PRODUCER_DRAIN_INTERVAL_MS));

	*prod = p;
	pr_debug("producer %llu armed on %d CPUs (type=%u config=0x%llx)\n",
		 producer_id, armed, cfg->type, cfg->config);
	return 0;

err_release:
	damon_perf_producer_release_events(p);
err_free_p:
	kfree(p);
	return err;
}

void damon_perf_producer_disarm(struct damon_perf_producer **prod)
{
	struct damon_perf_producer *p = *prod;
	int cpu;

	if (!p)
		return;
	*prod = NULL;
	WRITE_ONCE(p->armed, false);
	damon_perf_producer_release_events(p);
	cancel_delayed_work_sync(&p->drain_work);
	if (p->rings) {
		for_each_possible_cpu(cpu)
			damon_perf_producer_drain_one_cpu(p, cpu);
		damon_perf_producer_free_rings(p);
	}
	kfree(p);
}

void damon_perf_producer_get_stats(struct damon_perf_producer *prod,
				   struct damon_perf_producer_stats *stats)
{
	int cpu;

	memset(stats, 0, sizeof(*stats));
	if (!prod)
		return;
	stats->submit_ok = atomic_long_read(&prod->submit_ok);
	stats->submit_busy = atomic_long_read(&prod->submit_busy);
	stats->submit_inval = atomic_long_read(&prod->submit_inval);
	stats->no_addr = atomic_long_read(&prod->no_addr);
	stats->no_ring = atomic_long_read(&prod->no_ring);
	if (prod->events) {
		for_each_possible_cpu(cpu) {
			struct perf_event *e = prod->events[cpu];

			if (e && READ_ONCE(e->state) >=
			    PERF_EVENT_STATE_INACTIVE)
				stats->cpus_armed++;
		}
	}
	if (!prod->rings)
		return;
	for_each_possible_cpu(cpu) {
		struct damon_perf_producer_ring *r = prod->rings[cpu];
		unsigned int hwm;

		if (!r)
			continue;
		hwm = READ_ONCE(r->hwm);
		stats->ring_dropped += atomic_long_read(&r->dropped);
		if (hwm > stats->ring_hwm_max)
			stats->ring_hwm_max = hwm;
	}
}
