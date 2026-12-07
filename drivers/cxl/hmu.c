// SPDX-License-Identifier: GPL-2.0
/*
 * Driver for CXL Hotness Monitoring unit
 *
 * Based on hisi_ptt.c (Author Yicong Yang <yangyicong@hisilicon.com>)
 * Copyright (c) 2022-2024 HiSilicon Technologies Co., Ltd.
 */
#include <linux/dev_printk.h>
#include <linux/perf_event.h>
#include <linux/bitfield.h>
#include <linux/spinlock.h>
#include <linux/cleanup.h>
#include <linux/vmalloc.h>
#include <linux/device.h>
#include <linux/iopoll.h>
#include <linux/delay.h>
#include <linux/list.h>
#include <linux/math.h>
#include <linux/pci.h>
#include <linux/perf/hot_record.h>

#include "cxlpci.h"
#include "cxl.h"
#include "hmu.h"

#define CHMU_COMMON_CAP0_REG				0x00
#define   CHMU_COMMON_CAP0_VER_MSK			GENMASK(3, 0)
#define   CHMU_COMMON_CAP0_NUMINST_MSK			GENMASK(15, 8)
#define CHMU_COMMON_CAP1_REG				0x08
#define   CHMU_COMMON_CAP1_INSTLEN_MSK			GENMASK(15, 0)

/* Register offsets within instance */
#define CHMU_INST0_CAP0_REG				0x00
#define   CHMU_INST0_CAP0_MSI_N_MSK			GENMASK(3, 0)
#define   CHMU_INST0_CAP0_OVRFLW_CAP			BIT(4)
#define   CHMU_INST0_CAP0_FILLTHRESH_CAP		BIT(5)
#define   CHMU_INST0_CAP0_EPOCH_TYPE_MSK		GENMASK(7, 6)
#define     CHMU_INST0_CAP0_EPOCH_TYPE_GLOBAL		0
#define     CHMU_INST0_CAP0_EPOCH_TYPE_PERCNT		1
#define   CHMU_INST0_CAP0_TRACK_NONTEE_R		BIT(8)
#define   CHMU_INST0_CAP0_TRACK_NONTEE_W		BIT(9)
#define   CHMU_INST0_CAP0_TRACK_NONTEE_RW		BIT(10)
#define   CHMU_INST0_CAP0_TRACK_R			BIT(11)
#define   CHMU_INST0_CAP0_TRACK_W			BIT(12)
#define   CHMU_INST0_CAP0_TRACK_RW			BIT(13)
/* Epoch defined as scale * multiplier (CXL r3.2 Table 8-36/8-37) */
#define   CHMU_INST0_CAP0_EPOCH_MAX_SCALE_MSK		GENMASK(19, 16)
#define     CHMU_EPOCH_SCALE_100US			1
#define     CHMU_EPOCH_SCALE_1MS			2
#define     CHMU_INST0_SCALE_10MS			3
#define     CHMU_INST0_SCALE_100MS			4
#define     CHMU_INST0_SCALE_1S				5
#define   CHMU_INST0_CAP0_EPOCH_MAX_MULT_MSK		GENMASK(31, 20)
#define   CHMU_INST0_CAP0_EPOCH_MIN_SCALE_MSK		GENMASK_ULL(35, 32)
#define   CHMU_INST0_CAP0_EPOCH_MIN_MULT_MSK		GENMASK_ULL(47, 36)
#define   CHMU_INST0_CAP0_HOTLIST_SIZE_MSK		GENMASK_ULL(63, 48)
#define CHMU_INST0_CAP1_REG				0x08
/* Power of 2 * 256 bits */
#define   CHMU_INST0_CAP1_UNIT_SIZE_MSK			GENMASK(31, 0)
/* Power of 2 */
#define   CHMU_INST0_CAP1_DOWNSAMP_MSK			GENMASK_ULL(47, 32)
#define   CHMU_INST0_CAP1_EPOCH_SUP			BIT_ULL(48)
#define   CHMU_INST0_CAP1_ALWAYS_ON_SUP			BIT_ULL(49)
#define   CHMU_INST0_CAP1_RAND_DOWNSAMP_SUP		BIT_ULL(50)
#define   CHMU_INST0_CAP1_ADDR_OVERLAP_SUP		BIT_ULL(51)
#define   CHMU_INST0_CAP1_POSTPONED_ON_OVRFLOW_SUP	BIT_ULL(52)

/*
 * In CXL r3.2 all defined as part of single giant CAP register.
 * Where a whole 64 bits is in one field just name after the field.
 */
#define CHMU_INST0_RANGE_BITMAP_OFFSET_REG		0x10
#define CHMU_INST0_HOTLIST_OFFSET_REG			0x18

#define CHMU_INST0_CFG0_REG				0x40
#define   CHMU_INST0_CFG0_WHAT_MSK			GENMASK(7, 0)
#define      CHMU_INST0_CFG0_WHAT_NONTEE_R		1
#define      CHMU_INST0_CFG0_WHAT_NONTEE_W		2
#define      CHMU_INST0_CFG0_WHAT_NONTEE_RW		3
#define      CHMU_INST0_CFG0_WHAT_R			4
#define      CHMU_INST0_CFG0_WHAT_W			5
#define      CHMU_INST0_CFG0_WHAT_RW			6
#define   CHMU_INST0_CFG0_RAND_DOWNSAMP_EN		BIT(8)
#define   CHMU_INST0_CFG0_OVRFLW_INT_EN			BIT(9)
#define   CHMU_INST0_CFG0_FILLTHRESH_INT_EN		BIT(10)
#define   CHMU_INST0_CFG0_ENABLE			BIT(16)
#define   CHMU_INST0_CFG0_RESET_COUNTERS		BIT(17)
#define   CHMU_INST0_CFG0_HOTNESS_THRESH_MSK		GENMASK_ULL(63, 32)
#define CHMU_INST0_CFG1_REG				0x48
#define   CHMU_INST0_CFG1_UNIT_SIZE_MSK			GENMASK(31, 0)
#define   CHMU_INST0_CFG1_DS_FACTOR_MSK			GENMASK_ULL(35, 32)
#define   CHMU_INST0_CFG1_MODE_MSK			GENMASK_ULL(47, 40)
#define   CHMU_INST0_CFG1_EPOCH_SCALE_MSK		GENMASK_ULL(51, 48)
#define   CHMU_INST0_CFG1_EPOCH_MULT_MSK		GENMASK_ULL(63, 52)
#define CHMU_INST0_CFG2_REG				0x50
#define   CHMU_INST0_CFG2_FILLTHRESH_THRESHOLD_MSK	GENMASK(15, 0)

