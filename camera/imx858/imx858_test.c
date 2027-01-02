// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit test of the real imx858 driver against a fake I2C sensor, fake
 * regulators, fake clock, fake reset GPIO, and shimmed firmware (AI-written).
 */
#include <kunit/test.h>
#include <linux/clk-provider.h>
#include <linux/clkdev.h>
#include <linux/device.h>
#include <linux/gpio/driver.h>
#include <linux/gpio/machine.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/property.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/machine.h>
#include <linux/unaligned.h>
#include <media/v4l2-subdev.h>
#include "shim.h"

#define BUS			8
#define DEV_ID			"8-001a"
#define NUM_SUPPLIES		3
#define MAX_EVENTS		64
#define VALID_FW_SIZE		72

enum imx858_step {
	STEP_DVDD,
	STEP_AVDD,
	STEP_DOVDD,
	STEP_MCLK,
	STEP_RESET,
};

struct imx858_event {
	enum imx858_step step;
	bool on;
};

static const enum imx858_step expected_on_order[] = {
	STEP_DVDD,
	STEP_AVDD,
	STEP_DOVDD,
	STEP_MCLK,
	STEP_RESET,
};

static struct imx858_event events[MAX_EVENTS];
static int nevents;

static u8 regs[0x1000];
static int xfers, fail_at;		/* fail transfer number fail_at, 0 = never */
static bool supply_on[NUM_SUPPLIES];
static int fail_supply = -1;		/* supply index to fail enable, -1 = never */
static bool clk_on;
static bool fail_clk;
static int level, is_output;		/* physical reset pin: 0 = asserted, 1 = released */
static bool fail_reset_get;
static bool fail_reset_release;

static struct device *test_dev;
static struct regulator_dev *rdevs[NUM_SUPPLIES];
static struct clk_hw fake_clk_hw;
static struct clk_lookup *fake_clk_lookup;
static struct i2c_client *client;
static u8 valid_fw[VALID_FW_SIZE];

static void record_event(enum imx858_step step, bool on)
{
	if (nevents < MAX_EVENTS) {
		events[nevents].step = step;
		events[nevents].on = on;
		nevents++;
	}
}

static bool sensor_powered_on(void)
{
	return supply_on[0] && supply_on[1] && supply_on[2] &&
	       clk_on && is_output && level == 1;
}

/* -----------------------------------------------------------------------------
 * Fake I2C sensor (16-bit register address, big-endian)
 */

static int fake_xfer(struct i2c_adapter *a, struct i2c_msg *msgs, int num)
{
	u16 reg;
	int i;

	xfers++;
	/* Like the real sensor, answer only while supplies, clock and reset are up. */
	if (!sensor_powered_on() || xfers == fail_at)
		return -EIO;

	if (num == 2 && !(msgs[0].flags & I2C_M_RD) && msgs[0].len == 2 &&
	    (msgs[1].flags & I2C_M_RD)) {
		reg = ((u16)msgs[0].buf[0] << 8) | msgs[0].buf[1];
		if ((u32)reg + msgs[1].len > sizeof(regs))
			return -EIO;
		for (i = 0; i < msgs[1].len; i++)
			msgs[1].buf[i] = regs[reg + i];
		return 2;
	}

	if (num == 1 && !(msgs[0].flags & I2C_M_RD) && msgs[0].len >= 3) {
		reg = ((u16)msgs[0].buf[0] << 8) | msgs[0].buf[1];
		if ((u32)reg + (msgs[0].len - 2) > sizeof(regs))
			return -EIO;
		for (i = 0; i < msgs[0].len - 2; i++)
			regs[reg + i] = msgs[0].buf[2 + i];
		return 1;
	}

	return -EOPNOTSUPP;
}

static u32 fake_func(struct i2c_adapter *a)
{
	return I2C_FUNC_I2C;
}

static const struct i2c_algorithm algo = {
	.xfer = fake_xfer,
	.functionality = fake_func,
};

static struct i2c_adapter adap = {
	.owner = THIS_MODULE,
	.name = "fake-imx858-i2c",
	.algo = &algo,
	.nr = BUS,
};

/* -----------------------------------------------------------------------------
 * Fake regulators (dvdd, avdd, dovdd)
 */

