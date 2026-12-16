// SPDX-License-Identifier: GPL-2.0
/*
 * DAMON AUX backend for memory hotness units
 *
 * Parses struct perf_hot_record entries written into a perf AUX buffer by
 * memory hotness unit PMUs (such as CXL CHMU) and submits each translated
 * hot unit via damon_submit_report(DAMON_REPORT_TYPE_HW_SAMPLE) with its
 * unit byte range and reported hit_count.
 */

#include <linux/damon.h>
#include <linux/debugfs.h>
#include <linux/init.h>
#include <linux/list.h>
#include <linux/log2.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/perf/hot_record.h>
#include <linux/perf_event.h>
#include <linux/slab.h>

#include "aux_backend.h"
#include "perf_source.h"

#define DAMON_HOT_RECSZ		sizeof(struct perf_hot_record)
#define DAMON_HOT_AUX_PAGES_MAX	1024

static u32 damon_hot_aux_pages = 16;

struct damon_hot_pmu {
	struct list_head list;
	struct pmu *pmu;
	bool (*match_event)(struct perf_event *event);
};

static LIST_HEAD(damon_hot_pmus);
static DEFINE_MUTEX(damon_hot_pmus_lock);

struct damon_hot_cpu {
	struct perf_event *event;
	unsigned long aux_tail;
	struct perf_hot_record rec;
};

struct damon_hot_probe {
	struct damon_hot_cpu __percpu *cpus;
};

static atomic_long_t damon_hot_parsed;
static atomic_long_t damon_hot_rejected;
static atomic_long_t damon_hot_untranslated;
static atomic_long_t damon_hot_malformed;
static atomic_long_t damon_hot_truncated;
static atomic_long_t damon_hot_copy_errors;

static struct damon_hot_pmu *damon_hot_find_pmu(struct pmu *pmu)
{
	struct damon_hot_pmu *hp;

	lockdep_assert_held(&damon_hot_pmus_lock);
	list_for_each_entry(hp, &damon_hot_pmus, list) {
		if (hp->pmu == pmu)
			return hp;
	}
	return NULL;
}

int damon_hot_record_register_pmu(struct pmu *pmu,
				  bool (*match_event)(struct perf_event *event))
{
	struct damon_hot_pmu *hp;
	int err = 0;

	hp = kzalloc_obj(*hp, GFP_KERNEL);
	if (!hp)
		return -ENOMEM;
	hp->pmu = pmu;
	hp->match_event = match_event;

	mutex_lock(&damon_hot_pmus_lock);
	if (damon_hot_find_pmu(pmu))
		err = -EEXIST;
	else
		list_add_tail(&hp->list, &damon_hot_pmus);
	mutex_unlock(&damon_hot_pmus_lock);
	if (err)
		kfree(hp);
	return err;
}
EXPORT_SYMBOL_GPL(damon_hot_record_register_pmu);

void damon_hot_record_unregister_pmu(struct pmu *pmu)
{
	struct damon_hot_pmu *hp;

	mutex_lock(&damon_hot_pmus_lock);
	hp = damon_hot_find_pmu(pmu);
	if (hp)
		list_del(&hp->list);
	mutex_unlock(&damon_hot_pmus_lock);
	kfree(hp);
}
EXPORT_SYMBOL_GPL(damon_hot_record_unregister_pmu);

static bool damon_hot_match_pmu(struct perf_event *perf_event)
{
	struct damon_hot_pmu *hp;
	bool matched = false;

	mutex_lock(&damon_hot_pmus_lock);
	hp = damon_hot_find_pmu(perf_event->pmu);
	if (hp)
		matched = !hp->match_event || hp->match_event(perf_event);
	mutex_unlock(&damon_hot_pmus_lock);
	return matched;
}

static int damon_hot_init(struct damon_perf_producer *prod, int cpu,
			  struct perf_event *perf_event)
{
	struct damon_hot_probe *probe = prod->aux_priv;
	u32 pages = READ_ONCE(damon_hot_aux_pages);
	struct damon_hot_cpu *hc;
	bool allocated = false;
	int err;

	if (!is_power_of_2(pages) || pages > DAMON_HOT_AUX_PAGES_MAX)
		return -EINVAL;

	if (!probe) {
		probe = kzalloc_obj(*probe, GFP_KERNEL);
		if (!probe)
			return -ENOMEM;
		probe->cpus = alloc_percpu(struct damon_hot_cpu);
		if (!probe->cpus) {
			kfree(probe);
			return -ENOMEM;
		}
		prod->aux_priv = probe;
		allocated = true;
	}

	hc = per_cpu_ptr(probe->cpus, cpu);
	if (hc->event)
		return -EBUSY;

	err = perf_event_setup_aux(perf_event, pages, 0);
	if (err) {
		if (allocated) {
			free_percpu(probe->cpus);
			kfree(probe);
			prod->aux_priv = NULL;
		}
		return err;
	}
	hc->event = perf_event;
	hc->aux_tail = 0;
	cpumask_set_cpu(cpu, &prod->aux_cpumask);
	return 0;
}

