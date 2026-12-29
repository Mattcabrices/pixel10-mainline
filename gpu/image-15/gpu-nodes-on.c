// SPDX-License-Identifier: GPL-2.0-only
/*
 * TEST ONLY: switch on the GPU device tree nodes by hand on mustang, so that
 * nothing GPU related is powered or probed at boot. Restart to undo.
 *
 * After the IOMMU is up, check three wake-ups: it must be enabled, and its
 * error interrupts must be unmasked all the way to the GIC.
 */
#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>

static int count = 3;
module_param(count, int, 0444);
MODULE_PARM_DESC(count, "1: IOMMU and its interrupts, 2: plus clock, 3: plus GPU");

/* In the order they must appear: each interrupt controller feeds the one before. */
static const struct {
	const char *compatible;
	const char *name;
	int step;
} nodes[] = {
	{ "google,level-gia", "interrupt-controller@34889000", 1 },
	{ "google,level-gia", "interrupt-controller@34d02020", 1 },
	{ "google,pulse-gia", "interrupt-controller@34d02000", 1 },
	{ "arm,smmu-v3", "iommu@34c00000", 1 },
	{ "google,lga-gpu-pf-state", "clock-controller@34813000", 2 },
	{ "google,lga-gpu", "gpu@34f00000", 3 },
};
#define NR_GIA		3
#define IDX_SMMU	3

/* Mask registers: 1 means the line is let through. */
static const struct {
	phys_addr_t addr;
	u32 want;
} masks[NR_GIA] = {
	{ 0x34889008, BIT(3) },			/* from the 34d02020 controller */
	{ 0x34d02028, BIT(12) },		/* from the 34d02000 controller */
	{ 0x34d0200c, BIT(0) | BIT(2) },	/* SMMU event queue, global error */
};

#define SMMU_BASE	0x34c00000
#define SMMU_CR0	0x20
#define SMMU_CR0ACK	0x24
#define SMMU_GERROR	0x60
#define SMMU_GERRORN	0x64
#define CR0_WANT	(BIT(0) | BIT(2) | BIT(3))	/* SMMU, event and command queues */

static struct of_changeset cs[ARRAY_SIZE(nodes)];
static struct platform_device *pdevs[ARRAY_SIZE(nodes)];

static int node_on(int i)
{
	struct device_node *np = NULL;
	bool bound;
	int ret;

	while ((np = of_find_compatible_node(np, NULL, nodes[i].compatible)))
		if (!strcmp(kbasename(np->full_name), nodes[i].name))
			break;
	if (!np)
		return -ENODEV;
	if (of_device_is_available(np)) {
		of_node_put(np);
		return -EBUSY;
	}

	pr_info("gpu-nodes-on: switching on %s\n", nodes[i].name);
	msleep(100);	/* let the live log leave the phone first */
	of_changeset_init(&cs[i]);
	ret = of_changeset_update_prop_string(&cs[i], np, "status", "okay");
	if (!ret)
		ret = of_changeset_apply(&cs[i]);
	if (ret)
		return ret;

	/* The references are kept: this lasts until restart. */
	pdevs[i] = of_find_device_by_node(np);
	if (!pdevs[i])
		return -ENODEV;
	device_lock(&pdevs[i]->dev);
	bound = device_is_bound(&pdevs[i]->dev);
	device_unlock(&pdevs[i]->dev);
	pr_info("gpu-nodes-on: %s driver %s\n", nodes[i].name,
		bound ? "started" : nodes[i].step == 3 ? "not loaded yet" : "did NOT start");
	/* The GPU driver is loaded by hand after this module. */
	return bound || nodes[i].step == 3 ? 0 : -ENXIO;
}

static int check_wakes(void)
{
	struct device *dev = &pdevs[IDX_SMMU]->dev;
	void __iomem *smmu, *mask[NR_GIA] = {};
	int wake, i, ret = 0;

	smmu = ioremap(SMMU_BASE, 0x1000);
	for (i = 0; i < NR_GIA; i++)
		mask[i] = ioremap(masks[i].addr, 4);
	if (!smmu || !mask[0] || !mask[1] || !mask[2]) {
		ret = -ENOMEM;
		goto unmap;
	}

	for (wake = 1; !ret && wake <= 3; wake++) {
		u32 cr0, ack, err;

		msleep(200);	/* the IOMMU sleeps after 15 ms, the GIAs after 10 ms */
		pr_info("gpu-nodes-on: wake %d, IOMMU was %s\n", wake,
			pm_runtime_suspended(dev) ? "asleep" : "awake");
		if (!pm_runtime_suspended(dev)) {
			ret = -EBUSY;
			break;
		}
		msleep(100);
		ret = pm_runtime_resume_and_get(dev);
		if (ret)
			break;
		msleep(150);	/* longer than the GIAs' own sleep timer */

		/* Reading a powered-off GIA could hang, so look at the state first. */
		for (i = 0; i < NR_GIA; i++) {
			bool on = pm_runtime_active(&pdevs[i]->dev);
			u32 val = on ? readl(mask[i]) : 0;

			pr_info("gpu-nodes-on: %s %s, mask %#x, want %#x\n",
				nodes[i].name, on ? "awake" : "ASLEEP", val,
				masks[i].want);
			if ((val & masks[i].want) != masks[i].want)
				ret = -EIO;
		}
		cr0 = readl(smmu + SMMU_CR0);
		ack = readl(smmu + SMMU_CR0ACK);
		err = readl(smmu + SMMU_GERROR) ^ readl(smmu + SMMU_GERRORN);
		pr_info("gpu-nodes-on: IOMMU CR0 %#x, ack %#x, errors %#x\n", cr0, ack, err);
		if ((cr0 & CR0_WANT) != CR0_WANT || cr0 != ack || err)
			ret = -EIO;
		pm_runtime_put_autosuspend(dev);
	}

unmap:
	for (i = 0; i < NR_GIA; i++)
		if (mask[i])
			iounmap(mask[i]);
	if (smmu)
		iounmap(smmu);
	pr_info("gpu-nodes-on: wake check %s (%d)\n", ret ? "FAILED" : "passed", ret);
	return ret;
}

static int __init gpu_nodes_on_init(void)
{
	int i, ret = 0;

	if (count < 1 || count > 3 || !of_machine_is_compatible("google,lga-mustang"))
		return -EINVAL;

	/* From the first change on, only a restart gets back to a clean state. */
	__module_get(THIS_MODULE);
	for (i = 0; !ret && i < ARRAY_SIZE(nodes) && nodes[i].step <= count; i++) {
		ret = node_on(i);
		if (!ret && i == IDX_SMMU)
			ret = check_wakes();
	}
	if (ret)
		pr_err("gpu-nodes-on: failed. Restart the phone, do not retry.\n");
	pr_info("gpu-nodes-on: finished (%d)\n", ret);
	/* The log has the result, so loading itself always succeeds. */
	return 0;
}
module_init(gpu_nodes_on_init);
/* No exit function: the change is permanent until restart. */
MODULE_DESCRIPTION("Switch on the Laguna GPU nodes by hand (test only)");
MODULE_LICENSE("GPL");
