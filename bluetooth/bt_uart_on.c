// SPDX-License-Identifier: GPL-2.0-only
/*
 * Bring-up test, not for upstream: Bluetooth over the direct UART (uart12),
 * without the AoC. Switches on, at run time and one step at a time:
 *
 * step=1  the DA9188 virtual GPIO controller (da9188_vgpio), which has the
 *         Bluetooth shutdown (19) and ble-dbo (20) lines.
 * step=2  status "okay" on the bluetooth child of uart12, while uart12 is
 *         still disabled. The child must be on before uart12 probes: the
 *         serial core makes a serdev controller only if the UART node has an
 *         available child at probe (drivers/tty/serdev/core.c:544, 571).
 * step=3  uart12 itself; its probe then creates the bluetooth serdev device.
 *
 * The AoC and GSA nodes are not touched. Loads only on google,lga-mustang.
 * Load once with step=1, then write 2 and 3 to
 * /sys/module/bt_uart_on/parameters/step. A failed step blocks later steps.
 * Restart to undo.
 */
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>

#define UART_PATH	"/soc/serial@3a352000"
#define BT_PATH		"/soc/serial@3a352000/bluetooth"
#define AOC_PATH	"/soc/aoc@9000000"
#define VGPIO_COMPAT	"google,da9188-vgpio"
#define STEP_FAILED	(-1)

static int step = 1;
static int done_step;
static bool started;
static bool failed;
static DEFINE_MUTEX(step_lock);

MODULE_PARM_DESC(step, "1 = vgpio, 2 = bluetooth child, 3 = uart12; write the next number to run it");

static struct of_changeset change;
static struct platform_device *vgpio_pdev;

static bool is_bound(struct device *dev)
{
	bool bound;

	device_lock(dev);
	bound = device_is_bound(dev);
	device_unlock(dev);
	return bound;
}

/* 1 = on, 0 = disabled, negative = unexpected status */
static int dt_node_state(struct device_node *np)
{
	const char *status;
	int ret = of_property_read_string(np, "status", &status);

	if (ret == -EINVAL)
		return 1;
	if (ret)
		return ret;
	if (!strcmp(status, "okay") || !strcmp(status, "ok"))
		return 1;
	if (!strcmp(status, "disabled"))
		return 0;
	return -EINVAL;
}

static int aoc_is_off(void)
{
	struct device_node *aoc = of_find_node_by_path(AOC_PATH);
	int st;

	if (!aoc)
		return 0;
	st = dt_node_state(aoc);
	of_node_put(aoc);
	if (st != 0) {
		pr_err("bt-uart-on: AoC node is not disabled; this path is only for the AoC off\n");
		return -EBUSY;
	}
	return 0;
}

static int step_vgpio(void)
{
	struct device_node *vg, *uart;
	struct platform_device *pdev, *parent;
	int ret;

	ret = aoc_is_off();
	if (ret)
		return ret;

	uart = of_find_node_by_path(UART_PATH);
	if (!uart) {
		pr_err("bt-uart-on: %s not found\n", UART_PATH);
		return -ENODEV;
	}
	ret = dt_node_state(uart);
	of_node_put(uart);
	if (ret != 0) {
		pr_err("bt-uart-on: uart12 is not disabled, doing nothing\n");
		return -EBUSY;
	}

	vg = of_find_compatible_node(NULL, NULL, VGPIO_COMPAT);
	if (!vg) {
		pr_err("bt-uart-on: no %s node\n", VGPIO_COMPAT);
		return -ENODEV;
	}
	pdev = of_find_device_by_node(vg);
	if (pdev) {
		bool bound = is_bound(&pdev->dev);

		put_device(&pdev->dev);
		of_node_put(vg);
		pr_info("bt-uart-on: vgpio device already exists, driver %s\n",
			bound ? "started" : "did NOT start");
		return bound ? 0 : -ENXIO;
	}

	parent = of_find_device_by_node(vg->parent);
	if (!parent) {
		pr_err("bt-uart-on: PMIC parent device not found\n");
		of_node_put(vg);
		return -ENODEV;
	}
	vgpio_pdev = platform_device_alloc("da9188-vgpio", PLATFORM_DEVID_AUTO);
	if (!vgpio_pdev) {
		put_device(&parent->dev);
		of_node_put(vg);
		return -ENOMEM;
	}
	vgpio_pdev->dev.parent = &parent->dev;
	device_set_node(&vgpio_pdev->dev, of_fwnode_handle(vg));
	ret = platform_device_add(vgpio_pdev);
	put_device(&parent->dev);
	if (ret) {
		pr_err("bt-uart-on: cannot add vgpio device: %d\n", ret);
		platform_device_put(vgpio_pdev);
		vgpio_pdev = NULL;
		return ret;
	}
	msleep(100);
	if (!is_bound(&vgpio_pdev->dev)) {
		pr_err("bt-uart-on: vgpio driver did NOT start\n");
		return -ENXIO;
	}
	pr_info("bt-uart-on: vgpio device created, driver started\n");
	return 0;
}

