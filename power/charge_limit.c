// SPDX-License-Identifier: GPL-2.0-only
/*
 * Stopgap, not for upstream: hold the Pixel 10 Pro XL battery near a chosen
 * level while Linux runs, with the real charger driver still disabled.
 *
 * Changes only the MODE bits of the MAX77779 charger (CHG_CNFG_00): 5 is
 * charge and power the phone, 4 is power the phone only. Values and registers
 * are those of drivers/power/supply/max77779_charger_core.c.
 *
 * Stops charging at limit, allows it again 5 points lower, and never allows
 * it outside 10 to 42 C or when the gauge cannot be read. It does not drain
 * the battery. On restart, power-off and unload the mode found at load comes
 * back, so Android starts with a normal charger.
 *
 * act=0 (default) only reads. Loads only on google,lga-mustang.
 */
#include <linux/module.h>
#include <linux/of.h>
#include <linux/power_supply.h>
#include <linux/reboot.h>
#include <linux/spmi.h>
#include <linux/workqueue.h>

#define CHG_USID	3
#define CHG_INT_OK	0xb6
#define CHG_DETAILS_01	0xb8
#define CHG_CNFG_00	0xbc
#define CHG_CNFG_02	0xbe
#define CHG_CNFG_04	0xc0
#define CHG_CNFG_09	0xc5
#define MODE_MASK	0x0f
#define MODE_BUCK	0x4
#define MODE_CHG_BUCK	0x5

static bool act;
module_param(act, bool, 0444);
MODULE_PARM_DESC(act, "1 = control charging, 0 = only read (default)");
static int limit = 60;
module_param(limit, int, 0444);
MODULE_PARM_DESC(limit, "Stop charging at this percentage, 40 to 90 (default 60)");

static struct spmi_device *chg;
static struct power_supply *gauge;
static struct delayed_work work;
static u8 found_mode;
static bool stopped;	/* charging held off */

static int rd(u16 reg, u8 *val)
{
	return spmi_ext_register_read(chg, reg, val, 1);
}

static int set_mode(u8 mode)
{
	u8 val;
	int ret = rd(CHG_CNFG_00, &val);

	if (ret)
		return ret;
	/* Any other mode belongs to someone else: leave it alone. */
	if ((val & MODE_MASK) != MODE_BUCK && (val & MODE_MASK) != MODE_CHG_BUCK)
		return -EBUSY;
	if ((val & MODE_MASK) == mode)
		return 0;
	val = (val & ~MODE_MASK) | mode;
	ret = spmi_ext_register_write(chg, CHG_CNFG_00, &val, 1);
	if (ret)
		return ret;
	ret = rd(CHG_CNFG_00, &val);
	if (ret)
		return ret;
	return (val & MODE_MASK) == mode ? 0 : -EIO;
}

static void check(struct work_struct *w)
{
	union power_supply_propval cap, temp;
	bool stop = stopped, bad;
	int ret;

	bad = power_supply_get_property(gauge, POWER_SUPPLY_PROP_CAPACITY, &cap) ||
	      power_supply_get_property(gauge, POWER_SUPPLY_PROP_TEMP, &temp);
	if (bad || temp.intval < 100 || temp.intval > 420 || cap.intval >= limit)
		stop = true;
	else if (cap.intval <= limit - 5)
		stop = false;

	/* Written every time, so a mode changed behind our back is corrected. */
	ret = set_mode(stop ? MODE_BUCK : MODE_CHG_BUCK);
	if (ret)
		pr_err_ratelimited("charge-limit: cannot set the mode: %d\n", ret);
	else if (stop != stopped)
		pr_info("charge-limit: charging %s\n", stop ? "stopped" : "allowed");
	if (!ret)
		stopped = stop;
	schedule_delayed_work(&work, msecs_to_jiffies(30000));
}

static void restore(void)
{
	int ret;

	cancel_delayed_work_sync(&work);
	ret = set_mode(found_mode);
	pr_info("charge-limit: mode %u put back (%d)\n", found_mode, ret);
}

static int on_reboot(struct notifier_block *nb, unsigned long action, void *data)
{
	restore();
	return NOTIFY_DONE;
}

static struct notifier_block reboot_nb = { .notifier_call = on_reboot };

static int __init charge_limit_init(void)
{
	static const u16 regs[] = { CHG_INT_OK, CHG_DETAILS_01, CHG_CNFG_00,
				    CHG_CNFG_02, CHG_CNFG_04, CHG_CNFG_09 };
	struct device_node *np;
	u8 val;
	int i, ret;

	if (!of_machine_is_compatible("google,lga-mustang") || limit < 40 || limit > 90)
		return -EINVAL;
	/* Two drivers must not share the charger. */
	np = of_find_compatible_node(NULL, NULL, "maxim,max77779-charger-spmi");
	if (!np || of_device_is_available(np)) {
		of_node_put(np);
		return -EBUSY;
	}
	of_node_put(np);

	gauge = power_supply_get_by_name("max77779-battery");
	if (!gauge)
		return -ENODEV;
	/* The gauge is another address of the same chip, on the same bus. */
	if (!gauge->dev.parent || !gauge->dev.parent->of_node ||
	    !of_device_is_compatible(gauge->dev.parent->of_node, "maxim,max77779-fg-spmi")) {
		ret = -ENODEV;
		goto put_gauge;
	}
	chg = spmi_device_alloc(to_spmi_device(gauge->dev.parent)->ctrl);
	if (!chg) {
		ret = -ENOMEM;
		goto put_gauge;
	}
	chg->usid = CHG_USID;

	for (i = 0; i < ARRAY_SIZE(regs); i++) {
		ret = rd(regs[i], &val);
		if (ret) {
			pr_err("charge-limit: cannot read %#x: %d\n", regs[i], ret);
			goto put_chg;
		}
		pr_info("charge-limit: register %#x = %#04x\n", regs[i], val);
		if (regs[i] == CHG_CNFG_00)
			found_mode = val & MODE_MASK;
	}
	if (!act)
		return 0;
	if (found_mode != MODE_BUCK && found_mode != MODE_CHG_BUCK) {
		pr_err("charge-limit: found mode %#x, not touching it\n", found_mode);
		ret = -EBUSY;
		goto put_chg;
	}
	stopped = found_mode == MODE_BUCK;
	INIT_DELAYED_WORK(&work, check);
	ret = register_reboot_notifier(&reboot_nb);
	if (ret)
		goto put_chg;
	pr_info("charge-limit: holding at %d %%, found mode %u\n", limit, found_mode);
	schedule_delayed_work(&work, 0);
	return 0;

put_chg:
	spmi_device_put(chg);
put_gauge:
	power_supply_put(gauge);
	return ret;
}

static void __exit charge_limit_exit(void)
{
	if (act) {
		unregister_reboot_notifier(&reboot_nb);
		restore();
	}
	spmi_device_put(chg);
	power_supply_put(gauge);
}
module_init(charge_limit_init);
module_exit(charge_limit_exit);
MODULE_DESCRIPTION("Hold the Pixel 10 Pro XL battery at a chosen level (stopgap)");
MODULE_LICENSE("GPL");