#define CHMU_INST0_STATUS_REG				0x60
#define   CHMU_INST0_STATUS_ENABLED			BIT(0)
#define   CHMU_INST0_STATUS_OP_INPROG_MSK		GENMASK(31, 16)
#define     CHMU_INST0_STATUS_OP_INPROG_NONE		0
#define     CHMU_INST0_STATUS_OP_INPROG_ENABLE		1
#define     CHMU_INST0_STATUS_OP_INPROG_DISABLE		2
#define     CHMU_INST0_STATUS_OP_INPROG_RESET		3
#define   CHMU_INST0_STATUS_COUNTER_WIDTH_MSK		GENMASK_ULL(39, 32)
#define   CHMU_INST0_STATUS_OVRFLW			BIT_ULL(40)
#define   CHMU_INST0_STATUS_FILLTHRESH			BIT_ULL(41)

/* 2 byte registers */
#define CHMU_INST0_HEAD_REG				0x68
#define CHMU_INST0_TAIL_REG				0x6A

/* CFG attribute bit mappings */
#define CXL_HMU_ATTR_CONFIG_EPOCH_TYPE_MASK GENMASK(1, 0)
#define CXL_HMU_ATTR_CONFIG_ACCESS_TYPE_MASK GENMASK(9, 2)
#define CXL_HMU_ATTR_CONFIG_EPOCH_SCALE_MASK GENMASK(13, 10)
#define CXL_HMU_ATTR_CONFIG_EPOCH_MULT_MASK GENMASK(25, 14)
#define CXL_HMU_ATTR_CONFIG_RANDOM_DS_MASK BIT(26)
#define CXL_HMU_ATTR_CONFIG_DS_FACTOR_MASK GENMASK_ULL(34, 27)
/* Write struct perf_hot_record entries instead of raw hotlist entries */
#define CXL_HMU_ATTR_CONFIG_HOT_RECORD_MASK BIT_ULL(35)

#define CXL_HMU_ATTR_CONFIG1_HOTNESS_THRESH_MASK GENMASK(31, 0)
#define CXL_HMU_ATTR_CONFIG1_HOTNESS_GRANUAL_MASK GENMASK_ULL(63, 32)

/* In multiples of 256MiB */
#define CXL_HMU_ATTR_CONFIG2_DPA_BASE_MASK GENMASK(31, 0)
#define CXL_HMU_ATTR_CONFIG2_DPA_SIZE_MASK GENMASK_ULL(63, 32)

/* Range bitmap registers at offset 0x10 + Range Config Bitmap offset */
/* Hotlist registers at offset 0x10 + Hotlist Register offset */
static int cxl_hmu_cpuhp_state_num;

enum cxl_hmu_reporting_mode {
	CHMU_MODE_EPOCH = 0,
	CHMU_MODE_ALWAYS_ON = 1,
};

struct cxl_hmu_info {
	struct pmu pmu;
	struct perf_output_handle handle;
	void __iomem *base;
	struct hlist_node node;
	int irq;
	int on_cpu;
	u32 hot_thresh;
	u32 hot_gran; /* power of 2, 256 to 2 GiB */
	/* For now use a range rather than a bitmap, chunks of 256MiB */
	u32 range_base;
	u32 range_num;
	enum cxl_hmu_reporting_mode reporting_mode;
	u8 m2s_requests_to_track;
	u8 ds_factor_pow2;
	u8 epoch_scale;
	u16 epoch_mult;
	bool randomized_ds;

	/* struct perf_hot_record output, for in-kernel consumers */
	struct cxl_hmu *dev_hmu;
	bool hot_record;
	bool win_valid; /* the DPA -> HPA window below is usable */
	bool epoch_open; /* current hotlist batch has not yet hit EPOCH_END */
	u64 win_dpa;
	u64 win_size;
	u64 win_hpa;
	u32 epoch_seq;
	u32 epoch_us;

	/* Protect both the device state for RMW and the pmu state */
	raw_spinlock_t lock;
};

#define pmu_to_cxl_hmu(p) container_of(p, struct cxl_hmu_info, pmu)

/* descriptor for the aux buffer */
struct cxl_hmu_buf {
	size_t length;
	int nr_pages;
	void *base;
	long pos;
};

static ssize_t cpumask_show(struct device *dev, struct device_attribute *attr,
			    char *buf)
{
	struct cxl_hmu_info *hmu = pmu_to_cxl_hmu(dev_get_drvdata(dev));

	return sysfs_emit(buf, "%*pbl\n", cpumask_pr_args(cpumask_of(hmu->on_cpu)));
}
static DEVICE_ATTR_RO(cpumask);

static struct attribute *cxl_hmu_cpumask_attrs[] = {
	&dev_attr_cpumask.attr,
	NULL
};

static const struct attribute_group cxl_hmu_cpumask_attr_group = {
	.attrs = cxl_hmu_cpumask_attrs,
};

/* Sized fields to future proof based on space in spec */
PMU_FORMAT_ATTR(epoch_type, "config:0-1"); /* 2 bits to future proof */
PMU_FORMAT_ATTR(access_type, "config:2-9");
PMU_FORMAT_ATTR(epoch_scale, "config:10-13");
PMU_FORMAT_ATTR(epoch_multiplier, "config:14-25");
PMU_FORMAT_ATTR(randomized_downsampling, "config:26-26");
PMU_FORMAT_ATTR(downsampling_factor, "config:27-34");
PMU_FORMAT_ATTR(hot_record, "config:35-35");

PMU_FORMAT_ATTR(hotness_threshold, "config1:0-31");
PMU_FORMAT_ATTR(hotness_granual, "config1:32-63");