static int set_status_okay(const char *path)
{
	struct device_node *np = of_find_node_by_path(path);
	int ret;

	if (!np)
		return -ENODEV;
	of_changeset_init(&change);
	ret = of_changeset_update_prop_string(&change, np, "status", "okay");
	if (!ret) {
		pr_info("bt-uart-on: switching on %s\n", path);
		msleep(100);
		ret = of_changeset_apply(&change);
	}
	of_changeset_destroy(&change);
	of_node_put(np);
	if (ret)
		pr_err("bt-uart-on: changeset for %s failed: %d\n", path, ret);
	return ret;
}

static int step_bt_child(void)
{
	struct device_node *uart, *bt;
	int ret;

	uart = of_find_node_by_path(UART_PATH);
	bt = of_find_node_by_path(BT_PATH);
	if (!uart || !bt) {
		pr_err("bt-uart-on: uart12 or its bluetooth child not found\n");
		ret = -ENODEV;
		goto out;
	}
	if (dt_node_state(uart) != 0) {
		pr_err("bt-uart-on: uart12 already on; too late to enable its child\n");
		ret = -EBUSY;
		goto out;
	}
	if (dt_node_state(bt) == 1) {
		pr_info("bt-uart-on: bluetooth child was already on\n");
		ret = 0;
		goto out;
	}
	ret = set_status_okay(BT_PATH);
	if (!ret)
		pr_info("bt-uart-on: bluetooth child on (no device until uart12 is on)\n");
out:
	of_node_put(uart);
	of_node_put(bt);
	return ret;
}

struct find_ctx {
	const struct device_node *np;
	struct device *found;
	int depth;
};

static int find_below_cb(struct device *dev, void *data)
{
	struct find_ctx *ctx = data;
	struct find_ctx sub = { .np = ctx->np, .depth = ctx->depth + 1 };

	if (dev->of_node == ctx->np) {
		ctx->found = get_device(dev);
		return 1;
	}
	if (ctx->depth < 6) {
		device_for_each_child(dev, &sub, find_below_cb);
		if (sub.found) {
			ctx->found = sub.found;
			return 1;
		}
	}
	return 0;
}

/*
 * The bluetooth serdev device is not a direct child of the UART platform
 * device: platform device -> serial ctrl -> serial port device -> serdev
 * controller -> serdev device (serial_core.c:3185, 3321, 3329;
 * serdev/core.c:452, 498). Search the subtree. Returns a referenced device.
 */
static struct device *find_below(struct device *dev, const struct device_node *np)
{
	struct find_ctx ctx = { .np = np };

	device_for_each_child(dev, &ctx, find_below_cb);
	return ctx.found;
}