static void damon_hot_cleanup(struct damon_perf_producer *prod, int cpu)
{
	struct damon_hot_probe *probe = prod->aux_priv;
	struct damon_hot_cpu *hc;

	cpumask_clear_cpu(cpu, &prod->aux_cpumask);
	if (!probe)
		return;

	hc = per_cpu_ptr(probe->cpus, cpu);
	if (hc->event) {
		perf_event_release_aux(hc->event);
		hc->event = NULL;
	}

	if (cpumask_empty(&prod->aux_cpumask)) {
		free_percpu(probe->cpus);
		kfree(probe);
		prod->aux_priv = NULL;
	}
}

static unsigned long damon_hot_drain(struct damon_perf_producer *prod, int cpu)
{
	struct damon_hot_probe *probe = prod->aux_priv;
	struct damon_hot_cpu *hc;
	struct perf_hot_record *rec;
	struct perf_event *perf_event;
	unsigned long head, old_tail, tail;
	long ret;

	if (!probe)
		return 0;

	hc = per_cpu_ptr(probe->cpus, cpu);
	rec = &hc->rec;
	perf_event = hc->event;
	if (!perf_event)
		return 0;

	head = perf_event_aux_head(perf_event);
	old_tail = hc->aux_tail;
	tail = old_tail;

	while (tail + DAMON_HOT_RECSZ <= head) {
		unsigned long start, unit_sz, end;
		struct damon_report report;
		int rc;

		ret = perf_event_aux_copy(perf_event, tail,
					  tail + DAMON_HOT_RECSZ, rec);
		if (ret < 0) {
			atomic_long_inc(&damon_hot_copy_errors);
			pr_warn_ratelimited("damon_hot_record: cpu %d aux copy failed: %ld\n",
					    cpu, ret);
			break;
		}

		if (rec->magic != PERF_HOT_RECORD_MAGIC ||
		    rec->version != PERF_HOT_RECORD_VERSION) {
			atomic_long_inc(&damon_hot_malformed);
			goto consumed;
		}
		if (rec->flags & PERF_HOT_F_TRUNCATED)
			atomic_long_inc(&damon_hot_truncated);
		if (rec->flags & PERF_HOT_F_DEVADDR) {
			atomic_long_inc(&damon_hot_untranslated);
			goto consumed;
		}
		if (rec->addr > ULONG_MAX - PAGE_SIZE) {
			atomic_long_inc(&damon_hot_malformed);
			goto consumed;
		}

		start = rec->addr & PAGE_MASK;
		unit_sz = rec->unit_shift < BITS_PER_LONG ?
			  max_t(unsigned long, 1UL << rec->unit_shift,
				PAGE_SIZE) : PAGE_SIZE;
		end = (ULONG_MAX - start >= unit_sz) ?
		      start + unit_sz : ULONG_MAX;

		report = (struct damon_report){
			.type = DAMON_REPORT_TYPE_HW_SAMPLE,
			.addr_range = {
				.start = start,
				.end = end,
			},
			.size = unit_sz,
			.producer_id = prod->producer_id,
			.cpu = cpu,
			.is_write = (rec->flags & PERF_HOT_F_WRITES) &&
				    !(rec->flags & PERF_HOT_F_READS),
		};

		rc = damon_submit_report(&report);
		if (rc == -EBUSY) {
			atomic_long_inc(&prod->submit_busy);
			atomic_long_inc(&damon_hot_rejected);
			break;
		}
		if (rc)
			atomic_long_inc(&prod->submit_inval);
		else
			atomic_long_inc(&prod->submit_ok);
		atomic_long_inc(&damon_hot_parsed);
consumed:
		tail += DAMON_HOT_RECSZ;
	}

	if (tail != old_tail) {
		hc->aux_tail = tail;
		perf_event_aux_tail_set(perf_event, tail);
	}
	return tail - old_tail;
}

static const struct damon_perf_backend_ops damon_hot_ops = {
	.name = "hot_record",
	.flags = DAMON_PERF_BACKEND_AUX,
	.match_pmu = damon_hot_match_pmu,
	.init = damon_hot_init,
	.cleanup = damon_hot_cleanup,
	.drain = damon_hot_drain,
};

static int damon_hot_counter_get(void *data, u64 *val)
{
	*val = atomic_long_read((atomic_long_t *)data);
	return 0;
}
DEFINE_DEBUGFS_ATTRIBUTE(damon_hot_counter_fops, damon_hot_counter_get, NULL,
			 "%llu\n");

static void __init damon_hot_debugfs_init(void)
{
	struct dentry *d = debugfs_create_dir("damon_hot_record", NULL);

	debugfs_create_u32("aux_pages", 0644, d, &damon_hot_aux_pages);
	debugfs_create_file("parsed", 0444, d, &damon_hot_parsed,
			    &damon_hot_counter_fops);
	debugfs_create_file("rejected", 0444, d, &damon_hot_rejected,
			    &damon_hot_counter_fops);
	debugfs_create_file("untranslated", 0444, d, &damon_hot_untranslated,
			    &damon_hot_counter_fops);
	debugfs_create_file("malformed", 0444, d, &damon_hot_malformed,
			    &damon_hot_counter_fops);
	debugfs_create_file("truncated", 0444, d, &damon_hot_truncated,
			    &damon_hot_counter_fops);
	debugfs_create_file("copy_errors", 0444, d, &damon_hot_copy_errors,
			    &damon_hot_counter_fops);
}

static int __init damon_hot_record_init(void)
{
	int err = damon_perf_aux_register_backend(&damon_hot_ops);

	if (err)
		return err;
	damon_hot_debugfs_init();
	return 0;
}
device_initcall(damon_hot_record_init);