/* RFC this is a bitmap can we control it better? */
PMU_FORMAT_ATTR(range_base, "config2:0-31");
PMU_FORMAT_ATTR(range_size, "config2:32-63");
static struct attribute *cxl_hmu_format_attrs[] = {
	&format_attr_epoch_type.attr,
	&format_attr_access_type.attr,
	&format_attr_epoch_scale.attr,
	&format_attr_epoch_multiplier.attr,
	&format_attr_randomized_downsampling.attr,
	&format_attr_downsampling_factor.attr,
	&format_attr_hot_record.attr,
	&format_attr_hotness_threshold.attr,
	&format_attr_hotness_granual.attr,
	&format_attr_range_base.attr,
	&format_attr_range_size.attr,
	NULL
};

static struct attribute_group cxl_hmu_format_attr_group = {
	.name = "format",
	.attrs = cxl_hmu_format_attrs,
};

static const struct attribute_group *cxl_hmu_groups[] = {
	&cxl_hmu_cpumask_attr_group,
	&cxl_hmu_format_attr_group,
	NULL
};

static int cxl_hmu_event_init(struct perf_event *event)
{
	struct cxl_hmu_info *hmu = pmu_to_cxl_hmu(event->pmu);
	struct device *dev = event->pmu->dev;
	u32 gran_sup;
	u16 ds_sup;
	u8 min_scale, max_scale;
	u64 cap0, cap1;
	u64 epoch_min, epoch_max, epoch;
	u64 hotlist_offset = readq(hmu->base + CHMU_INST0_HOTLIST_OFFSET_REG);
	u64 bitmap_offset = readq(hmu->base + CHMU_INST0_RANGE_BITMAP_OFFSET_REG);

	if (event->attr.type != hmu->pmu.type)
		return -ENOENT;

	if (event->cpu < 0) {
		dev_info(dev, "Per-task mode not supported\n");
		return -EOPNOTSUPP;
	}

	if (event->attach_state & PERF_ATTACH_TASK)
		return -EOPNOTSUPP;

	if (hmu->on_cpu < 0)
		return -ENODEV;

	if (hotlist_offset <= bitmap_offset)
		return -ENXIO;

	cap0 = readq(hmu->base + CHMU_INST0_CAP0_REG);
	cap1 = readq(hmu->base + CHMU_INST0_CAP1_REG);

	switch (FIELD_GET(CXL_HMU_ATTR_CONFIG_EPOCH_TYPE_MASK,
			  event->attr.config)) {
	case 0:
		if (!FIELD_GET(CHMU_INST0_CAP1_EPOCH_SUP, cap1))
			return -EOPNOTSUPP;
		hmu->reporting_mode = CHMU_MODE_EPOCH;
		break;
	case 1:
		if (!FIELD_GET(CHMU_INST0_CAP1_ALWAYS_ON_SUP, cap1))
			return -EOPNOTSUPP;
		hmu->reporting_mode = CHMU_MODE_ALWAYS_ON;
		break;
	default:
		dev_dbg(dev, "Tried for a non existent type\n");
		return -EINVAL;
	}
	hmu->randomized_ds = FIELD_GET(CXL_HMU_ATTR_CONFIG_RANDOM_DS_MASK,
				       event->attr.config);
	if (hmu->randomized_ds &&
	    !FIELD_GET(CHMU_INST0_CAP1_RAND_DOWNSAMP_SUP, cap1)) {
		dev_info(dev, "Randomized downsampling not supported\n");
		return -EOPNOTSUPP;
	}

	hmu->m2s_requests_to_track =
		FIELD_GET(CXL_HMU_ATTR_CONFIG_ACCESS_TYPE_MASK,
			  event->attr.config);
	if (hmu->m2s_requests_to_track < CHMU_INST0_CFG0_WHAT_NONTEE_R ||
	    hmu->m2s_requests_to_track > CHMU_INST0_CFG0_WHAT_RW) {
		dev_dbg(dev, "Requested a reserved type to track\n");
		return -EINVAL;
	}

	hmu->hot_thresh = FIELD_GET(CXL_HMU_ATTR_CONFIG1_HOTNESS_THRESH_MASK,
				    event->attr.config1);

	hmu->hot_gran = FIELD_GET(CXL_HMU_ATTR_CONFIG1_HOTNESS_GRANUAL_MASK,
				  event->attr.config1);

	gran_sup = FIELD_GET(CHMU_INST0_CAP1_UNIT_SIZE_MSK, cap1);
	/* Default to smallest granularity if not specified */
	if (hmu->hot_gran == 0 && gran_sup)
		hmu->hot_gran = 8 + __ffs(gran_sup);

	if (hmu->hot_gran < 8 || hmu->hot_gran >= 40) {
		dev_dbg(dev, "Granularity %u out of CXL r3.2 range\n",
			hmu->hot_gran);
		return -EINVAL;
	}

	if (!(BIT(hmu->hot_gran - 8) & gran_sup)) {
		dev_dbg(dev, "Granularity %u not supported, supported mask %x\n",
			hmu->hot_gran - 8, gran_sup);
		return -EOPNOTSUPP;
	}

	ds_sup = FIELD_GET(CHMU_INST0_CAP1_DOWNSAMP_MSK, cap1);
	hmu->ds_factor_pow2 = FIELD_GET(CXL_HMU_ATTR_CONFIG_DS_FACTOR_MASK,
					event->attr.config);
	if (hmu->ds_factor_pow2 >= 16)
		return -EINVAL;
	if (!(BIT(hmu->ds_factor_pow2) & ds_sup)) {
		/* Special case default of 0 if not supported as smallest DS possible */
		if (hmu->ds_factor_pow2 == 0 && ds_sup) {
			hmu->ds_factor_pow2 = __ffs(ds_sup);
			dev_dbg(dev, "Downsampling set to default min of %d\n",
				hmu->ds_factor_pow2);
		} else {
			dev_dbg(dev, "Downsampling %d not supported, supported mask %x\n",
				hmu->ds_factor_pow2, ds_sup);
			return -EOPNOTSUPP;
		}
	}

	hmu->epoch_scale = FIELD_GET(CXL_HMU_ATTR_CONFIG_EPOCH_SCALE_MASK,
				     event->attr.config);

	hmu->epoch_mult = FIELD_GET(CXL_HMU_ATTR_CONFIG_EPOCH_MULT_MASK,
				    event->attr.config);

	min_scale = FIELD_GET(CHMU_INST0_CAP0_EPOCH_MIN_SCALE_MSK, cap0);
	max_scale = FIELD_GET(CHMU_INST0_CAP0_EPOCH_MAX_SCALE_MSK, cap0);

	if (hmu->epoch_mult == 0 && hmu->epoch_scale == 0) {
		hmu->epoch_scale = min_scale;
		hmu->epoch_mult = FIELD_GET(CHMU_INST0_CAP0_EPOCH_MIN_MULT_MSK, cap0);
	}
	if (hmu->epoch_mult == 0 ||
	    hmu->epoch_scale < CHMU_EPOCH_SCALE_100US ||
	    hmu->epoch_scale > CHMU_INST0_SCALE_1S)
		return -EINVAL;
	if (min_scale < CHMU_EPOCH_SCALE_100US ||
	    min_scale > CHMU_INST0_SCALE_1S ||
	    max_scale < CHMU_EPOCH_SCALE_100US ||
	    max_scale > CHMU_INST0_SCALE_1S)
		return -ENXIO;

	/* Units of 10 us: scale 1=100us, 2=1ms, 3=10ms, 4=100ms, 5=1s */
	epoch_min = int_pow(10, min_scale) *
		(u64)FIELD_GET(CHMU_INST0_CAP0_EPOCH_MIN_MULT_MSK, cap0);
	epoch_max = int_pow(10, max_scale) *
		(u64)FIELD_GET(CHMU_INST0_CAP0_EPOCH_MAX_MULT_MSK, cap0);
	epoch = int_pow(10, hmu->epoch_scale) * (u64)hmu->epoch_mult;

	if (epoch > epoch_max || epoch < epoch_min) {
		dev_dbg(dev, "out of range %llu %llu %llu\n",
			epoch, epoch_max, epoch_min);
		return -EINVAL;
	}

	hmu->range_base = FIELD_GET(CXL_HMU_ATTR_CONFIG2_DPA_BASE_MASK,
				    event->attr.config2);
	hmu->range_num = FIELD_GET(CXL_HMU_ATTR_CONFIG2_DPA_SIZE_MASK,
				   event->attr.config2);

	if (hmu->range_num == 0) {
		/* Set a default of 'everything' */
		hmu->range_num = (hotlist_offset - bitmap_offset) * 8;
	}
	if ((u64)hmu->range_base + hmu->range_num >
	    (hotlist_offset - bitmap_offset) * 8) {
		dev_dbg(dev, "Requested range that this HMU can't track: max 0x%llx, asked for 0x%x to 0x%llx\n",
			(hotlist_offset - bitmap_offset) * 8,
			hmu->range_base, (u64)hmu->range_base + hmu->range_num);
		return -EINVAL;
	}

	hmu->hot_record = FIELD_GET(CXL_HMU_ATTR_CONFIG_HOT_RECORD_MASK,
				    event->attr.config);
	if (hmu->hot_record) {
		/*
		 * Records carry host physical addresses.  The interrupt handler
		 * cannot take the region locks, so look the translation up
		 * here; without one the records keep the DPA and say so.
		 */
		hmu->win_valid = !cxl_hmu_dpa_window(hmu->dev_hmu,
				(u64)hmu->range_base * SZ_256M, &hmu->win_dpa,
				&hmu->win_size, &hmu->win_hpa);
		if (!hmu->win_valid)
			dev_info(dev, "no linear DPA to HPA window; records keep DPAs\n");
		/* CXL r3.2 Section 8.2.8.3, Table 8-37 epoch length scale */
		switch (hmu->epoch_scale) {
		case CHMU_EPOCH_SCALE_100US:
			hmu->epoch_us = 100U * hmu->epoch_mult;
			break;
		case CHMU_EPOCH_SCALE_1MS:
			hmu->epoch_us = USEC_PER_MSEC * (u32)hmu->epoch_mult;
			break;
		case CHMU_INST0_SCALE_10MS:
			hmu->epoch_us = 10U * USEC_PER_MSEC * hmu->epoch_mult;
			break;
		case CHMU_INST0_SCALE_100MS:
			hmu->epoch_us = 100U * USEC_PER_MSEC * hmu->epoch_mult;
			break;
		case CHMU_INST0_SCALE_1S:
			hmu->epoch_us = USEC_PER_SEC * (u32)hmu->epoch_mult;
			break;
		default:
			hmu->epoch_us = 0;
		}
	}

	event->cpu = hmu->on_cpu;
	return 0;
}

