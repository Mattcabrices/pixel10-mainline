// SPDX-License-Identifier: GPL-2.0-only
/*
 * Bring-up test, not for upstream: switch on the Laguna GSA, AoC and their
 * mailbox device tree nodes at run time, so Bluetooth can be tested without
 * a new boot image. Modelled on tpu-nodes-on.c.
 *
 * step=1  GSA mailbox syscon, GSA mailbox and GSA.
 * step=2  AoC mailbox syscon, the 20 AoC mailboxes and the AoC, and add
 *         bt-wlan-reg-on-gpios (pinctrl_hsios 13, active high) and the stock
 *         board identity (google,board-id 0x70503, google,board-rev 0x10000,
 *         google,board-cfg "MT5") to the AoC.
 * step=3  Make the DA9188 virtual GPIO controller (da9188_vgpio) usable and
 *         add bt-shutdown-gpios (vgpio 19) and bt-ble-dbo-gpios (vgpio 20) to
 *         the AoC node, the two Bluetooth power lines of the stock btbcm node.
 *
 * The module stays loaded and pinned. Load it once with step=1, then write
 * the next step number to /sys/module/bt_nodes_on/parameters/step. Steps run
 * once each, in order.
 *
 * Nodes that are already on are accepted and left alone. Every node of the
 * step is checked before any node is changed. Loads only on google,lga-mustang.
 * Never loads or starts AoC firmware. Restart to undo.
 */
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <dt-bindings/gpio/gpio.h>

static int step = 1;
static int done_step;		/* last step that ran */
static bool started;
static DEFINE_MUTEX(step_lock);

MODULE_PARM_DESC(step, "1 = GSA, 2 = AoC and board identity, 3 = Bluetooth power lines; write the next number to run it");

#define HSIOS_PINCTRL	"/soc/pinctrl@3c590000"
#define WLAN_REG_ON_PIN	13
#define VGPIO_COMPAT	"google,da9188-vgpio"
#define BT_SHUTDOWN_VGPIO	19	/* stock btbcm shutdown-gpios */
#define BT_BLE_DBO_VGPIO	20	/* stock btbcm bt-ble-dbo-le-gpios */

static const struct {
	const char *path;
	int step;
	bool has_driver;	/* built in, so it must bind here */
} nodes[] = {
	{ "/soc/syscon@e000000", 1, false },
	{ "/soc/mailbox@e010000", 1, true },
	{ "/gsa", 1, true },
	{ "/soc/syscon@b490000", 2, false },
	{ "/soc/mailbox@b4a0000", 2, true },
	{ "/soc/mailbox@b4a1000", 2, true },
	{ "/soc/mailbox@b4a2000", 2, true },
	{ "/soc/mailbox@b4a3000", 2, true },
	{ "/soc/mailbox@b4a4000", 2, true },
	{ "/soc/mailbox@b4a5000", 2, true },
	{ "/soc/mailbox@b4a6000", 2, true },
	{ "/soc/mailbox@b4a7000", 2, true },
	{ "/soc/mailbox@b4a8000", 2, true },
	{ "/soc/mailbox@b4a9000", 2, true },
	{ "/soc/mailbox@b4aa000", 2, true },
	{ "/soc/mailbox@b4ab000", 2, true },
	{ "/soc/mailbox@b4ac000", 2, true },
	{ "/soc/mailbox@b4ad000", 2, true },
	{ "/soc/mailbox@b4ae000", 2, true },
	{ "/soc/mailbox@b4af000", 2, true },
	{ "/soc/mailbox@b4b0000", 2, true },
	{ "/soc/mailbox@b4b1000", 2, true },
	{ "/soc/mailbox@b4b2000", 2, true },
	{ "/soc/mailbox@b4b3000", 2, true },
	{ "/soc/aoc@9000000", 2, true },
};

#define N_NODES ARRAY_SIZE(nodes)
#define IDX_AOC (N_NODES - 1)
#define STEP_FAILED 100

/* References are kept: this lasts until restart. */
static struct device_node *nps[N_NODES];
static bool was_on[N_NODES];
static struct of_changeset change;
static struct device_node *hsios;
static u32 gpio_cells[3];
static bool add_gpio;
static struct device_node *vgpio;
static struct platform_device *vgpio_pdev;
static u32 shutdown_cells[3];
static u32 dbo_cells[3];
static bool add_bt_power;

static bool is_bound(struct platform_device *pdev)
{
	bool bound;

	device_lock(&pdev->dev);
	bound = device_is_bound(&pdev->dev);
	device_unlock(&pdev->dev);
	return bound;
}