static int fake_reg_enable(struct regulator_dev *rdev)
{
	int id = rdev_get_id(rdev);

	if (id == fail_supply)
		return -EIO;
	supply_on[id] = true;
	record_event(STEP_DVDD + id, true);
	return 0;
}

static int fake_reg_disable(struct regulator_dev *rdev)
{
	int id = rdev_get_id(rdev);

	supply_on[id] = false;
	record_event(STEP_DVDD + id, false);
	return 0;
}

static int fake_reg_is_enabled(struct regulator_dev *rdev)
{
	return supply_on[rdev_get_id(rdev)];
}

static const struct regulator_ops fake_reg_ops = {
	.enable = fake_reg_enable,
	.disable = fake_reg_disable,
	.is_enabled = fake_reg_is_enabled,
};

static const struct regulator_desc reg_descs[NUM_SUPPLIES] = {
	{
		.name = "fake-dvdd",
		.id = 0,
		.ops = &fake_reg_ops,
		.type = REGULATOR_VOLTAGE,
		.owner = THIS_MODULE,
	},
	{
		.name = "fake-avdd",
		.id = 1,
		.ops = &fake_reg_ops,
		.type = REGULATOR_VOLTAGE,
		.owner = THIS_MODULE,
	},
	{
		.name = "fake-dovdd",
		.id = 2,
		.ops = &fake_reg_ops,
		.type = REGULATOR_VOLTAGE,
		.owner = THIS_MODULE,
	},
};

static struct regulator_consumer_supply reg_consumers[NUM_SUPPLIES] = {
	{ .dev_name = DEV_ID, .supply = "dvdd" },
	{ .dev_name = DEV_ID, .supply = "avdd" },
	{ .dev_name = DEV_ID, .supply = "dovdd" },
};

static struct regulator_init_data reg_init_data[NUM_SUPPLIES] = {
	{
		.constraints.valid_ops_mask = REGULATOR_CHANGE_STATUS,
		.num_consumer_supplies = 1,
		.consumer_supplies = &reg_consumers[0],
	},
	{
		.constraints.valid_ops_mask = REGULATOR_CHANGE_STATUS,
		.num_consumer_supplies = 1,
		.consumer_supplies = &reg_consumers[1],
	},
	{
		.constraints.valid_ops_mask = REGULATOR_CHANGE_STATUS,
		.num_consumer_supplies = 1,
		.consumer_supplies = &reg_consumers[2],
	},
};

static int register_supply(int idx)
{
	struct regulator_config cfg = {
		.dev = test_dev,
		.init_data = &reg_init_data[idx],
	};

	rdevs[idx] = regulator_register(test_dev, &reg_descs[idx], &cfg);
	if (IS_ERR(rdevs[idx])) {
		int ret = PTR_ERR(rdevs[idx]);

		rdevs[idx] = NULL;
		return ret;
	}
	return 0;
}

static void unregister_supply(int idx)
{
	if (rdevs[idx]) {
		regulator_unregister(rdevs[idx]);
		rdevs[idx] = NULL;
	}
}

/* -----------------------------------------------------------------------------
 * Fake MCLK
 */

static int fake_clk_prepare(struct clk_hw *hw)
{
	if (fail_clk)
		return -EIO;
	clk_on = true;
	record_event(STEP_MCLK, true);
	return 0;
}

static void fake_clk_unprepare(struct clk_hw *hw)
{
	clk_on = false;
	record_event(STEP_MCLK, false);
}

static int fake_clk_is_prepared(struct clk_hw *hw)
{
	return clk_on;
}

static const struct clk_ops fake_clk_ops = {
	.prepare = fake_clk_prepare,
	.unprepare = fake_clk_unprepare,
	.is_prepared = fake_clk_is_prepared,
};

/* -----------------------------------------------------------------------------
 * Fake reset GPIO (active low: physical 0 = reset asserted, 1 = released)
 */

static int g_dir(struct gpio_chip *c, unsigned int o)
{
	return is_output ? 0 : 1;
}

static int g_get(struct gpio_chip *c, unsigned int o)
{
	return level;
}