static bool cxl_hmu_is_hot_record_event(struct perf_event *event)
{
	return !!FIELD_GET(CXL_HMU_ATTR_CONFIG_HOT_RECORD_MASK,
			   event->attr.config);
}

/* Access kind and count validity shared by every record of this event */
static u32 cxl_hmu_record_flags(struct cxl_hmu_info *hmu)
{
	u32 flags = 0;

	switch (hmu->m2s_requests_to_track) {
	case CHMU_INST0_CFG0_WHAT_NONTEE_R:
	case CHMU_INST0_CFG0_WHAT_R:
		flags = PERF_HOT_F_READS;
		break;
	case CHMU_INST0_CFG0_WHAT_NONTEE_W:
	case CHMU_INST0_CFG0_WHAT_W:
		flags = PERF_HOT_F_WRITES;
		break;
	default:
		flags = PERF_HOT_F_READS | PERF_HOT_F_WRITES;
	}
	/* The counter value is invalid in always-on reporting mode */
	if (hmu->reporting_mode == CHMU_MODE_ALWAYS_ON)
		flags |= PERF_HOT_F_NO_COUNT;
	return flags;
}

static void cxl_hmu_write_aux_record(struct cxl_hmu_buf *buf,
				     const struct perf_hot_record *rec)
{
	const size_t rsz = sizeof(*rec);
	size_t tail_room = buf->length - buf->pos;

	if (likely(tail_room >= rsz)) {
		memcpy(buf->base + buf->pos, rec, rsz);
		buf->pos = (buf->pos + rsz) % buf->length;
	} else {
		memcpy(buf->base + buf->pos, rec, tail_room);
		memcpy(buf->base, (const u8 *)rec + tail_room, rsz - tail_room);
		buf->pos = rsz - tail_room;
	}
}