/* 1 = on, 0 = disabled, negative = unexpected status */
static int dt_node_state(struct device_node *np)
{
	const char *status;
	int ret = of_property_read_string(np, "status", &status);

	if (ret == -EINVAL)
		return 1;	/* no status means on */
	if (ret)
		return ret;
	if (!strcmp(status, "okay") || !strcmp(status, "ok"))
		return 1;
	if (!strcmp(status, "disabled"))
		return 0;
	return -EINVAL;
}

static int check_gpio_prop(void)
{
	struct device_node *aoc = nps[IDX_AOC];
	u32 cur[3];
	int ret;

	hsios = of_find_node_by_path(HSIOS_PINCTRL);
	if (!hsios || !hsios->phandle) {
		pr_err("bt-nodes-on: %s not found\n", HSIOS_PINCTRL);
		return -ENODEV;
	}
	gpio_cells[0] = hsios->phandle;
	gpio_cells[1] = WLAN_REG_ON_PIN;
	gpio_cells[2] = GPIO_ACTIVE_HIGH;

	if (!of_property_present(aoc, "bt-wlan-reg-on-gpios")) {
		add_gpio = true;
		return 0;
	}
	ret = of_property_read_u32_array(aoc, "bt-wlan-reg-on-gpios", cur, 3);
	if (ret || memcmp(cur, gpio_cells, sizeof(cur))) {
		pr_err("bt-nodes-on: AoC already has a different bt-wlan-reg-on-gpios\n");
		return -EINVAL;
	}
	pr_info("bt-nodes-on: bt-wlan-reg-on-gpios already present, left as is\n");
	return 0;
}

/* Stock values for this phone's AoC (stock overlay "MUSTANG MP", target aoc). */
static int check_board_props(void)
{
	static const char * const names[] = {
		"google,board-id", "google,board-rev", "google,board-cfg" };
	int i;

	for (i = 0; i < ARRAY_SIZE(names); i++) {
		if (of_property_present(nps[IDX_AOC], names[i])) {
			pr_err("bt-nodes-on: AoC already has %s, doing nothing\n", names[i]);
			return -EEXIST;
		}
	}
	/* The AoC reads them only when it starts. */
	if (was_on[IDX_AOC]) {
		pr_err("bt-nodes-on: AoC already on, too late for the board ID\n");
		return -EBUSY;
	}
	return 0;
}

/*
 * Step 3: the two Bluetooth power lines. Stock bluetooth.dts, btbcm node:
 * shutdown-gpios = <&da9188_vgpio 19 0>, bt-ble-dbo-le-gpios = <&da9188_vgpio 20 0>.
 * hci_lga_aoc looks for them as "bt-shutdown-gpios" and "bt-ble-dbo-gpios" on
 * the AoC device, and uses them only with efw_pmic_ctrl=0.
 */
static int check_bt_power(void)
{
	struct device_node *aoc;
	struct platform_device *pdev;
	u32 cur[3];
	int st, ret;

	if (done_step < 2) {
		pr_err("bt-nodes-on: step 2 must run before step 3\n");
		return -EINVAL;
	}
	aoc = of_find_node_by_path("/soc/aoc@9000000");
	if (!aoc)
		return -ENODEV;
	nps[IDX_AOC] = aoc;
	if (dt_node_state(aoc) != 1) {
		pr_err("bt-nodes-on: AoC node is not on, run step 2 first\n");
		return -ENODEV;
	}

	vgpio = of_find_compatible_node(NULL, NULL, VGPIO_COMPAT);
	if (!vgpio) {
		pr_err("bt-nodes-on: no %s node\n", VGPIO_COMPAT);
		return -ENODEV;
	}
	if (!vgpio->phandle) {
		pr_err("bt-nodes-on: vgpio node has no phandle\n");
		return -ENODEV;
	}
	st = dt_node_state(vgpio);
	if (st < 0) {
		pr_err("bt-nodes-on: vgpio has an unexpected status\n");
		return st;
	}
	pdev = of_find_device_by_node(vgpio);
	if (pdev) {
		bool bound = is_bound(pdev);

		put_device(&pdev->dev);
		if (!bound) {
			pr_err("bt-nodes-on: vgpio device exists but its driver is not bound\n");
			return -ENODEV;
		}
	} else if (st == 1) {
		pr_err("bt-nodes-on: vgpio is on but has no device\n");
		return -ENODEV;
	}

	shutdown_cells[0] = vgpio->phandle;
	shutdown_cells[1] = BT_SHUTDOWN_VGPIO;
	shutdown_cells[2] = GPIO_ACTIVE_HIGH;
	dbo_cells[0] = vgpio->phandle;
	dbo_cells[1] = BT_BLE_DBO_VGPIO;
	dbo_cells[2] = GPIO_ACTIVE_HIGH;

	if (of_property_present(aoc, "bt-shutdown-gpios") ||
	    of_property_present(aoc, "bt-ble-dbo-gpios")) {
		ret = of_property_read_u32_array(aoc, "bt-shutdown-gpios", cur, 3);
		if (ret || memcmp(cur, shutdown_cells, sizeof(cur)))
			goto differ;
		ret = of_property_read_u32_array(aoc, "bt-ble-dbo-gpios", cur, 3);
		if (ret || memcmp(cur, dbo_cells, sizeof(cur)))
			goto differ;
		pr_info("bt-nodes-on: Bluetooth power line properties already present, left as is\n");
		return 0;
	}
	add_bt_power = true;
	return 0;
differ:
	pr_err("bt-nodes-on: AoC already has different Bluetooth power line properties\n");
	return -EINVAL;
}

