// SPDX-License-Identifier: GPL-2.0
/* Collect physical memory access samples from perf for DAMON. */
#define pr_fmt(fmt) "damon-perf-producer: " fmt

#include <linux/atomic.h>
#include <linux/cpu.h>
#include <linux/cpumask.h>
#include <linux/cred.h>
#include <linux/damon.h>
#include <linux/err.h>
#include <linux/kernel.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/percpu.h>
#include <linux/perf_event.h>
#include <linux/rcupdate.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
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

static void damon_perf_producer_perf_overflow(
		struct perf_event *event,
		struct perf_sample_data *data, struct pt_regs *regs)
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
		atomic64_inc(&p->no_addr);
		return;
	}

	r = p->rings[smp_processor_id()];
	if (!r)
		return;
	if (atomic_cmpxchg_acquire(&r->writer, 0, 1)) {
		atomic64_inc(&r->dropped);
		return;
	}
	head = r->head;
	next = (head + 1) % DAMON_PERF_PRODUCER_RING_SIZE;
	/* Pairs with the smp_store_release(&r->tail) in the drain path. */
	tail = smp_load_acquire(&r->tail);
	if (next == tail) {
		atomic64_inc(&r->dropped);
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
	damon_perf_producer_drain_one_cpu(struct damon_perf_producer *p,
			int cpu)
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
			atomic64_inc(&p->submit_ok);
		else if (rc == -EBUSY)
			atomic64_inc(&p->submit_busy);
		else
			atomic64_inc(&p->submit_inval);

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

	/*
	 * Events can migrate (single-instance or redirected),
	 * so allocate a ring for every possible CPU.
	 */
	for_each_possible_cpu(cpu) {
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
		goto out_free_gens;
	for_each_possible_cpu(cpu) {
		struct perf_event *e = p->events[cpu];

		if (!e)
			continue;
		WRITE_ONCE(p->events[cpu], NULL);
		perf_event_release_kernel(e);
	}
	kfree(p->events);
	p->events = NULL;
out_free_gens:
	kfree(p->event_gens);
	p->event_gens = NULL;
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

static void damon_perf_producer_init_attr(
		struct perf_event_attr *attr,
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

/*
 * Armed producers, for CPU hotplug handling.  Callbacks run under
 * the hotplug write lock; perf creation and release can take the
 * read side through static keys.  Record the desired CPU set in
 * callbacks and reconcile it in work outside hotplug locks.
 * Reconciliation holds damon_perf_producers_lock; callbacks never
 * take it.
 *
 * Perf detaches a per-CPU event when its CPU goes offline and
 * does not reinstall it when the CPU returns, so a non-null slot
 * is not proof of attachment after an offline/online cycle that
 * the desired mask coalesces.  The offline callback therefore
 * also bumps a per-CPU generation; an event records the
 * generation it was opened in, and reconciliation replaces a
 * wanted event from an older generation.
 */
static LIST_HEAD(damon_perf_producers);
static DEFINE_MUTEX(damon_perf_producers_lock);
static DEFINE_MUTEX(damon_perf_producer_cpuhp_lock);
static bool damon_perf_producer_cpuhp_registered;
static cpumask_t damon_perf_producer_desired_cpus;
static cpumask_t damon_perf_producer_reconcile_cpus;
static DEFINE_SPINLOCK(damon_perf_producer_desired_lock);
static DEFINE_PER_CPU(unsigned int, damon_perf_producer_cpu_gen);

static void damon_perf_producer_reconcile_work_fn(struct work_struct *work);
static DECLARE_WORK(damon_perf_producer_reconcile_work,
		damon_perf_producer_reconcile_work_fn);

static bool damon_perf_producer_cpu_desired(int cpu, unsigned int *gen)
{
	bool desired;

	spin_lock(&damon_perf_producer_desired_lock);
	desired = cpumask_test_cpu(cpu, &damon_perf_producer_desired_cpus);
	*gen = per_cpu(damon_perf_producer_cpu_gen, cpu);
	spin_unlock(&damon_perf_producer_desired_lock);
	return desired;
}

static unsigned int damon_perf_producer_cpu_generation(int cpu)
{
	unsigned int gen;

	spin_lock(&damon_perf_producer_desired_lock);
	gen = per_cpu(damon_perf_producer_cpu_gen, cpu);
	spin_unlock(&damon_perf_producer_desired_lock);
	return gen;
}

/*
 * Open one disabled event for @cpu.  Scoped or redirected
 * events are rejected in per-CPU mode.  A CPU that hotplug no
 * longer wants is skipped: opening it now could create an
 * event perf is about to detach, in the current generation.
 */
static int damon_perf_producer_open_one(struct damon_perf_producer *p,
					int cpu)
{
	struct perf_event *event;
	unsigned int gen;

	if (!damon_perf_producer_cpu_desired(cpu, &gen))
		return -ENODEV;
	event = perf_event_create_kernel_phys_counter(
			&p->attr, cpu,
			damon_perf_producer_perf_overflow, p);
	if (IS_ERR(event))
		return PTR_ERR(event);
	if (!p->single_instance &&
		(READ_ONCE(event->cpu) != cpu ||
		(event->event_caps & PERF_EV_CAP_READ_SCOPE))) {
		perf_event_release_kernel(event);
		return -EOPNOTSUPP;
	}
	p->event_gens[cpu] = gen;
	WRITE_ONCE(p->events[cpu], event);
	return 0;
}

static bool damon_perf_producer_skip_err(int err)
{
	return err == -ENOENT || err == -ENODEV || err == -EINVAL ||
		err == -EOPNOTSUPP;
}

static int damon_perf_producer_open_events(struct damon_perf_producer *p)
{
	int cpu, count = 0, err = -ENODEV;
	bool invalid = false, unsupported = false;

	/*
	 * Open on CPUs online at scan time.  Hotplug
	 * reconciliation after list insertion catches CPUs that
	 * change state meanwhile.
	 */
	for_each_possible_cpu(cpu) {
		if (!cpu_online(cpu))
			continue;
		err = damon_perf_producer_open_one(p, cpu);
		if (err) {
			if (err == -EINVAL)
				invalid = true;
			else if (err == -EOPNOTSUPP)
				unsupported = true;
			else if (!damon_perf_producer_skip_err(err))
				return err;
			continue;
		}
		count++;
		if (p->single_instance)
			break;
	}
	if (count)
		return count;
	if (invalid)
		return -EINVAL;
	if (unsupported)
		return -EOPNOTSUPP;
	return err;
}

static void damon_perf_producer_reconcile_one(struct damon_perf_producer *p,
		const cpumask_t *desired)
{
	int cpu;

	if (p->single_instance)
		return;
	for_each_possible_cpu(cpu) {
		struct perf_event *event = READ_ONCE(p->events[cpu]);
		bool want = cpumask_test_cpu(cpu, desired);

		/*
		 * A wanted event from before the CPU's last offline
		 * transition was detached by perf and will not be
		 * reinstalled; replace it instead of keeping a
		 * pointer that enable would only mark inactive.
		 */
		if (want && event &&
		    p->event_gens[cpu] !=
		    damon_perf_producer_cpu_generation(cpu)) {
			WRITE_ONCE(p->events[cpu], NULL);
			perf_event_release_kernel(event);
			event = NULL;
		}
		if (want && !event) {
			const struct cred *old_cred;
			unsigned int gen;
			int err;

			/* Reopen under the arming writer's credentials. */
			old_cred = override_creds(p->cred);
			err = damon_perf_producer_open_one(p, cpu);
			revert_creds(old_cred);
			if (err) {
				if (!damon_perf_producer_skip_err(err))
					pr_warn_ratelimited("producer %llu: cpu %d open failed %d\n",
						(unsigned long long)p->producer_id,
						cpu, err);
				continue;
			}
			perf_event_enable(p->events[cpu]);
			/*
			 * A transition that landed while opening may
			 * have detached the new event again; run once
			 * more so the generation check above replaces
			 * it instead of leaving silent coverage loss.
			 */
			if (!damon_perf_producer_cpu_desired(cpu, &gen) ||
			    gen != p->event_gens[cpu])
				schedule_work(&damon_perf_producer_reconcile_work);
		} else if (!want && event) {
			WRITE_ONCE(p->events[cpu], NULL);
			perf_event_release_kernel(event);
		}
	}
}

static void damon_perf_producer_reconcile_work_fn(struct work_struct *work)
{
	struct damon_perf_producer *p;

	spin_lock(&damon_perf_producer_desired_lock);
	cpumask_copy(&damon_perf_producer_reconcile_cpus,
			&damon_perf_producer_desired_cpus);
	spin_unlock(&damon_perf_producer_desired_lock);

	mutex_lock(&damon_perf_producers_lock);
	list_for_each_entry(p, &damon_perf_producers, list)
		damon_perf_producer_reconcile_one(p,
				&damon_perf_producer_reconcile_cpus);
	mutex_unlock(&damon_perf_producers_lock);
}


static int damon_perf_producer_cpu_online(unsigned int cpu)
{
	spin_lock(&damon_perf_producer_desired_lock);
	cpumask_set_cpu(cpu, &damon_perf_producer_desired_cpus);
	spin_unlock(&damon_perf_producer_desired_lock);
	schedule_work(&damon_perf_producer_reconcile_work);
	return 0;
}

static int damon_perf_producer_cpu_offline(unsigned int cpu)
{
	spin_lock(&damon_perf_producer_desired_lock);
	cpumask_clear_cpu(cpu, &damon_perf_producer_desired_cpus);
	per_cpu(damon_perf_producer_cpu_gen, cpu)++;
	spin_unlock(&damon_perf_producer_desired_lock);
	schedule_work(&damon_perf_producer_reconcile_work);
	return 0;
}

static int damon_perf_producer_register_cpuhp(void)
{
	int err = 0;

	/*
	 * Registration invokes the online callback for online CPUs,
	 * recording them in the desired set.
	 */
	mutex_lock(&damon_perf_producer_cpuhp_lock);
	if (!damon_perf_producer_cpuhp_registered) {
		err = cpuhp_setup_state(CPUHP_AP_ONLINE_DYN,
					"mm/damon:perf-producer:online",
					damon_perf_producer_cpu_online,
					damon_perf_producer_cpu_offline);
		if (err > 0)
			err = 0;
		if (!err)
			damon_perf_producer_cpuhp_registered = true;
	}
	mutex_unlock(&damon_perf_producer_cpuhp_lock);
	return err;
}

int damon_perf_producer_arm(struct damon_perf_producer **prod,
			const struct damon_perf_producer_cfg *cfg,
			u64 producer_id)
{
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
	p->cred = get_current_cred();
	p->single_instance = !!cfg->single_instance;
	damon_perf_producer_init_attr(&p->attr, cfg);
	INIT_DELAYED_WORK(&p->drain_work, damon_perf_producer_drain_work_fn);

	p->events = kcalloc(nr_cpu_ids, sizeof(*p->events), GFP_KERNEL);
	if (!p->events) {
		err = -ENOMEM;
		goto err_free_p;
	}
	p->event_gens = kcalloc(nr_cpu_ids, sizeof(*p->event_gens),
				GFP_KERNEL);
	if (!p->event_gens) {
		err = -ENOMEM;
		goto err_release;
	}

	err = damon_perf_producer_alloc_rings(p);
	if (err)
		goto err_release;
	err = damon_perf_producer_register_cpuhp();
	if (err)
		goto err_release;
	/*
	 * Open outside CPU hotplug locks: perf creation can take
	 * the hotplug read lock through static keys.  Reconciliation
	 * after list insertion catches CPUs that changed state
	 * while opening.
	 */
	armed = damon_perf_producer_open_events(p);
	if (armed < 0) {
		err = armed;
		goto err_release;
	}
	WRITE_ONCE(p->armed, true);
	for_each_possible_cpu(cpu) {
		if (p->events[cpu])
			perf_event_enable(p->events[cpu]);
	}
	mutex_lock(&damon_perf_producers_lock);
	list_add(&p->list, &damon_perf_producers);
	mutex_unlock(&damon_perf_producers_lock);
	schedule_work(&damon_perf_producer_reconcile_work);
	schedule_delayed_work(&p->drain_work,
			msecs_to_jiffies(DAMON_PERF_PRODUCER_DRAIN_INTERVAL_MS));

	*prod = p;
	pr_debug("producer %llu armed on %d CPUs (type=%u config=0x%llx)\n",
		(unsigned long long)producer_id, armed, cfg->type,
		(unsigned long long)cfg->config);
	return 0;

err_release:
	damon_perf_producer_release_events(p);
	/* Quiesce in-flight overflow handlers before freeing. */
	synchronize_rcu();
	damon_perf_producer_free_rings(p);
err_free_p:
	put_cred(p->cred);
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
	/*
	 * List removal under lock excludes reconciliation, which
	 * holds the lock while creating and releasing events.
	 * Stats serialize explicit disarm via damon_sysfs_lock;
	 * release disarm cannot race stats (kobject/kernfs lifetime).
	 */
	mutex_lock(&damon_perf_producers_lock);
	list_del(&p->list);
	mutex_unlock(&damon_perf_producers_lock);
	damon_perf_producer_release_events(p);
	/*
	 * Release removes events from their contexts, but an
	 * overflow handler may already be running (software
	 * events under rcu_read_lock(), hardware in NMI).
	 * Wait a grace period before draining/freeing rings.
	 */
	synchronize_rcu();
	/* Stop drain work before the final drain and freeing. */
	disable_delayed_work_sync(&p->drain_work);
	if (p->rings) {
		for_each_possible_cpu(cpu)
			damon_perf_producer_drain_one_cpu(p, cpu);
		damon_perf_producer_free_rings(p);
	}
	put_cred(p->cred);
	kfree(p);
}

int damon_perf_producer_get_stats(struct damon_perf_producer *prod,
		struct damon_perf_producer_stats *stats)
{
	int cpu;

	memset(stats, 0, sizeof(*stats));
	if (!prod)
		return 0;
	/*
	 * Trylock against hotplug reconciliation so damon_sysfs_lock
	 * holders never block behind it.  Caller keeps @prod alive.
	 */
	if (!mutex_trylock(&damon_perf_producers_lock))
		return -EBUSY;
	stats->submit_ok = atomic64_read(&prod->submit_ok);
	stats->submit_busy = atomic64_read(&prod->submit_busy);
	stats->submit_inval = atomic64_read(&prod->submit_inval);
	stats->no_addr = atomic64_read(&prod->no_addr);
	if (prod->events) {
		for_each_possible_cpu(cpu) {
			struct perf_event *e = READ_ONCE(prod->events[cpu]);

			/*
			 * A detached event can be inactive after a
			 * hotplug cycle or a failed single-instance
			 * migration; count only attached events.
			 */
			if (e && READ_ONCE(e->state) >= PERF_EVENT_STATE_INACTIVE &&
			    (READ_ONCE(e->attach_state) & PERF_ATTACH_CONTEXT))
				stats->cpus_armed++;
		}
	}
	if (!prod->rings)
		goto out_unlock;
	for_each_possible_cpu(cpu) {
		struct damon_perf_producer_ring *r = prod->rings[cpu];
		unsigned int hwm;

		if (!r)
			continue;
		hwm = READ_ONCE(r->hwm);
		stats->ring_dropped += atomic64_read(&r->dropped);
		if (hwm > stats->ring_hwm_max)
			stats->ring_hwm_max = hwm;
	}
out_unlock:
	mutex_unlock(&damon_perf_producers_lock);
	return 0;
}

#include "tests/perf-producer-kunit.h"
