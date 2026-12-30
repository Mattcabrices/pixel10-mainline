// SPDX-License-Identifier: GPL-2.0
/*
 * Bring-up test, not for upstream: the Laguna TPU's IOMMU.
 *
 * stage=1  Power the TPU block on, read ID and status registers of the IOMMU
 *          and its two interrupt controllers, power it off. Writes nothing.
 * stage=2  Switch on the three device tree nodes, so the normal drivers take
 *          over, then check that the IOMMU survives three power cycles.
 *
 * Neither stage loads or starts TPU firmware. Restart to undo stage 2.
 */

#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/err.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/pm_runtime.h>

/* CPM registers, readable while the TPU is off. */
#define LPB_TPU_BASE		0x05330800
#define LPB_TPU_SIZE		0x18
#define LPB_TPU_INT_STATUS	0x04
#define LPB_STATE_MASK		GENMASK(1, 0)
#define LPB_STATE_OFF		0
#define LPB_STATE_ON		2

/* Everything below is only valid while the TPU block is powered. */
#define GIA_BASE		0x36310000
#define GIA_SIZE		0x1000
#define GIA_LEVEL_MASK		0x308
#define GIA_PULSE_MASK		0x00c
#define GIA_LEVEL_WANT		BIT(11)
/*
 * 21 = gerror, 23 = event queue. 20 = page requests, which arm-smmu-v3 only
 * requests with CONFIG_PCI_PRI.
 */
#define GIA_PULSE_WANT		((IS_ENABLED(CONFIG_PCI_PRI) ? BIT(20) : 0) | \
				 BIT(21) | BIT(23))
#define SMMU_BASE		0x36200000
#define SMMU_SIZE		0x1000
#define SMMU_CR0		0x20
#define SMMU_CR0ACK		0x24
#define SMMU_GBPA		0x44
#define SMMU_GERROR		0x60
#define SMMU_GERRORN		0x64
#define CR0_SMMUEN		BIT(0)
#define CR0_EVTQEN		BIT(2)
#define CR0_CMDQEN		BIT(3)
#define CR0_WANT		(CR0_SMMUEN | CR0_EVTQEN | CR0_CMDQEN)

static int stage = 1;
module_param(stage, int, 0444);
MODULE_PARM_DESC(stage, "1 = read registers only, 2 = switch the IOMMU on");

static const struct {
	u32 offset;
	const char *name;
} gia_regs[] = {
	{ 0x300, "level GIA status" },
	{ 0x304, "level GIA enable" },
	{ GIA_LEVEL_MASK, "level GIA mask" },
	{ 0x000, "pulse GIA status" },
	{ 0x008, "pulse GIA enable" },
	{ GIA_PULSE_MASK, "pulse GIA mask" },
}, smmu_regs[] = {
	{ 0x00, "SMMU IDR0" },
	{ 0x04, "SMMU IDR1" },
	{ 0x0c, "SMMU IDR3" },
	{ 0x14, "SMMU IDR5" },
	{ SMMU_CR0, "SMMU CR0" },
	{ SMMU_GBPA, "SMMU GBPA" },
	{ SMMU_GERROR, "SMMU GERROR" },
};

/* In the order they must appear: each one is used by the next. */
static const struct {
	const char *compatible;
	const char *name;
} nodes[] = {
	{ "google,level-gia", "interrupt-controller@36310300" },
	{ "google,pulse-gia", "interrupt-controller@36310000" },
	{ "arm,smmu-v3", "iommu@36200000" },
};

static struct of_changeset changes[ARRAY_SIZE(nodes)];
static void __iomem *lpb, *gia, *smmu;

static int tpu_wait_state(u32 want)
{
	u32 val;
	int ret;

	ret = readl_poll_timeout(lpb + LPB_TPU_INT_STATUS, val,
				 (val & LPB_STATE_MASK) == want,
				 1000, 2000 * USEC_PER_MSEC);
	pr_info("tpu-smmu: TPU power state %#x, wanted %u (%d)\n", val, want, ret);
	return ret;
}