static int apply_bt_power(void)
{
	struct platform_device *parent, *existing;
	int ret = 0;

	existing = of_find_device_by_node(vgpio);
	if (existing) {
		put_device(&existing->dev);
	} else {
		/*
		 * The vgpio node is disabled in image 17, so the PMIC MFD core
		 * skipped it at boot, and enabling it now would not create it:
		 * of_platform_notify() only creates devices below a populated
		 * bus. Create the same platform device the MFD core would.
		 */
		parent = of_find_device_by_node(vgpio->parent);
		if (!parent) {
			pr_err("bt-nodes-on: PMIC parent device not found\n");
			return -ENODEV;
		}
		vgpio_pdev = platform_device_alloc("da9188-vgpio", PLATFORM_DEVID_AUTO);
		if (!vgpio_pdev) {
			put_device(&parent->dev);
			return -ENOMEM;
		}
		vgpio_pdev->dev.parent = &parent->dev;
		device_set_node(&vgpio_pdev->dev, of_fwnode_handle(of_node_get(vgpio)));
		ret = platform_device_add(vgpio_pdev);
		put_device(&parent->dev);
		if (ret) {
			pr_err("bt-nodes-on: cannot add vgpio device: %d\n", ret);
			platform_device_put(vgpio_pdev);
			vgpio_pdev = NULL;
			return ret;
		}
		msleep(100);
		if (!is_bound(vgpio_pdev)) {
			pr_err("bt-nodes-on: vgpio driver did NOT start, not adding the properties\n");
			return -ENXIO;
		}
		pr_info("bt-nodes-on: vgpio device created, driver started\n");
	}

	if (!add_bt_power)
		return 0;
	of_changeset_init(&change);
	ret = of_changeset_add_prop_u32_array(&change, nps[IDX_AOC],
					      "bt-shutdown-gpios", shutdown_cells, 3);
	if (!ret)
		ret = of_changeset_add_prop_u32_array(&change, nps[IDX_AOC],
						      "bt-ble-dbo-gpios", dbo_cells, 3);
	if (!ret) {
		pr_info("bt-nodes-on: applying step 3\n");
		msleep(100);
		ret = of_changeset_apply(&change);
	}
	if (ret)
		pr_err("bt-nodes-on: changeset failed: %d\n", ret);
	else
		pr_info("bt-nodes-on: added bt-shutdown-gpios (vgpio %d) and bt-ble-dbo-gpios (vgpio %d)\n",
			BT_SHUTDOWN_VGPIO, BT_BLE_DBO_VGPIO);
	return ret;
}

/* Check every node of this step before changing any. */
static int validate(void)
{
	int i, st, ret;

	for (i = 0; i < N_NODES; i++) {
		if (nodes[i].step != step)
			continue;
		nps[i] = of_find_node_by_path(nodes[i].path);
		if (!nps[i]) {
			pr_err("bt-nodes-on: %s not found, doing nothing\n",
			       nodes[i].path);
			return -ENODEV;
		}
		st = dt_node_state(nps[i]);
		if (st < 0) {
			pr_err("bt-nodes-on: %s has an unexpected status, doing nothing\n",
			       nodes[i].path);
			return st;
		}
		was_on[i] = st == 1;
	}
	if (step == 2) {
		ret = check_board_props();
		if (!ret)
			ret = check_gpio_prop();
		if (ret)
			return ret;
	}
	return 0;
}