static int step_uart(void)
{
	struct device_node *uart, *bt;
	struct platform_device *pdev;
	struct device *sdev;
	int ret = 0, tries;

	uart = of_find_node_by_path(UART_PATH);
	bt = of_find_node_by_path(BT_PATH);
	if (!uart || !bt) {
		ret = -ENODEV;
		goto out;
	}
	if (dt_node_state(bt) != 1) {
		pr_err("bt-uart-on: bluetooth child is not on, run step 2 first\n");
		ret = -EINVAL;
		goto out;
	}
	if (dt_node_state(uart) == 1)
		pr_info("bt-uart-on: uart12 was already on\n");
	else
		ret = set_status_okay(UART_PATH);
	if (dt_node_state(uart) != 1 && ret)
		goto out;
	ret = 0;

	pdev = of_find_device_by_node(uart);
	if (!pdev) {
		pr_err("bt-uart-on: uart12 has no platform device\n");
		ret = -ENODEV;
		goto out;
	}
	for (tries = 0; tries < 100 && !is_bound(&pdev->dev); tries++)
		msleep(20);
	pr_info("bt-uart-on: uart12 driver %s\n",
		is_bound(&pdev->dev) ? "started" : "did NOT start");
	if (!is_bound(&pdev->dev))
		ret = -ENXIO;
	put_device(&pdev->dev);
	if (ret)
		goto out;

	for (tries = 0; tries < 100; tries++) {
		struct platform_device *up = of_find_device_by_node(uart);

		sdev = NULL;
		if (up) {
			sdev = find_below(&up->dev, bt);
			put_device(&up->dev);
		}
		if (sdev)
			break;
		msleep(20);
	}
	if (!sdev) {
		pr_err("bt-uart-on: no serdev device for the bluetooth child\n");
		ret = -ENODEV;
		goto out;
	}
	pr_info("bt-uart-on: bluetooth serdev device %s, driver %s\n",
		dev_name(sdev), is_bound(sdev) ? "bound" : "not bound (load hci_uart.ko)");
	put_device(sdev);
out:
	of_node_put(uart);
	of_node_put(bt);
	return ret;
}

static int run_step(int s)
{
	int ret;

	switch (s) {
	case 1:
		ret = step_vgpio();
		break;
	case 2:
		ret = step_bt_child();
		break;
	case 3:
		ret = step_uart();
		break;
	default:
		return -EINVAL;
	}
	if (ret) {
		failed = true;
		pr_err("bt-uart-on: step %d failed (%d). Restart the phone, do not retry.\n",
		       s, ret);
	}
	pr_info("bt-uart-on: step %d finished (%d)\n", s, ret);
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
	if (failed || want != done_step + 1 || want > 3) {
		pr_err("bt-uart-on: step %d refused (done %d%s)\n", want,
		       done_step, failed ? ", earlier step failed" : "");
		mutex_unlock(&step_lock);
		return -EINVAL;
	}
	ret = run_step(want);
	done_step = want;
	mutex_unlock(&step_lock);
	return ret;
}

static int step_get(char *buf, const struct kernel_param *kp)
{
	return failed ? sysfs_emit(buf, "%d\n", STEP_FAILED) :
			sysfs_emit(buf, "%d\n", done_step);
}

static const struct kernel_param_ops step_ops = {
	.set = step_set,
	.get = step_get,
};
module_param_cb(step, &step_ops, NULL, 0644);

static int __init bt_uart_on_init(void)
{
	if (!of_machine_is_compatible("google,lga-mustang"))
		return -ENODEV;
	if (step != 1) {
		pr_err("bt-uart-on: load with step=1 first\n");
		return -EINVAL;
	}
	__module_get(THIS_MODULE);
	run_step(1);
	done_step = 1;
	started = true;
	return 0;
}
module_init(bt_uart_on_init);

MODULE_DESCRIPTION("Switch on uart12 and its Bluetooth child by hand, without the AoC (test only)");
MODULE_LICENSE("GPL");