static int g_set(struct gpio_chip *c, unsigned int o, int v)
{
	int nv = !!v;

	if (nv && fail_reset_release)
		return -EIO;
	if (nv != level) {
		level = nv;
		record_event(STEP_RESET, level != 0);
	}
	return 0;
}

static int g_in(struct gpio_chip *c, unsigned int o)
{
	is_output = 0;
	return 0;
}

static int g_out(struct gpio_chip *c, unsigned int o, int v)
{
	if (fail_reset_get)
		return -EIO;
	is_output = 1;
	level = !!v;
	return 0;
}

static struct gpio_chip gpio_chip = {
	.label = "fake-imx858-gpio",
	.owner = THIS_MODULE,
	.base = -1,
	.ngpio = 1,
	.can_sleep = true,
	.get_direction = g_dir,
	.get = g_get,
	.set = g_set,
	.direction_input = g_in,
	.direction_output = g_out,
};

static struct gpiod_lookup_table gpio_table = {
	.dev_id = DEV_ID,
	.table = {
		GPIO_LOOKUP("fake-imx858-gpio", 0, "reset", GPIO_ACTIVE_LOW),
		{ }
	},
};

/* -----------------------------------------------------------------------------
 * Software nodes (firmware-name + C-PHY 3-trio endpoint)
 */

static const u32 test_data_lanes[] = { 1, 2, 3 };
static const u64 test_link_freqs[] = { 1000000000ULL };

static const struct property_entry sensor_props[] = {
	PROPERTY_ENTRY_STRING("firmware-name", "sony/imx858-test.bin"),
	{ }
};

static const struct property_entry ep_props[] = {
	PROPERTY_ENTRY_U32("bus-type", 1),
	PROPERTY_ENTRY_U32_ARRAY("data-lanes", test_data_lanes),
	PROPERTY_ENTRY_U64_ARRAY("link-frequencies", test_link_freqs),
	{ }
};

static const struct software_node sensor_node = {
	.name = "camera",
	.properties = sensor_props,
};

static const struct software_node port_node = {
	.name = "port@0",
	.parent = &sensor_node,
};

static const struct software_node ep_node = {
	.name = "endpoint@0",
	.parent = &port_node,
	.properties = ep_props,
};

static const struct software_node * const swnodes[] = {
	&sensor_node,
	&port_node,
	&ep_node,
	NULL,
};

/* -----------------------------------------------------------------------------
 * Valid "OSCS" v1 firmware builder & common helpers
 */

static void build_valid_fw(u8 *buf)
{
	memset(buf, 0, VALID_FW_SIZE);

	/* Header (28 bytes) */
	put_unaligned_le32(0x5343534f, buf + 0);	/* magic "OSCS" */
	put_unaligned_le16(1, buf + 4);			/* version */
	put_unaligned_le16(1, buf + 6);			/* num_modes */
	put_unaligned_le16(0x0858, buf + 8);		/* chip_id */
	put_unaligned_le16(0, buf + 10);		/* bayer: RGGB */
	put_unaligned_le16(0, buf + 12);		/* again_min */
	put_unaligned_le16(100, buf + 14);		/* again_max (test value) */
	put_unaligned_le16(10, buf + 16);		/* exposure_margin */
	put_unaligned_le16(0, buf + 18);		/* reserved */
	put_unaligned_le32(56, buf + 20);		/* init_offset */
	put_unaligned_le32(2, buf + 24);		/* init_count */

	/* Mode 0 (28 bytes at offset 28) */
	put_unaligned_le16(1920, buf + 28);		/* width */
	put_unaligned_le16(1080, buf + 30);		/* height */
	put_unaligned_le16(2200, buf + 32);		/* line_length */
	put_unaligned_le16(1125, buf + 34);		/* frame_length */
	put_unaligned_le32(100000000, buf + 36);	/* pixel_rate */
	put_unaligned_le32(1000000000, buf + 40);	/* link_freq */
	buf[44] = 10;					/* bpp */
	buf[45] = 0;					/* binning */
	put_unaligned_le16(0, buf + 46);		/* reserved */
	put_unaligned_le32(64, buf + 48);		/* regs_offset */
	put_unaligned_le32(2, buf + 52);		/* regs_count */

	/* Init register records (2 x 4 bytes at offset 56) */
	put_unaligned_le16(0x0300, buf + 56);
	buf[58] = 0x11;
	buf[59] = 0;
	put_unaligned_le16(0x0301, buf + 60);
	buf[62] = 0x22;
	buf[63] = 0;

	/* Mode 0 register records (2 x 4 bytes at offset 64) */
	put_unaligned_le16(0x0302, buf + 64);
	buf[66] = 0x33;
	buf[67] = 0;
	put_unaligned_le16(0x0303, buf + 68);
	buf[70] = 0x44;
	buf[71] = 0;
}

