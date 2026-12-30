/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Minimal replacement for the out-of-tree Android SSCD (subsystem coredump)
 * platform data header.  Linux 7.3-rc6 has no in-tree sscoredump driver or
 * header, so declare only the interface used by the Edge TPU driver.
 */
#ifndef _LINUX_PLATFORM_DATA_SSCOREDUMP_H
#define _LINUX_PLATFORM_DATA_SSCOREDUMP_H
#define EDGETPU_SSCD_COMPAT_ONLY

#include <linux/bits.h>
#include <linux/types.h>

struct platform_device;

#define SSCD_NAME "sscoredump"

/* The following flag values are UNKNOWN (not present in this tree). */
#define SSCD_FLAGS_ELFARM64HDR BIT(0)
#define SSCD_FLAGS_ELFARM32HDR BIT(1)

struct sscd_segment {
	void *addr;
	size_t size;
};

struct sscd_platform_data {
	int (*sscd_report)(struct platform_device *pdev, struct sscd_segment *segs,
			   size_t n_segs, u32 flags, const char *info);
};

#endif /* _LINUX_PLATFORM_DATA_SSCOREDUMP_H */
