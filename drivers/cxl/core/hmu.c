// SPDX-License-Identifier: GPL-2.0-only
/* Copyright(c) 2024 Huawei. All rights reserved. */

#include <linux/device.h>
#include <linux/slab.h>
#include <linux/idr.h>
#include <cxlmem.h>
#include <hmu.h>
#include <cxl.h>
#include "core.h"

static void cxl_hmu_release(struct device *dev)
{
	struct cxl_hmu *hmu = to_cxl_hmu(dev);

	kfree(hmu);
}

const struct device_type cxl_hmu_type = {
	.name = "cxl_hmu",
	.release = cxl_hmu_release,
};

static void remove_dev(void *dev)
{
	device_unregister(dev);
}

int devm_cxl_hmu_add(struct device *parent, struct cxl_hmu_regs *regs,
		     struct cxl_memdev *cxlmd, int index)
{
	struct cxl_hmu *hmu;
	struct device *dev;
	int rc;

	hmu = kzalloc_obj(*hmu, GFP_KERNEL);
	if (!hmu)
		return -ENOMEM;

	hmu->cxlmd = cxlmd;
	hmu->assoc_id = cxlmd->id;
	hmu->index = index;
	hmu->base = regs->hmu;
	dev = &hmu->dev;
	device_initialize(dev);
	device_set_pm_not_required(dev);
	dev->parent = parent;
	dev->bus = &cxl_bus_type;
	dev->type = &cxl_hmu_type;
	rc = dev_set_name(dev, "hmu_mem%d.%d", hmu->assoc_id, index);
	if (rc)
		goto err;

	rc = device_add(dev);
	if (rc)
		goto err;

	return devm_add_action_or_reset(parent, remove_dev, dev);

err:
	put_device(&hmu->dev);
	return rc;
}
EXPORT_SYMBOL_NS_GPL(devm_cxl_hmu_add, "CXL");

/**
 * cxl_hmu_dpa_window() - host physical window of the region mapping a DPA
 * @hmu: the hotness monitoring unit.
 * @dpa: a device physical address of @hmu's memory device.
 * @dpa_start: set to the first DPA the region maps on this device.
 * @size: set to the number of bytes it maps there.
 * @hpa_start: set to the host physical address of @dpa_start.
 *
 * Gives a consumer that translates hot unit addresses outside process
 * context, such as the hotness unit's interrupt handler, a linear window
 * to translate with.  Only a 1-way region maps DPA to HPA linearly.
 *
 * Context: process context; takes the region and DPA locks.
 * Return: 0, -ENXIO if no committed region maps @dpa, or -EOPNOTSUPP if
 * that region is interleaved.
 */
int cxl_hmu_dpa_window(struct cxl_hmu *hmu, u64 dpa, u64 *dpa_start,
		       u64 *size, u64 *hpa_start)
{
	struct cxl_memdev *cxlmd = hmu->cxlmd;
	struct cxl_region_params *p;
	struct cxl_region *cxlr;
	int i;

	guard(rwsem_read)(&cxl_rwsem.region);
	guard(rwsem_read)(&cxl_rwsem.dpa);

	cxlr = cxl_dpa_to_region(cxlmd, dpa);
	if (!cxlr)
		return -ENXIO;
	p = &cxlr->params;
	if (p->interleave_ways != 1)
		return -EOPNOTSUPP;

	for (i = 0; i < p->nr_targets; i++) {
		struct cxl_endpoint_decoder *cxled = p->targets[i];

		if (cxled_to_memdev(cxled) != cxlmd || !cxled->dpa_res)
			continue;
		*dpa_start = cxled->dpa_res->start;
		*size = resource_size(cxled->dpa_res);
		*hpa_start = cxl_dpa_to_hpa(cxlr, cxlmd, *dpa_start);
		return *hpa_start == ULLONG_MAX ? -ENXIO : 0;
	}
	return -ENXIO;
}
EXPORT_SYMBOL_NS_GPL(cxl_hmu_dpa_window, "CXL");
