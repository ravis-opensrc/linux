// SPDX-License-Identifier: GPL-2.0
/*
 * DAMON virtual AUX source
 *
 * A software PMU that writes physical address records into a perf AUX buffer,
 * plus the DAMON AUX backend that parses them into DAMON_REPORT_TYPE_HW_SAMPLE
 * reports for testing on systems without AUX-capable hardware.
 */

#include <linux/damon.h>
#include <linux/debugfs.h>
#include <linux/init.h>
#include <linux/mm.h>
#include <linux/perf_event.h>
#include <linux/random.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

#include "aux_backend.h"
#include "perf_source.h"

struct damon_vaux_record {
	u64 magic;
	u64 paddr;
	u32 hit_count;
	u32 is_write;
	u64 reserved;
} __packed;

#define DAMON_VAUX_MAGIC	0x5641555852454332ULL
#define DAMON_VAUX_RECSZ	sizeof(struct damon_vaux_record)
#define DAMON_VAUX_PAGES	16
#define DAMON_VAUX_SIZE		(DAMON_VAUX_PAGES * PAGE_SIZE)
#define DAMON_VAUX_BATCH	16

static u64 damon_vaux_base;
static u64 damon_vaux_size;
static u64 damon_vaux_hot_base;
static u64 damon_vaux_hot_size;
static u32 damon_vaux_hot_pct = 90;
static u32 damon_vaux_hot_hits = 1;
static u32 damon_vaux_cold_hits = 1;
static u32 damon_vaux_period_us = 10000;
static u32 damon_vaux_batch = DAMON_VAUX_BATCH;

static atomic_long_t damon_vaux_produced;
static atomic_long_t damon_vaux_parsed;
static atomic_long_t damon_vaux_rejected;

static struct pmu damon_vaux_pmu;
static u32 damon_vaux_pmu_type;

struct damon_vaux_cpu {
	struct delayed_work produce;
	struct perf_event *event;
	int cpu;
	bool running;
	bool started;
	unsigned long aux_tail;
	void *buf;
};

static DEFINE_PER_CPU(struct damon_vaux_cpu, damon_vaux_cpus);

static u64 damon_vaux_pick_paddr(u32 *hit_count)
{
	u64 base = READ_ONCE(damon_vaux_base);
	u64 size = READ_ONCE(damon_vaux_size);
	u64 hot_base = READ_ONCE(damon_vaux_hot_base);
	u64 hot_size = READ_ONCE(damon_vaux_hot_size);
	u32 hot_pct = READ_ONCE(damon_vaux_hot_pct);
	u64 off, span;

	if (hot_size && (get_random_u32() % 100) < hot_pct) {
		*hit_count = READ_ONCE(damon_vaux_hot_hits) ? : 1;
		span = hot_size >> PAGE_SHIFT;
		if (!span)
			return hot_base & PAGE_MASK;
		off = get_random_u32() % span;
		return (hot_base & PAGE_MASK) + (off << PAGE_SHIFT);
	}

	*hit_count = READ_ONCE(damon_vaux_cold_hits) ? : 1;
	span = size >> PAGE_SHIFT;
	if (!span)
		return base & PAGE_MASK;
	off = get_random_u32() % span;
	return (base & PAGE_MASK) + (off << PAGE_SHIFT);
}

static void damon_vaux_produce_records(struct perf_event *event,
				       unsigned int nr)
{
	struct perf_output_handle handle;
	struct damon_vaux_record rec;
	unsigned long off;
	unsigned int i;
	void **pages;

	if (!READ_ONCE(damon_vaux_size) && !READ_ONCE(damon_vaux_hot_size))
		return;

	pages = perf_aux_output_begin(&handle, event);
	if (!pages)
		return;

	for (i = 0; i < nr; i++) {
		u32 hits = 1;

		if (handle.size < DAMON_VAUX_RECSZ * (i + 1))
			break;

		rec.magic = DAMON_VAUX_MAGIC;
		rec.paddr = damon_vaux_pick_paddr(&hits);
		rec.hit_count = hits;
		rec.is_write = get_random_u32() & 1;
		rec.reserved = 0;

		off = (handle.head + i * DAMON_VAUX_RECSZ) % DAMON_VAUX_SIZE;
		memcpy(pages[off >> PAGE_SHIFT] + offset_in_page(off), &rec,
		       DAMON_VAUX_RECSZ);
	}

	if (i < nr)
		perf_aux_output_flag(&handle, PERF_AUX_FLAG_TRUNCATED);

	perf_aux_output_end(&handle, i * DAMON_VAUX_RECSZ);
	atomic_long_add(i, &damon_vaux_produced);
}