/*
 * Move hotlist entries into the AUX buffer as struct perf_hot_record, one
 * per hot unit, translated to host physical addresses.  Unlike the raw
 * format, only as many entries as there is AUX room for are taken, and the
 * device Head advances only over those, so the rest stay on the hotlist for
 * the next interrupt instead of overwriting unconsumed AUX data.
 */
static int cxl_hmu_update_aux_records(struct cxl_hmu_info *hmu, bool stop)
{
	const size_t rsz = sizeof(struct perf_hot_record);
	struct perf_output_handle *handle = &hmu->handle;
	struct cxl_hmu_buf *buf = perf_get_aux(handle);
	struct perf_event *event = handle->event;
	u64 offset = readq(hmu->base + CHMU_INST0_HOTLIST_OFFSET_REG);
	u64 status = readq(hmu->base + CHMU_INST0_STATUS_REG);
	u8 width = FIELD_GET(CHMU_INST0_STATUS_COUNTER_WIDTH_MSK, status);
	u16 top = FIELD_GET(CHMU_INST0_CAP0_HOTLIST_SIZE_MSK,
			    readq(hmu->base + CHMU_INST0_CAP0_REG));
	u16 head = readw(hmu->base + CHMU_INST0_HEAD_REG);
	u16 tail = readw(hmu->base + CHMU_INST0_TAIL_REG);
	struct perf_hot_record rec;
	u32 flags = cxl_hmu_record_flags(hmu);
	u64 cmax;
	size_t size = 0;

	if (!buf || !top || !width || width >= 64) {
		if (buf)
			perf_aux_output_end(handle, 0);
		return -EINVAL;
	}

	cmax = GENMASK_ULL(width - 1, 0);
	if (head != tail && !hmu->epoch_open) {
		hmu->epoch_seq++;
		hmu->epoch_open = true;
	}

	rec = (struct perf_hot_record) {
		.magic = PERF_HOT_RECORD_MAGIC,
		.version = PERF_HOT_RECORD_VERSION,
		.unit_shift = hmu->hot_gran,
		.epoch = hmu->epoch_seq,
		.epoch_us = hmu->epoch_us,
	};

	while (head != tail && size + rsz <= handle->size) {
		u64 ent = readq(hmu->base + offset + head * 8);
		u64 dpa = (ent >> width) << hmu->hot_gran;

		rec.flags = flags;
		rec.count = ent & cmax;
		if (rec.count == cmax)
			rec.flags |= PERF_HOT_F_COUNT_SAT;
		if (hmu->win_valid && dpa >= hmu->win_dpa &&
		    dpa - hmu->win_dpa < hmu->win_size) {
			rec.addr = hmu->win_hpa + (dpa - hmu->win_dpa);
		} else {
			rec.addr = dpa;
			rec.flags |= PERF_HOT_F_DEVADDR;
		}
		head = (head + 1) % top;
		if (head == tail) {
			rec.flags |= PERF_HOT_F_EPOCH_END;
			if (FIELD_GET(CHMU_INST0_STATUS_OVRFLW, status))
				rec.flags |= PERF_HOT_F_TRUNCATED;
			hmu->epoch_open = false;
		}
		cxl_hmu_write_aux_record(buf, &rec);
		size += rsz;
	}

	if (head != tail)
		perf_aux_output_flag(handle, PERF_AUX_FLAG_TRUNCATED);

	/* Records before the head that publishes them */
	smp_wmb();
	perf_aux_output_end(handle, size);
	writew(head, hmu->base + CHMU_INST0_HEAD_REG);

	if (!stop && head == tail) {
		buf = perf_aux_output_begin(handle, event);
		if (!buf)
			return -EINVAL;
		buf->pos = handle->head % buf->length;
	}
	return 0;
}

static int cxl_hmu_update_aux(struct cxl_hmu_info *hmu, bool stop)
{
	struct perf_output_handle *handle = &hmu->handle;
	struct cxl_hmu_buf *buf = perf_get_aux(handle);
	struct perf_event *event = handle->event;
	size_t avail, size = 0;
	size_t tocopy, tocopy2;

	u64 offset = readq(hmu->base + CHMU_INST0_HOTLIST_OFFSET_REG);
	u16 head = readw(hmu->base + CHMU_INST0_HEAD_REG);
	u16 tail = readw(hmu->base + CHMU_INST0_TAIL_REG);
	u8 count_width = FIELD_GET(CHMU_INST0_STATUS_COUNTER_WIDTH_MSK,
				   readq(hmu->base + CHMU_INST0_STATUS_REG));
	u16 top = FIELD_GET(CHMU_INST0_CAP0_HOTLIST_SIZE_MSK,
			    readq(hmu->base + CHMU_INST0_CAP0_REG));
	/* 16 bytes of header - arbitrary choice! */
#define CHMU_HEADER0_SIZE_MASK GENMASK(15, 0)
#define CHMU_HEADER0_COUNT_WIDTH GENMASK(23, 16)
	u64 header[2];

	if (!buf)
		return -EINVAL;

	if (hmu->hot_record)
		return cxl_hmu_update_aux_records(hmu, stop);

	avail = buf->length > buf->pos + sizeof(header) ?
		buf->length - buf->pos - sizeof(header) : 0;

	if (tail > head) {
		tocopy = min_t(size_t, (tail - head) * 8, avail);
		header[0] = FIELD_PREP(CHMU_HEADER0_SIZE_MASK, tocopy / 8) |
			    FIELD_PREP(CHMU_HEADER0_COUNT_WIDTH, count_width);
		header[1] = 0xDEADBEEF;
		if (tocopy) {
			memcpy(buf->base + buf->pos, header, sizeof(header));
			size += sizeof(header);
			buf->pos += sizeof(header);
			memcpy_fromio(buf->base + buf->pos,
				      hmu->base + offset + head * 8, tocopy);
			size += tocopy;
			buf->pos += tocopy;
		}

	} else if (tail < head) { /* wrap around */
		tocopy = min_t(size_t, (top - head) * 8, avail);
		tocopy2 = min_t(size_t, tail * 8,
				avail > tocopy ? avail - tocopy : 0);
		header[0] = FIELD_PREP(CHMU_HEADER0_SIZE_MASK, (tocopy + tocopy2) / 8) |
			    FIELD_PREP(CHMU_HEADER0_COUNT_WIDTH, count_width);
		header[1] = 0xDEADBEEF;
		if (tocopy) {
			memcpy(buf->base + buf->pos, header, sizeof(header));
			size += sizeof(header);
			buf->pos += sizeof(header);
			memcpy_fromio(buf->base + buf->pos,
				      hmu->base + offset + head * 8, tocopy);
			size += tocopy;
			buf->pos += tocopy;
		}

		if (tocopy2) {
			memcpy_fromio(buf->base + buf->pos,
				      hmu->base + offset, tocopy2);
			size += tocopy2;
			buf->pos += tocopy2;
		}
	} /* may be no data */

	perf_aux_output_end(handle, size);
	if (buf->pos == buf->length)
		return -EINVAL; /* FULL */

	/* Do this after the space check, so the buffer on device will not overwrite */
	writew(tail, hmu->base + CHMU_INST0_HEAD_REG);

	if (!stop) {
		buf = perf_aux_output_begin(handle, event);
		if (!buf)
			return -EINVAL;
		buf->pos = handle->head % buf->length;
	}
	return 0;
}

