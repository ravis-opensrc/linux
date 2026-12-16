// SPDX-License-Identifier: GPL-2.0
/*
 * DAMON perf AUX backend - producer-owned drain scheduler
 *
 * Selects a registered AUX backend for any perf producer whose PMU provides
 * setup_aux() and runs producer-owned periodic drain work on each bound CPU
 * to parse AUX records into damon_submit_report().
 */

#include <linux/cpu.h>
#include <linux/cpumask.h>
#include <linux/damon.h>
#include <linux/jiffies.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

#include "aux_backend.h"
#include "perf_source.h"

#define AUX_BACKEND_MAX 4

static const struct damon_perf_backend_ops *aux_backends[AUX_BACKEND_MAX];
static int nr_aux_backends;

int damon_perf_aux_register_backend(const struct damon_perf_backend_ops *ops)
{
	if (nr_aux_backends >= AUX_BACKEND_MAX)
		return -ENOSPC;

	aux_backends[nr_aux_backends++] = ops;
	return 0;
}
EXPORT_SYMBOL_GPL(damon_perf_aux_register_backend);

const struct damon_perf_backend_ops *
damon_perf_aux_find_backend(struct perf_event *perf_event)
{
	int i;

	for (i = 0; i < nr_aux_backends; i++) {
		if (aux_backends[i]->match_pmu &&
		    aux_backends[i]->match_pmu(perf_event))
			return aux_backends[i];
	}
	return NULL;
}
EXPORT_SYMBOL_GPL(damon_perf_aux_find_backend);

static void damon_aux_drain_work_fn(struct work_struct *work)
{
	struct damon_aux_drain_work *dw =
		container_of(work, struct damon_aux_drain_work, work);
	struct perf_event *perf_event = dw->perf_event;

	dw->released = dw->prod->aux_ops->drain(dw->prod, dw->cpu);

	/*
	 * perf_aux_output_begin()/end() disables a non-overwrite counter when
	 * the AUX buffer fills; advancing the tail does not re-enable it.
	 * Disarm cancels aux_poll_work before disabling counters, so a
	 * disabled counter seen here was stopped by a full buffer.
	 */
	if (dw->released && perf_event &&
	    READ_ONCE(perf_event->state) == PERF_EVENT_STATE_OFF)
		perf_event_enable(perf_event);
}

static void damon_aux_poll_work_fn(struct work_struct *work)
{
	struct damon_perf_producer *prod =
		container_of(to_delayed_work(work),
			     struct damon_perf_producer, aux_poll_work);
	struct damon_aux_drain_work *dw;
	int cpu;

	cpus_read_lock();
	if (READ_ONCE(prod->armed) && prod->aux_ops && prod->aux_work &&
	    (prod->aux_ops->flags & DAMON_PERF_BACKEND_AUX) &&
	    prod->aux_ops->drain) {
		for_each_cpu(cpu, &prod->aux_cpumask) {
			dw = per_cpu_ptr(prod->aux_work, cpu);
			queue_work_on(cpu, system_percpu_wq, &dw->work);
		}
		for_each_cpu(cpu, &prod->aux_cpumask) {
			dw = per_cpu_ptr(prod->aux_work, cpu);
			flush_work(&dw->work);
		}
	}
	cpus_read_unlock();

	if (READ_ONCE(prod->armed))
		schedule_delayed_work(&prod->aux_poll_work,
				      msecs_to_jiffies(DPS_DRAIN_INTERVAL_MS));
}

int damon_perf_aux_select(struct damon_perf_producer *prod,
			  struct perf_event *perf_event)
{
	const struct damon_perf_backend_ops *ops;
	struct damon_aux_drain_work *dw;
	int cpu;

	if (prod->aux_ops)
		return 0;

	if (!has_aux(perf_event))
		return 0;

	ops = damon_perf_aux_find_backend(perf_event);
	if (!ops)
		return 0;

	prod->aux_work = alloc_percpu(struct damon_aux_drain_work);
	if (!prod->aux_work)
		return -ENOMEM;

	for_each_possible_cpu(cpu) {
		dw = per_cpu_ptr(prod->aux_work, cpu);
		INIT_WORK(&dw->work, damon_aux_drain_work_fn);
		dw->prod = prod;
		dw->perf_event = NULL;
		dw->cpu = cpu;
		dw->released = 0;
	}
	INIT_DELAYED_WORK(&prod->aux_poll_work, damon_aux_poll_work_fn);
	prod->aux_ops = ops;
	return 0;
}
EXPORT_SYMBOL_GPL(damon_perf_aux_select);

void damon_perf_aux_start_drain(struct damon_perf_producer *prod)
{
	if (!prod->aux_ops || !prod->aux_work)
		return;
	schedule_delayed_work(&prod->aux_poll_work,
			      msecs_to_jiffies(DPS_DRAIN_INTERVAL_MS));
}

void damon_perf_aux_stop_drain(struct damon_perf_producer *prod)
{
	if (!prod->aux_ops || !prod->aux_work)
		return;
	cancel_delayed_work_sync(&prod->aux_poll_work);
}

void damon_perf_aux_free(struct damon_perf_producer *prod)
{
	free_percpu(prod->aux_work);
	prod->aux_work = NULL;
	prod->aux_ops = NULL;
}
EXPORT_SYMBOL_GPL(damon_perf_aux_free);
