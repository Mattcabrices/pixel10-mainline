// SPDX-License-Identifier: GPL-2.0-only
/*
 * TEST ONLY: keep the GPU block powered for about 10 seconds and log the raw
 * answers of the power chip (CPM) to "what is the GPU temperature?".
 *
 * gpu=0: needs gpu-nodes-on.ko count=1 first. The GPU's IOMMU is used to hold
 *        the power on. No GPU driver, clock change or firmware is involved.
 * gpu=1: needs the GPU driver running, and held awake by writing "on" to the
 *        GPU's power/control before the driver was loaded. This module lets it
 *        sleep again, early if there is no real temperature within 2 seconds.
 */
#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/err.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <soc/google/goog_cpm_service_ids.h>
#include <soc/google/goog_mba_cpm_iface.h>

/* Same request as drivers/thermal/google/google_lga_tmu.c */
#define MSG_GET_TEMP		0x0001
#define MSG_CMD_MASK		GENMASK(15, 0)
#define MSG_TZID_MASK		GENMASK(23, 16)
#define RESP_STATUS_MASK	GENMASK(31, 24)
#define RESP_TEMP_MASK		GENMASK(7, 0)

#define SENSOR_BIG_CPU		0
#define SENSOR_GPU		4

#define HOLD_MS			10000
#define STEP_MS			100
#define STOP_AT_C		60
#define FIRST_VALUE_MS		2000

static bool gpu;
module_param(gpu, bool, 0444);
MODULE_PARM_DESC(gpu, "hold the running GPU instead of only its power");

static struct cpm_iface_client *client;

static int ask(u8 sensor, u32 *raw)
{
	struct cpm_iface_payload req_msg = {
		.payload = {
			FIELD_PREP(MSG_CMD_MASK, MSG_GET_TEMP) |
			FIELD_PREP(MSG_TZID_MASK, sensor),
		},
	};
	struct cpm_iface_payload resp_msg = {};
	struct cpm_iface_req req = {
		.msg_type = REQUEST_MSG,
		.req_msg = &req_msg,
		.resp_msg = &resp_msg,
		.dst_id = CPM_COMMON_THERMAL_V2_SERVICE,
		.tout_ms = 1000,
	};
	int ret;

	ret = cpm_send_message(client, &req);
	memcpy(raw, resp_msg.payload, sizeof(resp_msg.payload));
	return ret;
}

static void show(const char *when, s64 ms, int ret, const u32 *raw)
{
	pr_info("gpu-temp: %s %lld ms: ret %d, raw %08x %08x %08x, status %d, value %u\n",
		when, ms, ret, raw[0], raw[1], raw[2],
		(s8)FIELD_GET(RESP_STATUS_MASK, raw[0]),
		(u32)FIELD_GET(RESP_TEMP_MASK, raw[1]));
}

/* The CPU temperature must be readable and low, or we have no heat check. */
static int cpu_is_cool(u32 *temp)
{
	u32 raw[GOOG_MBA_PAYLOAD_SIZE];
	int ret;

	ret = ask(SENSOR_BIG_CPU, raw);
	if (ret || FIELD_GET(RESP_STATUS_MASK, raw[0])) {
		show("CPU sensor failed", 0, ret, raw);
		return -EIO;
	}
	*temp = FIELD_GET(RESP_TEMP_MASK, raw[1]);
	return *temp < STOP_AT_C ? 0 : -EOVERFLOW;
}