static int wait_bound(int i)
{
	struct platform_device *pdev;
	bool bound = false;
	int tries;

	pdev = of_find_device_by_node(nps[i]);
	if (!pdev) {
		pr_err("bt-nodes-on: %s has no platform device\n", nodes[i].path);
		return -ENODEV;
	}
	for (tries = 0; tries < 100 && !bound; tries++) {
		bound = is_bound(pdev);
		if (bound || !nodes[i].has_driver)
			break;
		msleep(20);
	}
	put_device(&pdev->dev);
	pr_info("bt-nodes-on: %s %s, %s\n", nodes[i].path,
		was_on[i] ? "was already on" : "switched on",
		bound ? "driver started" :
		nodes[i].has_driver ? "driver did NOT start" : "no driver expected");
	return bound || !nodes[i].has_driver ? 0 : -ENXIO;
}

static int apply(void)
{
	int i, ret = 0;

	of_changeset_init(&change);
	for (i = 0; !ret && i < N_NODES; i++) {
		if (nodes[i].step != step || was_on[i])
			continue;
		ret = of_changeset_update_prop_string(&change, nps[i], "status",
						      "okay");
	}
	if (!ret && step == 2 && add_gpio)
		ret = of_changeset_add_prop_u32_array(&change, nps[IDX_AOC],
						      "bt-wlan-reg-on-gpios",
						     gpio_cells, 3);
	if (!ret && step == 2) {
		u32 id = 0x70503, rev = 0x10000;

		ret = of_changeset_add_prop_u32_array(&change, nps[IDX_AOC],
						      "google,board-id", &id, 1);
		if (!ret)
			ret = of_changeset_add_prop_u32_array(&change, nps[IDX_AOC],
							      "google,board-rev", &rev, 1);
		if (!ret)
			ret = of_changeset_add_prop_string(&change, nps[IDX_AOC],
							   "google,board-cfg", "MT5");
	}
	if (!ret) {
		pr_info("bt-nodes-on: applying step %d\n", step);
		msleep(100);	/* let the live log leave the phone first */
		ret = of_changeset_apply(&change);
	}
	if (ret)
		pr_err("bt-nodes-on: changeset failed: %d\n", ret);
	return ret;
}

static int run_step(void)
{
	int i, ret;

	if (step == 3) {
		ret = check_bt_power();
		if (ret)
			return ret;
		return apply_bt_power();
	}

	ret = validate();
	if (ret)
		return ret;

	/* From the first change on, only a restart gets back to a clean state. */
	__module_get(THIS_MODULE);
	ret = apply();
	for (i = 0; !ret && i < N_NODES; i++) {
		if (nodes[i].step == step)
			ret = wait_bound(i);
	}
	if (ret)
		pr_err("bt-nodes-on: step %d failed (%d). Restart the phone, do not retry.\n",
		       step, ret);
	pr_info("bt-nodes-on: step %d finished (%d)\n", step, ret);
	return ret;
}

static int step_set(const char *val, const struct kernel_param *kp)
{
	int want, ret;

	ret = kstrtoint(val, 0, &want);
	if (ret)
		return ret;
	mutex_lock(&step_lock);
	if (!started) {
		step = want;
		mutex_unlock(&step_lock);
		return 0;
	}
	if (want != done_step + 1 || want > 3) {
		pr_err("bt-nodes-on: step %d requested, next is %d; doing nothing\n",
		       want, done_step + 1);
		mutex_unlock(&step_lock);
		return -EINVAL;
	}
	step = want;
	ret = run_step();
	/* After a failure no later step is accepted: restart the phone. */
	done_step = ret ? STEP_FAILED : want;
	mutex_unlock(&step_lock);
	return ret;
}

static int step_get(char *buf, const struct kernel_param *kp)
{
	return sysfs_emit(buf, "%d\n", done_step);
}

static const struct kernel_param_ops step_ops = {
	.set = step_set,
	.get = step_get,
};
module_param_cb(step, &step_ops, NULL, 0644);

static int __init bt_nodes_on_init(void)
{
	if (!of_machine_is_compatible("google,lga-mustang"))
		return -ENODEV;
	if (step != 1) {
		pr_err("bt-nodes-on: load with step=1 first\n");
		return -EINVAL;
	}
	/* From the first change on, only a restart gets back to a clean state. */
	__module_get(THIS_MODULE);
	done_step = run_step() ? STEP_FAILED : 1;
	started = true;
	/* The log has the result, so loading itself always succeeds. */
	return 0;
}
module_init(bt_nodes_on_init);
/* No exit function: the change is permanent until restart. */
MODULE_DESCRIPTION("Switch on the Laguna GSA and AoC nodes by hand for Bluetooth (test only)");
MODULE_LICENSE("GPL");