static void damon_vaux_produce_fn(struct work_struct *work)
{
	struct damon_vaux_cpu *vc =
		container_of(to_delayed_work(work), struct damon_vaux_cpu,
			     produce);
	unsigned long delay;

	if (!READ_ONCE(vc->running) || !vc->event)
		return;

	if (READ_ONCE(vc->started)) {
		u32 batch = clamp_t(u32, READ_ONCE(damon_vaux_batch), 1,
				    DAMON_VAUX_SIZE / DAMON_VAUX_RECSZ);

		damon_vaux_produce_records(vc->event, batch);
	}

	if (!READ_ONCE(vc->running))
		return;

	delay = usecs_to_jiffies(READ_ONCE(damon_vaux_period_us));
	queue_delayed_work_on(vc->cpu, system_percpu_wq, &vc->produce,
			      delay ? : 1);
}

static int damon_vaux_event_init(struct perf_event *event)
{
	if (event->attr.type != damon_vaux_pmu_type)
		return -ENOENT;
	return 0;
}

static void damon_vaux_event_read(struct perf_event *event)
{
}

static void damon_vaux_event_start(struct perf_event *event, int mode)
{
	WRITE_ONCE(per_cpu_ptr(&damon_vaux_cpus, event->cpu)->started, true);
}

static void damon_vaux_event_stop(struct perf_event *event, int mode)
{
	WRITE_ONCE(per_cpu_ptr(&damon_vaux_cpus, event->cpu)->started, false);
}

static int damon_vaux_event_add(struct perf_event *event, int mode)
{
	if (mode & PERF_EF_START)
		damon_vaux_event_start(event, mode);
	return 0;
}

static void damon_vaux_event_del(struct perf_event *event, int mode)
{
	damon_vaux_event_stop(event, mode);
}

static void *damon_vaux_setup_aux(struct perf_event *event, void **pages,
				  int nr_pages, bool overwrite)
{
	return pages;
}

static void damon_vaux_free_aux(void *priv)
{
}

static bool damon_vaux_match_pmu(struct perf_event *perf_event)
{
	return perf_event->pmu == &damon_vaux_pmu;
}

static int damon_vaux_backend_init(struct damon_perf_producer *prod,
				   int cpu, struct perf_event *perf_event)
{
	struct damon_vaux_cpu *vc = per_cpu_ptr(&damon_vaux_cpus, cpu);
	unsigned long delay;
	int err;

	if (vc->event)
		return -EBUSY;

	err = perf_event_setup_aux(perf_event, DAMON_VAUX_PAGES, 0);
	if (err)
		return err;

	vc->buf = kzalloc(DAMON_VAUX_RECSZ, GFP_KERNEL);
	if (!vc->buf) {
		perf_event_release_aux(perf_event);
		return -ENOMEM;
	}
	vc->aux_tail = 0;
	vc->event = perf_event;
	vc->cpu = cpu;
	WRITE_ONCE(vc->running, true);

	delay = usecs_to_jiffies(READ_ONCE(damon_vaux_period_us));
	queue_delayed_work_on(cpu, system_percpu_wq, &vc->produce,
			      delay ? : 1);

	cpumask_set_cpu(cpu, &prod->aux_cpumask);
	return 0;
}

static void damon_vaux_backend_cleanup(struct damon_perf_producer *prod,
				       int cpu)
{
	struct damon_vaux_cpu *vc = per_cpu_ptr(&damon_vaux_cpus, cpu);

	cpumask_clear_cpu(cpu, &prod->aux_cpumask);
	WRITE_ONCE(vc->running, false);
	cancel_delayed_work_sync(&vc->produce);

	if (vc->event) {
		perf_event_release_aux(vc->event);
		vc->event = NULL;
	}
	kfree(vc->buf);
	vc->buf = NULL;
}

static unsigned long damon_vaux_backend_drain(struct damon_perf_producer *prod,
					      int cpu)
{
	const size_t rsz = DAMON_VAUX_RECSZ;
	struct damon_vaux_cpu *vc = per_cpu_ptr(&damon_vaux_cpus, cpu);
	struct damon_vaux_record *rec = vc->buf;
	struct perf_event *perf_event = vc->event;
	unsigned long head, old_tail, tail;
	unsigned int drained = 0;
	long ret;

	if (!rec || !perf_event)
		return 0;

	head = perf_event_aux_head(perf_event);
	old_tail = vc->aux_tail;
	tail = old_tail;

	while (tail + rsz <= head) {
		unsigned long start;
		struct damon_report report;
		int rc;

		ret = perf_event_aux_copy(perf_event, tail, tail + rsz, rec);
		if (ret < 0) {
			pr_warn_ratelimited("damon_vaux: cpu %d aux copy failed: %ld\n",
					    cpu, ret);
			break;
		}

		if (rec->magic != DAMON_VAUX_MAGIC ||
		    rec->paddr > ULONG_MAX - PAGE_SIZE) {
			tail += rsz;
			continue;
		}

		start = rec->paddr & PAGE_MASK;
		report = (struct damon_report){
			.type = DAMON_REPORT_TYPE_HW_SAMPLE,
			.addr_range = {
				.start = start,
				.end = start + PAGE_SIZE,
			},
			.size = PAGE_SIZE,
			.producer_id = prod->producer_id,
			.cpu = cpu,
			.is_write = !!rec->is_write,
		};

		rc = damon_submit_report(&report);
		if (rc == -EBUSY) {
			atomic_long_inc(&prod->submit_busy);
			atomic_long_inc(&damon_vaux_rejected);
			break;
		}
		if (rc)
			atomic_long_inc(&prod->submit_inval);
		else
			atomic_long_inc(&prod->submit_ok);

		tail += rsz;
		drained++;
	}

	if (tail != old_tail) {
		vc->aux_tail = tail;
		perf_event_aux_tail_set(perf_event, tail);
	}
	atomic_long_add(drained, &damon_vaux_parsed);
	return tail - old_tail;
}