static int run(struct device *dev)
{
	u32 raw[GOOG_MBA_PAYLOAD_SIZE], last = 0, cpu = 0;
	ktime_t start;
	s64 ms, logged = 0;
	int ret, err, good = 0, bad = 0;

	ret = cpu_is_cool(&cpu);
	if (ret)
		return ret;
	pr_info("gpu-temp: CPU %u C, GPU power %s\n", cpu,
		pm_runtime_suspended(dev) ? "off" : "on");
	if (gpu) {
		if (!pm_runtime_active(dev))
			return -EINVAL;
	} else {
		err = ask(SENSOR_GPU, raw);
		show("power off,", 0, err, raw);

		pr_info("gpu-temp: powering on\n");
		msleep(100);
		ret = pm_runtime_resume_and_get(dev);
		if (ret)
			return ret;
	}

	start = ktime_get();
	do {
		err = ask(SENSOR_GPU, raw);
		ms = ktime_ms_delta(ktime_get(), start);
		if (!err && !FIELD_GET(RESP_STATUS_MASK, raw[0]))
			good++;
		else
			bad++;

		/* Log the first answers, any change of status, and one a second. */
		if (good + bad <= 5 || (raw[0] ^ last) & RESP_STATUS_MASK ||
		    ms - logged >= 1000) {
			show("power on,", ms, err, raw);
			logged = ms;
		}
		last = raw[0];

		ret = cpu_is_cool(&cpu);
		if (ret)
			break;
		if (!err && !FIELD_GET(RESP_STATUS_MASK, raw[0]) &&
		    FIELD_GET(RESP_TEMP_MASK, raw[1]) >= STOP_AT_C) {
			ret = -EOVERFLOW;
			break;
		}
		if (gpu && !good && ms >= FIRST_VALUE_MS) {
			ret = -ENODATA;
			break;
		}
		msleep(STEP_MS);
	} while (ms < HOLD_MS);

	pr_info("gpu-temp: powering off, %d good and %d bad answers, CPU %u C\n",
		good, bad, cpu);
	if (!gpu)
		pm_runtime_put_sync_suspend(dev);
	else
		pm_runtime_allow(dev);
	msleep(500);
	pr_info("gpu-temp: %s is %s\n", dev_name(dev),
		pm_runtime_suspended(dev) ? "asleep" : "AWAKE");
	err = ask(SENSOR_GPU, raw);
	show("power off again,", 0, err, raw);
	return ret;
}

static struct platform_device *find_dev(const char *compatible, const char *name)
{
	struct platform_device *pdev;
	struct device_node *np = NULL;

	while ((np = of_find_compatible_node(np, NULL, compatible)))
		if (!strcmp(kbasename(np->full_name), name))
			break;
	if (!np)
		return NULL;
	pdev = of_find_device_by_node(np);
	of_node_put(np);
	return pdev;
}

static int __init gpu_temp_init(void)
{
	struct platform_device *hold, *tmu;
	int ret = -ENODEV;

	if (!of_machine_is_compatible("google,lga-mustang"))
		return -ENODEV;

	hold = gpu ? find_dev("google,lga-gpu", "gpu@34f00000") :
		     find_dev("arm,smmu-v3", "iommu@34c00000");
	tmu = find_dev("google,lga-tmu", "thermal-sensor");
	if (!hold || !tmu || !pm_runtime_enabled(&hold->dev)) {
		pr_err("gpu-temp: the GPU parts are not switched on\n");
		goto put;
	}

	client = cpm_iface_request_client(&tmu->dev, 0, NULL, NULL);
	if (IS_ERR(client)) {
		ret = PTR_ERR(client);
		goto put;
	}
	ret = run(&hold->dev);
	cpm_iface_free_client(client);
put:
	if (tmu)
		put_device(&tmu->dev);
	/* Whatever went wrong, never leave the GPU held awake. */
	if (hold && gpu && ret)
		pm_runtime_allow(&hold->dev);
	if (hold)
		put_device(&hold->dev);
	pr_info("gpu-temp: finished (%d)\n", ret);
	/* The log has the result. */
	return 0;
}
module_init(gpu_temp_init);

static void __exit gpu_temp_exit(void)
{
}
module_exit(gpu_temp_exit);
MODULE_DESCRIPTION("Laguna GPU temperature answer test");
MODULE_LICENSE("GPL");
