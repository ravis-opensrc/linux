/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Fixed-size records a memory hotness unit writes into a perf AUX buffer.
 *
 * A hotness unit counts accesses to fixed-size units of memory over an epoch
 * and, at the end of each epoch, reports the hottest units it saw.  Device
 * side examples are a memory expander's top-K hot address table and a CXL
 * Hotness Monitoring Unit (CHMU) hotlist.  A PMU for such a unit can write
 * one record per reported unit into its AUX buffer in this format, so a
 * single consumer serves all of them.
 *
 * Records are 32 bytes, a power of two that divides PAGE_SIZE, so a record
 * never straddles a page of the AUX buffer and a consumer can address records
 * by index.  The producer writes whole records only.
 */
#ifndef _LINUX_PERF_HOT_RECORD_H
#define _LINUX_PERF_HOT_RECORD_H

#include <linux/bits.h>
#include <linux/build_bug.h>
#include <linux/errno.h>
#include <linux/types.h>

#define PERF_HOT_RECORD_MAGIC	0x4854 /* "HT" */
#define PERF_HOT_RECORD_VERSION	1

/* @addr is a device physical address, not yet translated to a host one */
#define PERF_HOT_F_DEVADDR	BIT(0)
/* @count includes reads */
#define PERF_HOT_F_READS	BIT(1)
/* @count includes writes */
#define PERF_HOT_F_WRITES	BIT(2)
/* last record of its epoch or drain batch */
#define PERF_HOT_F_EPOCH_END	BIT(3)
/* the unit reported more entries this epoch than were written */
#define PERF_HOT_F_TRUNCATED	BIT(4)
/* @count saturated at the width of the device counter */
#define PERF_HOT_F_COUNT_SAT	BIT(5)
/* @count is not meaningful, e.g. a CXL CHMU in always-on reporting mode */
#define PERF_HOT_F_NO_COUNT	BIT(6)

/**
 * struct perf_hot_record - one hot unit reported for one epoch.
 * @magic: %PERF_HOT_RECORD_MAGIC.
 * @version: %PERF_HOT_RECORD_VERSION.
 * @unit_shift: log2 of the size in bytes of the unit @count covers.
 * @flags: PERF_HOT_F_* flags.
 * @addr: first byte of the unit; host physical unless
 *        %PERF_HOT_F_DEVADDR is set.
 * @count: accesses counted for the unit in the epoch.
 * @epoch: producer epoch or drain batch sequence number; wraps.
 * @epoch_us: length of that epoch in microseconds, 0 if not known.
 */
struct perf_hot_record {
	__u16 magic;
	__u8 version;
	__u8 unit_shift;
	__u32 flags;
	__u64 addr;
	__u64 count;
	__u32 epoch;
	__u32 epoch_us;
};

static_assert(sizeof(struct perf_hot_record) == 32);

struct perf_event;
struct pmu;

/*
 * A PMU writing these records registers its struct pmu with the DAMON AUX
 * backend that parses them, before its events can be opened by DAMON, and
 * unregisters it before perf_pmu_unregister().  An optional @match_event
 * callback restricts binding to events configured to emit perf_hot_record
 * entries when a PMU also supports another AUX format.
 */
#ifdef CONFIG_DAMON_PERF_HOT_RECORD
int damon_hot_record_register_pmu(struct pmu *pmu,
				  bool (*match_event)(struct perf_event *event));
void damon_hot_record_unregister_pmu(struct pmu *pmu);
#else
static inline int
damon_hot_record_register_pmu(struct pmu *pmu,
			      bool (*match_event)(struct perf_event *event))
{
	return -EOPNOTSUPP;
}

static inline void damon_hot_record_unregister_pmu(struct pmu *pmu)
{
}
#endif

#endif /* _LINUX_PERF_HOT_RECORD_H */