static int __cxl_hmu_start(struct perf_event *event, int flags)
{
	struct cxl_hmu_info *hmu = pmu_to_cxl_hmu(event->pmu);
	struct hw_perf_event *hwc = &event->hw;
	struct device *dev = event->pmu->dev;
	struct cxl_hmu_buf *buf;
	u64 val, status, bitmap_base, hotlist_base;
	u64 bitmap_words, w;
	u8 width;
	int ret, i;
	u16 list_len = FIELD_GET(CHMU_INST0_CAP0_HOTLIST_SIZE_MSK,
				 readq(hmu->base + CHMU_INST0_CAP0_REG));

	hwc->state = 0;
	hmu->epoch_open = false;
	status = readq(hmu->base + CHMU_INST0_STATUS_REG);
	if (FIELD_GET(CHMU_INST0_STATUS_ENABLED, status)) {
		dev_dbg(dev, "trace already started\n");
		return -EBUSY;
	}

	buf = perf_aux_output_begin(&hmu->handle, event);
	if (!buf) {
		dev_dbg(event->pmu->dev, "aux output begin failed\n");
		return -EINVAL;
	}

	buf->pos = hmu->handle.head % buf->length;
	/* Reset here disrupts sampling with -F, should we avoid doing so? */
	writeq(FIELD_PREP(CHMU_INST0_CFG0_RESET_COUNTERS, 1),
	       hmu->base + CHMU_INST0_CFG0_REG);

	ret = readq_poll_timeout_atomic(hmu->base + CHMU_INST0_STATUS_REG, status,
					(FIELD_GET(CHMU_INST0_STATUS_OP_INPROG_MSK, status) == 0),
					10, 100000);
	if (ret) {
		dev_dbg(event->pmu->dev, "Reset timed out\n");
		goto err_end_aux;
	}
	/* Setup what is being captured: type of capture, granularity, etc. */
	val = FIELD_PREP(CHMU_INST0_CFG1_UNIT_SIZE_MSK, hmu->hot_gran) |
		FIELD_PREP(CHMU_INST0_CFG1_DS_FACTOR_MSK, hmu->ds_factor_pow2) |
		FIELD_PREP(CHMU_INST0_CFG1_MODE_MSK, hmu->reporting_mode) |
		FIELD_PREP(CHMU_INST0_CFG1_EPOCH_SCALE_MSK, hmu->epoch_scale) |
		FIELD_PREP(CHMU_INST0_CFG1_EPOCH_MULT_MSK, hmu->epoch_mult);
	writeq(val, hmu->base + CHMU_INST0_CFG1_REG);

	bitmap_base = readq(hmu->base + CHMU_INST0_RANGE_BITMAP_OFFSET_REG);
	hotlist_base = readq(hmu->base + CHMU_INST0_HOTLIST_OFFSET_REG);
	bitmap_words = (hotlist_base - bitmap_base) / sizeof(u64);
	for (w = 0; w < bitmap_words; w++)
		writeq(0, hmu->base + bitmap_base + w * sizeof(u64));

	val = 0;
	for (i = hmu->range_base; i < hmu->range_base + hmu->range_num; i++) {
		val |= BIT_ULL(i % 64);
		if (i % 64 == 63) {
			writeq(val, hmu->base + bitmap_base + (i / 64) * 8);
			val = 0;
		}
	}
	if (i % 64)
		writeq(val, hmu->base + bitmap_base + (i / 64) * 8);

	/*
	 * Set notification threshold to half of buffer, or 1 for an in-kernel
	 * consumer so any non-empty hotlist notifies per CXL r3.2 Table 8-37
	 * (entries >= threshold).
	 */
	val = FIELD_PREP(CHMU_INST0_CFG2_FILLTHRESH_THRESHOLD_MSK,
			 hmu->hot_record ? 1 : list_len / 2);
	writeq(val, hmu->base + CHMU_INST0_CFG2_REG);

	/*
	 * Counter width is known only after granularity is programmed in CFG1.
	 */
	status = readq(hmu->base + CHMU_INST0_STATUS_REG);
	width = FIELD_GET(CHMU_INST0_STATUS_COUNTER_WIDTH_MSK, status);
	if (!width || width >= 64 ||
	    (width < 32 && hmu->hot_thresh >= (1ULL << width))) {
		ret = -EINVAL;
		goto err_end_aux;
	}

	/* Start the unit up */
	val = FIELD_PREP(CHMU_INST0_CFG0_WHAT_MSK, hmu->m2s_requests_to_track) |
		FIELD_PREP(CHMU_INST0_CFG0_RAND_DOWNSAMP_EN,
			   hmu->randomized_ds ? 1 : 0) |
		FIELD_PREP(CHMU_INST0_CFG0_OVRFLW_INT_EN, 1) |
		FIELD_PREP(CHMU_INST0_CFG0_FILLTHRESH_INT_EN, 1) |
		FIELD_PREP(CHMU_INST0_CFG0_ENABLE, 1) |
		FIELD_PREP(CHMU_INST0_CFG0_HOTNESS_THRESH_MSK, hmu->hot_thresh);
	writeq(val, hmu->base + CHMU_INST0_CFG0_REG);

	/* Poll status register for enablement to complete */
	ret = readq_poll_timeout_atomic(hmu->base + CHMU_INST0_STATUS_REG, status,
					(FIELD_GET(CHMU_INST0_STATUS_OP_INPROG_MSK, status) == 0),
					10, 100000);
	if (ret) {
		dev_info(event->pmu->dev, "Enable timed out\n");
		val &= ~CHMU_INST0_CFG0_ENABLE;
		writeq(val, hmu->base + CHMU_INST0_CFG0_REG);
		goto err_end_aux;
	}

	return 0;

err_end_aux:
	perf_aux_output_end(&hmu->handle, 0);
	return ret;
}