static void check_all_off(struct kunit *test)
{
	int i;

	for (i = 0; i < NUM_SUPPLIES; i++)
		KUNIT_EXPECT_FALSE_MSG(test, supply_on[i],
				       "supply %d left on", i);
	KUNIT_EXPECT_FALSE_MSG(test, clk_on, "mclk left on");
	KUNIT_EXPECT_EQ_MSG(test, level, 0, "reset left released");
	KUNIT_EXPECT_EQ_MSG(test, imx858_test_fw_outstanding, 0,
			    "firmware reference leaked");
}

static void check_reverse_and_off(struct kunit *test)
{
	int k, j;

	check_all_off(test);
	KUNIT_ASSERT_EQ(test, nevents % 2, 0);
	k = nevents / 2;
	KUNIT_ASSERT_LE(test, k, (int)ARRAY_SIZE(expected_on_order));

	for (j = 0; j < k; j++) {
		KUNIT_EXPECT_TRUE_MSG(test, events[j].on,
				      "event %d expected ON", j);
		KUNIT_EXPECT_EQ_MSG(test, events[j].step, expected_on_order[j],
				    "wrong power-on order at step %d", j);
		KUNIT_EXPECT_FALSE_MSG(test, events[k + j].on,
				       "event %d expected OFF", k + j);
		KUNIT_EXPECT_EQ_MSG(test, events[k + j].step,
				    events[k - 1 - j].step,
				    "power-off step %d not exact reverse", j);
	}
}

/* Returns whether the driver bound. */
static bool start(struct kunit *test, u16 chip_id)
{
	struct i2c_board_info info = {
		I2C_BOARD_INFO("imx858", 0x1a),
		.swnode = &sensor_node,
	};

	memset(regs, 0, sizeof(regs));
	regs[0x0016] = chip_id >> 8;
	regs[0x0017] = chip_id & 0xff;
	nevents = 0;
	xfers = 0;
	is_output = 0;
	level = 0;
	imx858_test_sd = NULL;
	imx858_test_fw_outstanding = 0;

	client = i2c_new_client_device(&adap, &info);
	KUNIT_ASSERT_FALSE(test, IS_ERR(client));
	wait_for_device_probe();
	return client->dev.driver != NULL;
}

static void stop(void)
{
	i2c_unregister_device(client);
	client = NULL;
	fail_at = 0;
	fail_supply = -1;
	fail_clk = false;
	fail_reset_get = false;
	fail_reset_release = false;
	imx858_test_fail_register = false;
	imx858_test_fw_err = 0;
	imx858_test_fw_data = valid_fw;
	imx858_test_fw_size = VALID_FW_SIZE;
}

/* -----------------------------------------------------------------------------
 * Test cases
 */

static void normal_start_stop(struct kunit *test)
{
	struct v4l2_subdev_state *state;
	struct v4l2_subdev *sd;

	KUNIT_ASSERT_TRUE(test, start(test, 0x0858));
	KUNIT_ASSERT_NOT_NULL(test, imx858_test_sd);
	/* Probe powers on, identifies chip ID, then pm_runtime_idle powers off. */
	KUNIT_EXPECT_EQ(test, nevents, 10);
	check_reverse_and_off(test);

	/* Start streaming and verify on-order + MODE_SELECT=1, then stop. */
	sd = imx858_test_sd;
	nevents = 0;
	state = v4l2_subdev_lock_and_get_active_state(sd);
	KUNIT_ASSERT_EQ(test, sd->ops->pad->enable_streams(sd, state, 0, 1), 0);
	KUNIT_EXPECT_EQ(test, nevents, 5);
	KUNIT_EXPECT_TRUE(test, sensor_powered_on());
	KUNIT_EXPECT_EQ(test, regs[0x0100], 0x01);

	KUNIT_EXPECT_EQ(test, sd->ops->pad->disable_streams(sd, state, 0, 1), 0);
	v4l2_subdev_unlock_state(state);
	KUNIT_EXPECT_EQ(test, regs[0x0100], 0x00);
	KUNIT_EXPECT_EQ(test, nevents, 10);
	check_reverse_and_off(test);

	stop();
	check_all_off(test);
}

