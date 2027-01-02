// SPDX-License-Identifier: GPL-2.0-only
/* KUnit test of the real rt6160 driver against a fake I2C chip and a fake GPIO. */
#include <kunit/test.h>
#include <linux/gpio/driver.h>
#include <linux/gpio/machine.h>
#include <linux/i2c.h>
#include "shim.h"

#define BUS 7
static u8 regs[8];
static int xfers, fail_at;	/* fail transfer number fail_at, 0 = never */
static bool fail_writes;
static int level, is_output;
static struct i2c_client *client;

static int fake_xfer(struct i2c_adapter *a, u16 addr, unsigned short flags, char rw,
		     u8 cmd, int size, union i2c_smbus_data *data)
{
	xfers++;
	/* Like the real chip, answer only while enabled. */
	if (!level || !is_output || xfers == fail_at || cmd >= sizeof(regs))
		return -EIO;
	if (rw == I2C_SMBUS_READ) {
		data->byte = regs[cmd];
		return 0;
	}
	if (fail_writes)
		return -EIO;
	regs[cmd] = data->byte;
	return 0;
}

static u32 fake_func(struct i2c_adapter *a)
{
	return I2C_FUNC_SMBUS_BYTE_DATA;
}

static const struct i2c_algorithm algo = { .smbus_xfer = fake_xfer, .functionality = fake_func };
static struct i2c_adapter adap = {
	.owner = THIS_MODULE, .name = "fake", .algo = &algo, .nr = BUS,
};

static int g_dir(struct gpio_chip *c, unsigned int o) { return is_output ? 0 : 1; }
static int g_get(struct gpio_chip *c, unsigned int o) { return level; }
static int g_set(struct gpio_chip *c, unsigned int o, int v) { level = !!v; return 0; }
static int g_in(struct gpio_chip *c, unsigned int o) { is_output = 0; return 0; }
static int g_out(struct gpio_chip *c, unsigned int o, int v) { level = !!v; is_output = 1; return 0; }
static struct gpio_chip chip = {
	.label = "fake-gpio", .owner = THIS_MODULE, .base = -1, .ngpio = 1, .can_sleep = true,
	.get_direction = g_dir, .get = g_get, .set = g_set,
	.direction_input = g_in, .direction_output = g_out,
};
static struct gpiod_lookup_table table = {
	.dev_id = "7-0077",
	.table = { GPIO_LOOKUP("fake-gpio", 0, "enable", GPIO_ACTIVE_HIGH), { } },
};

/* Returns whether the driver bound. */
static bool start(struct kunit *test, int out, int lvl, u8 id)
{
	struct i2c_board_info info = { I2C_BOARD_INFO("rt6160", 0x77) };

	memset(regs, 0, sizeof(regs));
	regs[3] = id;
	regs[4] = regs[5] = 0x33;
	xfers = 0;
	is_output = out;
	level = lvl;
	rt6160_test_rdev = NULL;
	client = i2c_new_client_device(&adap, &info);
	KUNIT_ASSERT_FALSE(test, IS_ERR(client));
	wait_for_device_probe();
	return client->dev.driver;
}

static void stop(void)
{
	i2c_unregister_device(client);
	fail_at = 0;
	fail_writes = false;
	rt6160_test_fail_register = false;
}

static void normal(struct kunit *test)
{
	KUNIT_EXPECT_TRUE(test, start(test, 0, 0, 0xa0));
	KUNIT_EXPECT_EQ(test, level, 1);
	stop();
}

static void wrong_id(struct kunit *test)
{
	KUNIT_EXPECT_FALSE(test, start(test, 0, 0, 0x50));
	KUNIT_EXPECT_EQ(test, level, 0);
	stop();
}

static void every_transfer(struct kunit *test)
{
	int n;

	/* Fail transfer 1, 2, 3... until startup no longer reaches it. */
	for (n = 1; n < 50; n++) {
		bool bound;

		fail_at = n;
		bound = start(test, 0, 0, 0xa0);
		if (!bound)
			KUNIT_EXPECT_EQ_MSG(test, level, 0, "left on, transfer %d failed", n);
		else
			KUNIT_EXPECT_EQ(test, level, 1);
		if (xfers < n) {
			stop();
			break;
		}
		stop();
	}
	kunit_info(test, "startup uses %d transfers\n", n - 1);
	KUNIT_EXPECT_GT(test, n, 1);
	KUNIT_EXPECT_LT(test, n, 50);
}

static void register_fails(struct kunit *test)
{
	rt6160_test_fail_register = true;
	KUNIT_EXPECT_FALSE(test, start(test, 0, 0, 0xa0));
	KUNIT_EXPECT_EQ(test, level, 0);
	stop();
}

static void already_on(struct kunit *test)
{
	/* The bootloader had it on: a failed startup must not cut it. */
	KUNIT_EXPECT_FALSE(test, start(test, 1, 1, 0x50));
	KUNIT_EXPECT_EQ(test, level, 1);
	stop();
}

static void enable_fails(struct kunit *test)
{
	const struct regulator_ops *ops;
	struct regulator_dev *r;

	KUNIT_ASSERT_TRUE(test, start(test, 0, 0, 0xa0));
	r = rt6160_test_rdev;
	ops = r->desc->ops;
	KUNIT_ASSERT_EQ(test, ops->disable(r), 0);
	KUNIT_EXPECT_EQ(test, level, 0);
	KUNIT_ASSERT_EQ(test, ops->set_voltage_sel(r, 47), 0);	/* 3.2 V, cached */
	fail_writes = true;
	KUNIT_EXPECT_NE(test, ops->enable(r), 0);
	KUNIT_EXPECT_EQ(test, level, 0);
	KUNIT_EXPECT_EQ(test, ops->is_enabled(r), 0);
	/* A retry must still deliver the setting. */
	fail_writes = false;
	KUNIT_EXPECT_EQ(test, ops->enable(r), 0);
	KUNIT_EXPECT_EQ(test, level, 1);
	KUNIT_EXPECT_EQ(test, regs[5] & 0x7f, 47);
	stop();
}

static int suite_init(struct kunit_suite *s)
{
	int ret = gpiochip_add_data(&chip, NULL);

	if (ret)
		return ret;
	gpiod_add_lookup_table(&table);
	ret = i2c_add_numbered_adapter(&adap);
	if (ret) {
		gpiod_remove_lookup_table(&table);
		gpiochip_remove(&chip);
	}
	return ret;
}

static void suite_exit(struct kunit_suite *s)
{
	i2c_del_adapter(&adap);
	gpiod_remove_lookup_table(&table);
	gpiochip_remove(&chip);
}

static struct kunit_case cases[] = {
	KUNIT_CASE(normal), KUNIT_CASE(wrong_id), KUNIT_CASE(every_transfer),
	KUNIT_CASE(register_fails), KUNIT_CASE(already_on), KUNIT_CASE(enable_fails), { }
};
static struct kunit_suite suite = {
	.name = "rt6160-power", .suite_init = suite_init, .suite_exit = suite_exit, .test_cases = cases,
};
kunit_test_suite(suite);
MODULE_DESCRIPTION("rt6160 power test");
MODULE_LICENSE("GPL");