static void cxl_hmu_start(struct perf_event *event, int flags)
{
	struct cxl_hmu_info *hmu = pmu_to_cxl_hmu(event->pmu);
	int ret;

	guard(raw_spinlock_irqsave)(&hmu->lock);

	ret = __cxl_hmu_start(event, flags);
	if (ret)
		event->hw.state |= PERF_HES_STOPPED;
}

static void cxl_hmu_stop(struct perf_event *event, int flags)
{
	struct cxl_hmu_info *hmu = pmu_to_cxl_hmu(event->pmu);
	struct hw_perf_event *hwc = &event->hw;
	u64 status, val;
	int ret;

	guard(raw_spinlock_irqsave)(&hmu->lock);
	if (hwc->state & PERF_HES_STOPPED)
		return;

	hwc->state |= PERF_HES_STOPPED;
	status = readq(hmu->base + CHMU_INST0_STATUS_REG);
	if (FIELD_GET(CHMU_INST0_STATUS_ENABLED, status)) {
		/* Stop the HMU instance */
		val = readq(hmu->base + CHMU_INST0_CFG0_REG);
		val &= ~CHMU_INST0_CFG0_ENABLE;
		writeq(val, hmu->base + CHMU_INST0_CFG0_REG);

		ret = readq_poll_timeout_atomic(hmu->base + CHMU_INST0_STATUS_REG, status,
						!FIELD_GET(CHMU_INST0_STATUS_OP_INPROG_MSK,
							   status),
						10, 100000);
		if (ret) {
			dev_info(event->pmu->dev, "Disable timed out\n");
			if (perf_get_aux(&hmu->handle))
				perf_aux_output_end(&hmu->handle, 0);
			return;
		}

		cxl_hmu_update_aux(hmu, true);
	} else if (perf_get_aux(&hmu->handle)) {
		perf_aux_output_end(&hmu->handle, 0);
	}
}

static void cxl_hmu_read(struct perf_event *event)
{
	/* Nothing to do */
}

static int cxl_hmu_add(struct perf_event *event, int flags)
{
	struct hw_perf_event *hwc = &event->hw;

	hwc->state = PERF_HES_STOPPED | PERF_HES_UPTODATE;
	if (flags & PERF_EF_START) {
		cxl_hmu_start(event, PERF_EF_RELOAD);
		if (hwc->state & PERF_HES_STOPPED)
			return -EINVAL;
	}
	return 0;
}

/*
 * There is a lot to do in here, but using a thread is not
 * currently possible for a perf PMU driver.
 */
static irqreturn_t cxl_hmu_irq(int irq, void *data)
{
	struct cxl_hmu_info *info = data;
	u64 status;
	int ret;

	guard(raw_spinlock_irqsave)(&info->lock);
	status = readq(info->base + CHMU_INST0_STATUS_REG);
	if (!FIELD_GET(CHMU_INST0_STATUS_OVRFLW, status) &&
	    !FIELD_GET(CHMU_INST0_STATUS_FILLTHRESH, status))
		return IRQ_NONE;

	if (perf_get_aux(&info->handle)) {
		ret = cxl_hmu_update_aux(info, false);
		if (ret)
			dev_err(info->pmu.dev, "interrupt update failed\n");
	}

	/*
	 * They are level interrupts so should trigger on next fill
	 * hence should be no problem with races.
	 */
	writeq(status, info->base + CHMU_INST0_STATUS_REG);

	return IRQ_HANDLED;
}

static void cxl_hmu_del(struct perf_event *event, int flags)
{
	cxl_hmu_stop(event, PERF_EF_UPDATE);
}

static void *cxl_hmu_setup_aux(struct perf_event *event, void **pages,
			       int nr_pages, bool overwrite)
{
	int i;

	if (overwrite) {
		dev_warn(event->pmu->dev, "Overwrite mode is not supported\n");
		return NULL;
	}

	if (nr_pages < 1)
		return NULL;

	struct cxl_hmu_buf *buf __free(kfree) =
		kzalloc_obj(*buf, GFP_KERNEL);
	if (!buf)
		return NULL;

	struct page **pagelist __free(kfree) =
		kcalloc(nr_pages, sizeof(*pagelist), GFP_KERNEL);
	if (!pagelist)
		return NULL;

	for (i = 0; i < nr_pages; i++)
		pagelist[i] = virt_to_page(pages[i]);

	buf->base = vmap(pagelist, nr_pages, VM_MAP, PAGE_KERNEL);
	if (!buf->base)
		return NULL;

	buf->nr_pages = nr_pages;
	buf->length = nr_pages * PAGE_SIZE;
	buf->pos = 0;

	return_ptr(buf);
}

static void cxl_hmu_free_aux(void *aux)
{
	struct cxl_hmu_buf *buf = aux;

	vunmap(buf->base);
	kfree(buf);
}

static void cxl_hmu_perf_unregister(void *_info)
{
	struct cxl_hmu_info *info = _info;

	perf_pmu_unregister(&info->pmu);
}

static void cxl_hmu_damon_unregister(void *_info)
{
	struct cxl_hmu_info *info = _info;

	damon_hot_record_unregister_pmu(&info->pmu);
}

static void cxl_hmu_cpuhp_remove(void *_info)
{
	struct cxl_hmu_info *info = _info;

	cpuhp_state_remove_instance_nocalls(cxl_hmu_cpuhp_state_num,
					    &info->node);
}