static void wrong_chip_id(struct kunit *test)
{
	KUNIT_EXPECT_FALSE(test, start(test, 0x0857));
	KUNIT_EXPECT_EQ(test, nevents, 10);
	check_reverse_and_off(test);
	stop();
}

static void every_probe_i2c_transfer(struct kunit *test)
{
	int n;

	/* Fail transfer 1, 2, 3... until probe no longer reaches it. */
	for (n = 1; n < 50; n++) {
		bool bound;

		fail_at = n;
		bound = start(test, 0x0858);
		KUNIT_EXPECT_EQ_MSG(test, nevents, 10,
				    "unexpected event count when transfer %d failed", n);
		check_reverse_and_off(test);
		if (xfers < n) {
			KUNIT_EXPECT_TRUE(test, bound);
			stop();
			break;
		}
		KUNIT_EXPECT_FALSE_MSG(test, bound,
				       "probe succeeded despite transfer %d failing", n);
		stop();
	}
	kunit_info(test, "probe uses %d I2C transfers\n", n - 1);
	KUNIT_EXPECT_GT(test, n, 1);
	KUNIT_EXPECT_LT(test, n, 50);
}

static void every_stream_i2c_transfer(struct kunit *test)
{
	struct v4l2_subdev_state *state;
	struct v4l2_subdev *sd;
	int n;

	KUNIT_ASSERT_TRUE(test, start(test, 0x0858));
	sd = imx858_test_sd;
	KUNIT_ASSERT_NOT_NULL(test, sd);

	for (n = 1; n < 50; n++) {
		int ret;

		xfers = 0;
		nevents = 0;
		fail_at = n;

		state = v4l2_subdev_lock_and_get_active_state(sd);
		ret = sd->ops->pad->enable_streams(sd, state, 0, 1);
		if (ret) {
			v4l2_subdev_unlock_state(state);
			KUNIT_EXPECT_EQ_MSG(test, nevents, 10,
					    "stream transfer %d failed without full unwind", n);
			check_reverse_and_off(test);
			continue;
		}

		/* Reached past the last transfer: streaming started cleanly. */
		fail_at = 0;
		KUNIT_EXPECT_EQ(test, sd->ops->pad->disable_streams(sd, state, 0, 1), 0);
		v4l2_subdev_unlock_state(state);
		check_reverse_and_off(test);
		break;
	}
	kunit_info(test, "enable_streams uses %d I2C transfers\n", n - 1);
	KUNIT_EXPECT_GT(test, n, 1);
	KUNIT_EXPECT_LT(test, n, 50);

	stop();
}

static void each_supply_fails(struct kunit *test)
{
	int i;

	for (i = 0; i < NUM_SUPPLIES; i++) {
		fail_supply = i;
		KUNIT_EXPECT_FALSE_MSG(test, start(test, 0x0858),
				       "probe succeeded when supply %d failed", i);
		KUNIT_EXPECT_EQ_MSG(test, nevents, 2 * i,
				    "supply %d failure unwound wrong count", i);
		check_reverse_and_off(test);
		stop();
	}
}

static void clock_fails(struct kunit *test)
{
	fail_clk = true;
	KUNIT_EXPECT_FALSE(test, start(test, 0x0858));
	KUNIT_EXPECT_EQ(test, nevents, 2 * NUM_SUPPLIES);
	check_reverse_and_off(test);
	stop();
}