static const struct damon_perf_backend_ops damon_vaux_ops = {
	.name = "vaux",
	.flags = DAMON_PERF_BACKEND_AUX,
	.match_pmu = damon_vaux_match_pmu,
	.init = damon_vaux_backend_init,
	.cleanup = damon_vaux_backend_cleanup,
	.drain = damon_vaux_backend_drain,
};

static int damon_vaux_counter_get(void *data, u64 *val)
{
	*val = atomic_long_read((atomic_long_t *)data);
	return 0;
}
DEFINE_DEBUGFS_ATTRIBUTE(damon_vaux_counter_fops, damon_vaux_counter_get,
			 NULL, "%llu\n");

static void __init damon_vaux_debugfs_init(void)
{
	struct dentry *d = debugfs_create_dir("damon_vaux", NULL);

	debugfs_create_u64("base", 0644, d, &damon_vaux_base);
	debugfs_create_u64("size", 0644, d, &damon_vaux_size);
	debugfs_create_u64("hot_base", 0644, d, &damon_vaux_hot_base);
	debugfs_create_u64("hot_size", 0644, d, &damon_vaux_hot_size);
	debugfs_create_u32("hot_pct", 0644, d, &damon_vaux_hot_pct);
	debugfs_create_u32("hot_hits", 0644, d, &damon_vaux_hot_hits);
	debugfs_create_u32("cold_hits", 0644, d, &damon_vaux_cold_hits);
	debugfs_create_u32("period_us", 0644, d, &damon_vaux_period_us);
	debugfs_create_u32("batch", 0644, d, &damon_vaux_batch);
	debugfs_create_u32("pmu_type", 0444, d, &damon_vaux_pmu_type);

	debugfs_create_file("produced", 0444, d, &damon_vaux_produced,
			    &damon_vaux_counter_fops);
	debugfs_create_file("parsed", 0444, d, &damon_vaux_parsed,
			    &damon_vaux_counter_fops);
	debugfs_create_file("rejected", 0444, d, &damon_vaux_rejected,
			    &damon_vaux_counter_fops);
}

static int __init damon_vaux_init(void)
{
	int cpu, ret;

	for_each_possible_cpu(cpu)
		INIT_DELAYED_WORK(&per_cpu_ptr(&damon_vaux_cpus, cpu)->produce,
				  damon_vaux_produce_fn);

	memset(&damon_vaux_pmu, 0, sizeof(damon_vaux_pmu));
	damon_vaux_pmu.event_init = damon_vaux_event_init;
	damon_vaux_pmu.add = damon_vaux_event_add;
	damon_vaux_pmu.del = damon_vaux_event_del;
	damon_vaux_pmu.start = damon_vaux_event_start;
	damon_vaux_pmu.stop = damon_vaux_event_stop;
	damon_vaux_pmu.read = damon_vaux_event_read;
	damon_vaux_pmu.setup_aux = damon_vaux_setup_aux;
	damon_vaux_pmu.free_aux = damon_vaux_free_aux;
	damon_vaux_pmu.capabilities = PERF_PMU_CAP_ITRACE;
	damon_vaux_pmu.task_ctx_nr = perf_sw_context;

	ret = perf_pmu_register(&damon_vaux_pmu, "damon_vaux", -1);
	if (ret)
		return ret;
	damon_vaux_pmu_type = damon_vaux_pmu.type;

	ret = damon_perf_aux_register_backend(&damon_vaux_ops);
	if (ret) {
		perf_pmu_unregister(&damon_vaux_pmu);
		return ret;
	}

	damon_vaux_debugfs_init();
	pr_info("damon_vaux: pmu type %u\n", damon_vaux_pmu_type);
	return 0;
}
device_initcall(damon_vaux_init);
