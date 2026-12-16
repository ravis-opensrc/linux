/* SPDX-License-Identifier: GPL-2.0 */
/*
 * DAMON perf AUX backend interface
 *
 * An AUX backend consumes a PMU's trace buffer instead of an overflow
 * handler: the PMU writes records into the AUX ring, and producer-owned
 * drain work parses them into DAMON hardware access reports.
 */
#ifndef _DAMON_AUX_BACKEND_H
#define _DAMON_AUX_BACKEND_H

#include <linux/bits.h>
#include <linux/errno.h>
#include <linux/perf_event.h>
#include <linux/types.h>

struct damon_perf_producer;

/**
 * struct damon_perf_backend_ops - PMU-specific AUX backend operations
 * @name: Human-readable backend name.
 * @flags: Bitmask of DAMON_PERF_BACKEND_* flags.
 * @match_pmu: Return true when this backend claims @perf_event.
 * @init: Allocate per-producer, per-CPU AUX resources.
 * @cleanup: Release resources initialized for one CPU.
 * @drain: Parse pending AUX data into DAMON reports; return bytes released.
 */
struct damon_perf_backend_ops {
	const char *name;
	u32 flags;
	bool (*match_pmu)(struct perf_event *perf_event);
	int (*init)(struct damon_perf_producer *prod, int cpu,
		    struct perf_event *perf_event);
	void (*cleanup)(struct damon_perf_producer *prod, int cpu);
	unsigned long (*drain)(struct damon_perf_producer *prod, int cpu);
};

#define DAMON_PERF_BACKEND_AUX BIT(0)

#ifdef CONFIG_DAMON_PERF_AUX
int damon_perf_aux_register_backend(const struct damon_perf_backend_ops *ops);
const struct damon_perf_backend_ops *
damon_perf_aux_find_backend(struct perf_event *perf_event);
int damon_perf_aux_select(struct damon_perf_producer *prod,
			  struct perf_event *perf_event);
void damon_perf_aux_start_drain(struct damon_perf_producer *prod);
void damon_perf_aux_stop_drain(struct damon_perf_producer *prod);
void damon_perf_aux_free(struct damon_perf_producer *prod);
#else
static inline int
damon_perf_aux_register_backend(const struct damon_perf_backend_ops *ops)
{
	return -EOPNOTSUPP;
}

static inline const struct damon_perf_backend_ops *
damon_perf_aux_find_backend(struct perf_event *perf_event)
{
	return NULL;
}

static inline int damon_perf_aux_select(struct damon_perf_producer *prod,
					struct perf_event *perf_event)
{
	return 0;
}

static inline void damon_perf_aux_start_drain(struct damon_perf_producer *prod)
{
}

static inline void damon_perf_aux_stop_drain(struct damon_perf_producer *prod)
{
}

static inline void damon_perf_aux_free(struct damon_perf_producer *prod)
{
}
#endif

#endif /* _DAMON_AUX_BACKEND_H */