static void reset_fails(struct kunit *test)
{
	/* Case 1: acquiring/configuring the reset GPIO fails during probe. */
	fail_reset_get = true;
	KUNIT_EXPECT_FALSE(test, start(test, 0x0858));
	KUNIT_EXPECT_EQ(test, nevents, 0);
	check_all_off(test);
	stop();

	/* Case 2: releasing reset fails; sensor stays in reset so ID read fails. */
	fail_reset_release = true;
	KUNIT_EXPECT_FALSE(test, start(test, 0x0858));
	KUNIT_EXPECT_EQ(test, nevents, 2 * (NUM_SUPPLIES + 1));
	check_reverse_and_off(test);
	stop();
}

static void missing_supply(struct kunit *test)
{
	int i;

	for (i = 0; i < NUM_SUPPLIES; i++) {
		unregister_supply(i);
		KUNIT_EXPECT_FALSE_MSG(test, start(test, 0x0858),
				       "probe succeeded with supply %d missing (dummy?)", i);
		KUNIT_EXPECT_EQ(test, nevents, 0);
		check_all_off(test);
		stop();
		KUNIT_ASSERT_EQ(test, register_supply(i), 0);
	}
}

static void firmware_missing(struct kunit *test)
{
	imx858_test_fw_err = -ENOENT;
	KUNIT_EXPECT_FALSE(test, start(test, 0x0858));
	KUNIT_EXPECT_EQ(test, nevents, 0);
	check_all_off(test);
	stop();
}

static void firmware_short(struct kunit *test)
{
	static const size_t bad_sizes[] = { 0, 10, 28, VALID_FW_SIZE - 1 };
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(bad_sizes); i++) {
		imx858_test_fw_data = valid_fw;
		imx858_test_fw_size = bad_sizes[i];
		KUNIT_EXPECT_FALSE_MSG(test, start(test, 0x0858),
				       "accepted short firmware of %zu bytes",
				       bad_sizes[i]);
		KUNIT_EXPECT_EQ(test, nevents, 0);
		check_all_off(test);
		stop();
	}
}

static void check_corrupt_case(struct kunit *test, const char *label,
			       const u8 *buf, size_t len)
{
	imx858_test_fw_data = buf;
	imx858_test_fw_size = len;
	KUNIT_EXPECT_FALSE_MSG(test, start(test, 0x0858),
			       "accepted corrupt firmware: %s", label);
	KUNIT_EXPECT_EQ(test, nevents, 0);
	check_all_off(test);
	stop();
}

static void firmware_corrupt(struct kunit *test)
{
	u8 buf[VALID_FW_SIZE];

	/* Bad magic */
	memcpy(buf, valid_fw, sizeof(buf));
	put_unaligned_le32(0xdeadbeef, buf + 0);
	check_corrupt_case(test, "bad magic", buf, sizeof(buf));

	/* Bad version */
	memcpy(buf, valid_fw, sizeof(buf));
	put_unaligned_le16(2, buf + 4);
	check_corrupt_case(test, "bad version", buf, sizeof(buf));

	/* Wrong chip_id in firmware header */
	memcpy(buf, valid_fw, sizeof(buf));
	put_unaligned_le16(0x0386, buf + 8);
	check_corrupt_case(test, "wrong chip_id", buf, sizeof(buf));

	/* Zero modes */
	memcpy(buf, valid_fw, sizeof(buf));
	put_unaligned_le16(0, buf + 6);
	check_corrupt_case(test, "zero modes", buf, sizeof(buf));

	/* Out-of-range bayer */
	memcpy(buf, valid_fw, sizeof(buf));
	put_unaligned_le16(4, buf + 10);
	check_corrupt_case(test, "bad bayer", buf, sizeof(buf));

	/* again_min > again_max */
	memcpy(buf, valid_fw, sizeof(buf));
	put_unaligned_le16(200, buf + 12);
	put_unaligned_le16(100, buf + 14);
	check_corrupt_case(test, "again_min > again_max", buf, sizeof(buf));

	/* Non-zero reserved field */
	memcpy(buf, valid_fw, sizeof(buf));
	put_unaligned_le16(1, buf + 18);
	check_corrupt_case(test, "nonzero header reserved", buf, sizeof(buf));

	/* Wrong bpp */
	memcpy(buf, valid_fw, sizeof(buf));
	buf[44] = 12;
	check_corrupt_case(test, "bpp != 10", buf, sizeof(buf));

	/* frame_length <= exposure_margin */
	memcpy(buf, valid_fw, sizeof(buf));
	put_unaligned_le16(1125, buf + 16);
	check_corrupt_case(test, "frame_length <= exposure_margin", buf, sizeof(buf));

	/* Forbidden MODE_SELECT (0x0100) register in firmware table */
	memcpy(buf, valid_fw, sizeof(buf));
	put_unaligned_le16(0x0100, buf + 56);
	check_corrupt_case(test, "0x0100 in init table", buf, sizeof(buf));
}

