// SPDX-License-Identifier: GPL-2.0-only
/*
 * Bring-up test, not for upstream: switch on the Laguna GSA, IIF and TPU
 * device tree nodes by hand, so nothing here is probed at boot.
 *
 * step=1  GSA mailbox and GSA, then ask the GSA for the TPU state (a query).
 * step=2  The same, plus the IIF and TPU nodes. Refuses unless the TPU IOMMU
 *         is already running (tpu-smmu.ko stage=2). Their drivers are loaded
 *         by hand afterwards.
 *
 * Never loads or starts TPU firmware. Restart to undo.
 */
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/gsa/gsa_tpu.h>
#include <linux/iommu.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>

static int step = 1;
module_param(step, int, 0444);
MODULE_PARM_DESC(step, "1 = GSA and a TPU state query, 2 = plus the IIF and TPU nodes");

#define TPU_SMMU	"/soc/iommu@36200000"

/* In the order they must appear: each one is used by the next. */
static const struct {
	const char *path;
	int step;
	bool has_driver;	/* built in, so it must bind here */
} nodes[] = {
	{ "/soc/syscon@e000000", 1, false },
	{ "/soc/mailbox@e010000", 1, true },
	{ "/gsa", 1, true },
	{ "/iif", 2, false },
	{ "/soc/sswrp-tpu@36000000/buenos@500000", 2, false },
};
#define IDX_GSA	2
#define IDX_TPU	4

static struct of_changeset changes[ARRAY_SIZE(nodes)];
/* References are kept: this lasts until restart. */
static struct platform_device *pdevs[ARRAY_SIZE(nodes)];

static bool is_bound(struct platform_device *pdev)
{
	bool bound;

	device_lock(&pdev->dev);
	bound = device_is_bound(&pdev->dev);
	device_unlock(&pdev->dev);
	return bound;
}

static int smmu_running(void)
{
	struct device_node *np = of_find_node_by_path(TPU_SMMU);
	struct platform_device *pdev;
	bool bound;

	if (!np)
		return -ENODEV;
	pdev = of_find_device_by_node(np);
	of_node_put(np);
	if (!pdev)
		return -ENODEV;
	bound = is_bound(pdev);
	put_device(&pdev->dev);
	return bound ? 0 : -ENODEV;
}

static int node_on(int i)
{
	struct device_node *np = of_find_node_by_path(nodes[i].path);
	bool bound = false;
	int ret, tries;

	if (!np)
		return -ENODEV;
	if (of_device_is_available(np)) {
		of_node_put(np);
		return -EBUSY;
	}

	pr_info("tpu-nodes-on: switching on %s\n", nodes[i].path);
	msleep(100);	/* let the live log leave the phone first */
	of_changeset_init(&changes[i]);
	ret = of_changeset_update_prop_string(&changes[i], np, "status", "okay");
	if (!ret)
		ret = of_changeset_apply(&changes[i]);
	if (ret)
		return ret;

	pdevs[i] = of_find_device_by_node(np);
	if (!pdevs[i])
		return -ENODEV;
	for (tries = 0; tries < 100 && !bound; tries++) {
		bound = is_bound(pdevs[i]);
		if (bound || !nodes[i].has_driver)
			break;
		msleep(20);
	}
	pr_info("tpu-nodes-on: %s %s\n", nodes[i].path,
		bound ? "driver started" :
		nodes[i].has_driver ? "driver did NOT start" : "added, no driver yet");
	return bound || !nodes[i].has_driver ? 0 : -ENXIO;
}

static int query_state(void)
{
	int ret;

	pr_info("tpu-nodes-on: asking the GSA for the TPU state\n");
	msleep(100);
	ret = gsa_send_tpu_cmd(&pdevs[IDX_GSA]->dev, GSA_TPU_GET_STATE);
	pr_info("tpu-nodes-on: GSA answered %d (0 = not loaded, 1 = loaded, 2 = running, 3 = suspended)\n",
		ret);
	if (ret < 0)
		return ret;
	return ret == GSA_TPU_STATE_INACTIVE ? 0 : -EBUSY;
}

static int check_iommu(void)
{
	struct iommu_domain *domain = iommu_get_domain_for_dev(&pdevs[IDX_TPU]->dev);

	/* Without a translating domain the TPU could reach any memory. */
	pr_info("tpu-nodes-on: TPU IOMMU domain type %#x, want paging\n",
		domain ? domain->type : 0);
	return domain && (domain->type & __IOMMU_DOMAIN_PAGING) ? 0 : -EIO;
}

static int __init tpu_nodes_on_init(void)
{
	int i, ret = 0;

	if (step < 1 || step > 2)
		return -EINVAL;
	if (!of_machine_is_compatible("google,lga-mustang"))
		return -ENODEV;
	if (step == 2 && smmu_running()) {
		pr_err("tpu-nodes-on: the TPU IOMMU is not running, doing nothing\n");
		return -ENODEV;
	}

	/* From the first change on, only a restart gets back to a clean state. */
	__module_get(THIS_MODULE);
	for (i = 0; !ret && i < ARRAY_SIZE(nodes) && nodes[i].step <= step; i++) {
		ret = node_on(i);
		if (!ret && i == IDX_GSA)
			ret = query_state();
		if (!ret && i == IDX_TPU)
			ret = check_iommu();
	}
	if (ret)
		pr_err("tpu-nodes-on: failed. Restart the phone, do not retry.\n");
	pr_info("tpu-nodes-on: finished (%d)\n", ret);
	/* The log has the result, so loading itself always succeeds. */
	return 0;
}
module_init(tpu_nodes_on_init);
/* No exit function: the change is permanent until restart. */
MODULE_DESCRIPTION("Switch on the Laguna GSA, IIF and TPU nodes by hand (test only)");
MODULE_LICENSE("GPL");