static void read_reg(void __iomem *base, u32 offset, const char *name)
{
	/* Say what comes next, so the last log line names a read that hangs. */
	pr_info("tpu-smmu: about to read %s\n", name);
	msleep(100);
	pr_info("tpu-smmu: %s = %#x\n", name, readl(base + offset));
}

static int stage_read(void)
{
	struct of_phandle_args pd = {};
	struct platform_device *pdev;
	int i, ret, off;

	pd.np = of_find_node_by_name(NULL, "sswrp_tpu_pd");
	if (!pd.np)
		return -ENODEV;

	pdev = platform_device_register_simple("tpu-smmu-test", -1, NULL, 0);
	if (IS_ERR(pdev)) {
		of_node_put(pd.np);
		return PTR_ERR(pdev);
	}

	ret = of_genpd_add_device(&pd, &pdev->dev);
	of_node_put(pd.np);
	if (ret) {
		platform_device_unregister(pdev);
		return ret;
	}
	pm_runtime_enable(&pdev->dev);

	pr_info("tpu-smmu: powering on\n");
	msleep(100);
	ret = pm_runtime_resume_and_get(&pdev->dev);
	if (!ret)
		ret = tpu_wait_state(LPB_STATE_ON);
	if (ret)
		goto keep;

	for (i = 0; i < ARRAY_SIZE(gia_regs); i++)
		read_reg(gia, gia_regs[i].offset, gia_regs[i].name);
	for (i = 0; i < ARRAY_SIZE(smmu_regs); i++)
		read_reg(smmu, smmu_regs[i].offset, smmu_regs[i].name);

	pr_info("tpu-smmu: powering off\n");
	off = pm_runtime_put_sync_suspend(&pdev->dev);
	ret = tpu_wait_state(LPB_STATE_OFF);
	if (off < 0 || ret) {
		ret = off < 0 ? off : ret;
		goto keep;
	}

	pm_runtime_disable(&pdev->dev);
	pm_genpd_remove_device(&pdev->dev);
	platform_device_unregister(pdev);
	return 0;

keep:
	/* Do not touch the power domain again after a failure. */
	__module_get(THIS_MODULE);
	return ret;
}

static struct device_node *find_node(int i)
{
	struct device_node *np = NULL;

	while ((np = of_find_compatible_node(np, NULL, nodes[i].compatible)))
		if (!strcmp(kbasename(np->full_name), nodes[i].name))
			break;
	return np;
}

static int node_on(int i)
{
	struct platform_device *pdev;
	struct device_node *np;
	int ret, tries;
	bool bound = false;

	np = find_node(i);
	if (!np)
		return -ENODEV;
	if (of_device_is_available(np)) {
		of_node_put(np);
		return -EBUSY;
	}
	/* The reference to np is kept: stage 2 lasts until restart. */

	pr_info("tpu-smmu: switching on %s\n", nodes[i].name);
	msleep(100);
	of_changeset_init(&changes[i]);
	ret = of_changeset_update_prop_string(&changes[i], np, "status", "okay");
	if (!ret)
		ret = of_changeset_apply(&changes[i]);
	if (ret)
		return ret;

	for (tries = 0; tries < 100 && !bound; tries++) {
		pdev = of_find_device_by_node(np);
		if (pdev) {
			device_lock(&pdev->dev);
			bound = device_is_bound(&pdev->dev);
			device_unlock(&pdev->dev);
			put_device(&pdev->dev);
		}
		if (!bound)
			msleep(20);
	}
	pr_info("tpu-smmu: %s driver %s\n", nodes[i].name,
		bound ? "started" : "did NOT start");
	return bound ? 0 : -ENXIO;
}

static int check_gia(int index, u32 offset, u32 want)
{
	struct platform_device *pdev;
	struct device_node *np = find_node(index);
	bool active;
	u32 mask;

	if (!np)
		return -ENODEV;
	pdev = of_find_device_by_node(np);
	of_node_put(np);
	if (!pdev)
		return -ENODEV;

	/* The SMMU wake must keep its interrupt suppliers awake on its own. */
	active = pm_runtime_enabled(&pdev->dev) && pm_runtime_active(&pdev->dev);
	mask = active ? readl(gia + offset) : 0;
	put_device(&pdev->dev);
	pr_info("tpu-smmu: %s %s, mask %#x, want %#x\n", nodes[index].name,
		active ? "active" : "inactive", mask, want);
	return active && (mask & want) == want ? 0 : -EIO;
}