static void register_fails(struct kunit *test)
{
	imx858_test_fail_register = true;
	KUNIT_EXPECT_FALSE(test, start(test, 0x0858));
	KUNIT_EXPECT_EQ(test, nevents, 10);
	check_reverse_and_off(test);
	stop();
}

/* -----------------------------------------------------------------------------
 * Suite setup and teardown
 */

static int suite_init(struct kunit_suite *s)
{
	static const struct clk_init_data clk_init = {
		.name = "fake-imx858-mclk",
		.ops = &fake_clk_ops,
	};
	int i, ret;

	build_valid_fw(valid_fw);
	imx858_test_fw_data = valid_fw;
	imx858_test_fw_size = VALID_FW_SIZE;
	imx858_test_fw_err = 0;

	test_dev = root_device_register("imx858-test");
	if (IS_ERR(test_dev))
		return PTR_ERR(test_dev);

	ret = software_node_register_node_group(swnodes);
	if (ret)
		goto err_dev;

	for (i = 0; i < NUM_SUPPLIES; i++) {
		ret = register_supply(i);
		if (ret)
			goto err_regs;
	}

	fake_clk_hw.init = &clk_init;
	ret = clk_hw_register(test_dev, &fake_clk_hw);
	if (ret)
		goto err_regs;

	fake_clk_lookup = clkdev_hw_create(&fake_clk_hw, NULL, DEV_ID);
	if (!fake_clk_lookup) {
		ret = -ENOMEM;
		goto err_clk;
	}

	ret = gpiochip_add_data(&gpio_chip, NULL);
	if (ret)
		goto err_clkdev;

	gpiod_add_lookup_table(&gpio_table);

	ret = i2c_add_numbered_adapter(&adap);
	if (ret)
		goto err_gpio;

	return 0;

err_gpio:
	gpiod_remove_lookup_table(&gpio_table);
	gpiochip_remove(&gpio_chip);
err_clkdev:
	clkdev_drop(fake_clk_lookup);
err_clk:
	clk_hw_unregister(&fake_clk_hw);
err_regs:
	while (--i >= 0)
		unregister_supply(i);
	software_node_unregister_node_group(swnodes);
err_dev:
	root_device_unregister(test_dev);
	return ret;
}

static void suite_exit(struct kunit_suite *s)
{
	int i;

	i2c_del_adapter(&adap);
	gpiod_remove_lookup_table(&gpio_table);
	gpiochip_remove(&gpio_chip);
	clkdev_drop(fake_clk_lookup);
	clk_hw_unregister(&fake_clk_hw);
	for (i = NUM_SUPPLIES - 1; i >= 0; i--)
		unregister_supply(i);
	software_node_unregister_node_group(swnodes);
	root_device_unregister(test_dev);
}

static struct kunit_case cases[] = {
	KUNIT_CASE(normal_start_stop),
	KUNIT_CASE(wrong_chip_id),
	KUNIT_CASE(every_probe_i2c_transfer),
	KUNIT_CASE(every_stream_i2c_transfer),
	KUNIT_CASE(each_supply_fails),
	KUNIT_CASE(clock_fails),
	KUNIT_CASE(reset_fails),
	KUNIT_CASE(missing_supply),
	KUNIT_CASE(firmware_missing),
	KUNIT_CASE(firmware_short),
	KUNIT_CASE(firmware_corrupt),
	KUNIT_CASE(register_fails),
	{ }
};

static struct kunit_suite suite = {
	.name = "imx858-power",
	.suite_init = suite_init,
	.suite_exit = suite_exit,
	.test_cases = cases,
};
kunit_test_suite(suite);

MODULE_DESCRIPTION("imx858 power and failure-path KUnit test");
MODULE_LICENSE("GPL");