static int cxl_hmu_probe(struct device *dev)
{
	struct pci_dev *pdev = to_pci_dev(dev->parent);
	struct cxl_hmu *hmu = to_cxl_hmu(dev);
	int i, rc;

	int num_inst = FIELD_GET(CHMU_COMMON_CAP0_NUMINST_MSK,
				 readq(hmu->base + CHMU_COMMON_CAP0_REG));
	int inst_len = FIELD_GET(CHMU_COMMON_CAP1_INSTLEN_MSK,
				 readq(hmu->base + CHMU_COMMON_CAP1_REG));

	for (i = 0; i < num_inst; i++) {
		struct cxl_hmu_info *info;
		char *pmu_name;
		int msg_num;
		u64 val;

		info = devm_kzalloc(dev, sizeof(*info), GFP_KERNEL);
		if (!info)
			return -ENOMEM;

		info->dev_hmu = hmu;
		info->on_cpu = -1;
		info->base = hmu->base + 0x10 + inst_len * i;

		val = readq(info->base + CHMU_INST0_CAP0_REG);
		msg_num = FIELD_GET(CHMU_INST0_CAP0_MSI_N_MSK, val);

		/* Polling not implemented; require fill-threshold support */
		if (!FIELD_GET(CHMU_INST0_CAP0_FILLTHRESH_CAP, val)) {
			devm_kfree(dev, info);
			continue;
		}

		raw_spin_lock_init(&info->lock);

		pmu_name = devm_kasprintf(dev, GFP_KERNEL,
					  "cxl_hmu_mem%d.%d.%d",
					  hmu->assoc_id, hmu->index, i);
		if (!pmu_name)
			return -ENOMEM;

		info->pmu = (struct pmu) {
			.name = pmu_name,
			.parent = dev,
			.module = THIS_MODULE,
			.capabilities = PERF_PMU_CAP_EXCLUSIVE |
					PERF_PMU_CAP_NO_EXCLUDE,
			.task_ctx_nr = perf_sw_context,
			.attr_groups = cxl_hmu_groups,
			.event_init = cxl_hmu_event_init,
			.setup_aux = cxl_hmu_setup_aux,
			.free_aux = cxl_hmu_free_aux,
			.start = cxl_hmu_start,
			.stop = cxl_hmu_stop,
			.add = cxl_hmu_add,
			.del = cxl_hmu_del,
			.read = cxl_hmu_read,
		};
		rc = pci_irq_vector(pdev, msg_num);
		if (rc < 0)
			return rc;
		info->irq = rc;

		/*
		 * Whilst there is a 'strong' recommendation that the interrupt
		 * should not be shared it is not a requirement.
		 */
		rc = devm_request_irq(dev, info->irq, cxl_hmu_irq,
				      IRQF_NO_THREAD | IRQF_NOBALANCING,
				      pmu_name, info);
		if (rc)
			return rc;

		rc = cpuhp_state_add_instance(cxl_hmu_cpuhp_state_num,
					      &info->node);
		if (rc)
			return rc;

		rc = devm_add_action_or_reset(dev, cxl_hmu_cpuhp_remove, info);
		if (rc)
			return rc;

		rc = perf_pmu_register(&info->pmu, info->pmu.name, -1);
		if (rc)
			return rc;

		rc = devm_add_action_or_reset(dev, cxl_hmu_perf_unregister,
					      info);
		if (rc)
			return rc;

		/* Let DAMON parse this PMU's hot_record output */
		rc = damon_hot_record_register_pmu(&info->pmu,
						   cxl_hmu_is_hot_record_event);
		if (!rc)
			rc = devm_add_action_or_reset(dev,
						      cxl_hmu_damon_unregister,
						      info);
		else if (rc == -EOPNOTSUPP)
			rc = 0;
		if (rc)
			return rc;
	}
	return 0;
}

static struct cxl_driver cxl_hmu_driver = {
	.name = "cxl_hmu",
	.probe = cxl_hmu_probe,
	.id = CXL_DEVICE_HMU,
};

static int cxl_hmu_online_cpu(unsigned int cpu, struct hlist_node *node)
{
	struct cxl_hmu_info *info =
		hlist_entry_safe(node, struct cxl_hmu_info, node);

	if (info->on_cpu != -1)
		return 0;

	info->on_cpu = cpu;

	WARN_ON(irq_set_affinity(info->irq, cpumask_of(cpu)));

	return 0;
}

static int cxl_hmu_offline_cpu(unsigned int cpu, struct hlist_node *node)
{
	struct cxl_hmu_info *info =
		hlist_entry_safe(node, struct cxl_hmu_info, node);
	unsigned int target;

	if (info->on_cpu != cpu)
		return 0;

	info->on_cpu = -1;
	target = cpumask_any_but(cpu_online_mask, cpu);
	if (target >= nr_cpu_ids) {
		dev_err(info->pmu.dev, "Unable to find a suitable CPU\n");
		return 0;
	}

	perf_pmu_migrate_context(&info->pmu, cpu, target);
	info->on_cpu = target;
	/*
	 * CPU HP lock is held so we should be guaranteed that this CPU hasn't
	 * yet gone away.
	 */
	WARN_ON(irq_set_affinity(info->irq, cpumask_of(target)));
	return 0;
}

static __init int cxl_hmu_init(void)
{
	int rc;

	rc = cpuhp_setup_state_multi(CPUHP_AP_ONLINE_DYN,
				     "AP_PERF_CXL_HMU_ONLINE",
				     cxl_hmu_online_cpu, cxl_hmu_offline_cpu);
	if (rc < 0)
		return rc;
	cxl_hmu_cpuhp_state_num = rc;

	rc = cxl_driver_register(&cxl_hmu_driver);
	if (rc)
		cpuhp_remove_multi_state(cxl_hmu_cpuhp_state_num);

	return rc;
}

static __exit void cxl_hmu_exit(void)
{
	cxl_driver_unregister(&cxl_hmu_driver);
	cpuhp_remove_multi_state(cxl_hmu_cpuhp_state_num);
}

MODULE_AUTHOR("Jonathan Cameron <Jonathan.Cameron@huawei.com>");
MODULE_DESCRIPTION("CXL Hotness Monitor Driver");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("CXL");
module_init(cxl_hmu_init);
module_exit(cxl_hmu_exit);
MODULE_ALIAS_CXL(CXL_DEVICE_HMU);
