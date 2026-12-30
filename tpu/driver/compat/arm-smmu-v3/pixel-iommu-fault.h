/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Replacement for the Pixel out-of-tree SMMUv3 device fault handler API.
 * Linux 7.3-rc6 does not provide this interface.  Provide the declarations
 * the Edge TPU driver needs; the registration stub reports -EOPNOTSUPP.
 */
#ifndef _ARM_SMMU_V3_PIXEL_IOMMU_FAULT_H
#define _ARM_SMMU_V3_PIXEL_IOMMU_FAULT_H

#include <linux/device.h>
#include <linux/errno.h>
#include <linux/types.h>

static inline int pixel_iommu_register_fault_handler(
	struct device *dev,
	int (*handler)(struct device *dev, unsigned long iova, u32 pasid, int flags, void *token),
	void *token)
{
	return -EOPNOTSUPP;
}

static inline void pixel_iommu_unregister_fault_handler(struct device *dev)
{
}

#endif /* _ARM_SMMU_V3_PIXEL_IOMMU_FAULT_H */