static int stage_nodes(void)
{
	struct platform_device *pdev;
	struct device_node *np;
	u32 cr0, ack, gerror, gerrorn;
	int i, ret;

	/* From the first change on, only a restart gets back to a clean state. */
	__module_get(THIS_MODULE);

	for (i = 0; i < ARRAY_SIZE(nodes); i++) {
		ret = node_on(i);
		if (ret)
			return ret;
	}

	np = find_node(2);
	if (!np)
		return -ENODEV;
	pdev = of_find_device_by_node(np);
	of_node_put(np);
	if (!pdev)
		return -ENODEV;

	/* Nothing uses it, so it must go to sleep and take the TPU down. */
	ret = tpu_wait_state(LPB_STATE_OFF);
	for (i = 1; !ret && i <= 3; i++) {
		pr_info("tpu-smmu: wake %d\n", i);
		msleep(100);
		if (!pm_runtime_suspended(&pdev->dev)) {
			ret = -EBUSY;
			break;
		}
		ret = pm_runtime_resume_and_get(&pdev->dev);
		if (ret)
			break;
		msleep(150);
		ret = tpu_wait_state(LPB_STATE_ON);
		if (!ret) {
			int level = check_gia(0, GIA_LEVEL_MASK, GIA_LEVEL_WANT);
			int pulse = check_gia(1, GIA_PULSE_MASK, GIA_PULSE_WANT);

			cr0 = readl(smmu + SMMU_CR0);
			ack = readl(smmu + SMMU_CR0ACK);
			gerror = readl(smmu + SMMU_GERROR);
			gerrorn = readl(smmu + SMMU_GERRORN);
			pr_info("tpu-smmu: CR0 %#x, ack %#x, errors %#x, GBPA %#x\n",
				cr0, ack, gerror ^ gerrorn, readl(smmu + SMMU_GBPA));
			if (level || pulse || (cr0 & CR0_WANT) != CR0_WANT || ack != cr0 ||
			    gerror != gerrorn)
				ret = -EIO;
		}
		if (pm_runtime_put_autosuspend(&pdev->dev) < 0 && !ret)
			ret = -EIO;
		if (!ret)
			ret = tpu_wait_state(LPB_STATE_OFF);
	}

	put_device(&pdev->dev);
	return ret;
}

static int __init tpu_smmu_init(void)
{
	int ret;

	if (stage != 1 && stage != 2)
		return -EINVAL;
	if (!of_machine_is_compatible("google,lga-mustang"))
		return -ENODEV;

	lpb = ioremap(LPB_TPU_BASE, LPB_TPU_SIZE);
	gia = ioremap(GIA_BASE, GIA_SIZE);
	smmu = ioremap(SMMU_BASE, SMMU_SIZE);
	if (!lpb || !gia || !smmu) {
		ret = -ENOMEM;
		goto unmap;
	}

	pr_info("tpu-smmu: stage %d\n", stage);
	msleep(100);
	if ((readl(lpb + LPB_TPU_INT_STATUS) & LPB_STATE_MASK) != LPB_STATE_OFF) {
		pr_err("tpu-smmu: TPU is not off, doing nothing\n");
		ret = -EBUSY;
	} else {
		ret = stage == 1 ? stage_read() : stage_nodes();
		if (ret)
			pr_err("tpu-smmu: failed. Restart the phone, do not retry.\n");
	}
	pr_info("tpu-smmu: finished (%d)\n", ret);
	/* The log has the result, so loading itself always succeeds. */
	ret = 0;

unmap:
	if (lpb)
		iounmap(lpb);
	if (gia)
		iounmap(gia);
	if (smmu)
		iounmap(smmu);
	return ret;
}

static void __exit tpu_smmu_exit(void)
{
}

module_init(tpu_smmu_init);
module_exit(tpu_smmu_exit);
MODULE_DESCRIPTION("Laguna TPU IOMMU bring-up test");
MODULE_LICENSE("GPL");
