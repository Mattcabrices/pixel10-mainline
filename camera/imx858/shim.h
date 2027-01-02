/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Test-only shim for imx858 KUnit tests (AI-written).
 * Feeds in-memory firmware blobs to request_firmware(), tracks firmware
 * release balance, and lets the test fail or inspect subdev registration.
 */
#include <linux/firmware.h>
#include <linux/module.h>
#include <media/v4l2-async.h>

extern const u8 *imx858_test_fw_data;
extern size_t imx858_test_fw_size;
extern int imx858_test_fw_err;
extern int imx858_test_fw_outstanding;
extern bool imx858_test_fail_register;
extern struct v4l2_subdev *imx858_test_sd;

#ifdef IMX858_SHIM_OWNER
const u8 *imx858_test_fw_data;
EXPORT_SYMBOL_GPL(imx858_test_fw_data);
size_t imx858_test_fw_size;
EXPORT_SYMBOL_GPL(imx858_test_fw_size);
int imx858_test_fw_err;
EXPORT_SYMBOL_GPL(imx858_test_fw_err);
int imx858_test_fw_outstanding;
EXPORT_SYMBOL_GPL(imx858_test_fw_outstanding);
bool imx858_test_fail_register;
EXPORT_SYMBOL_GPL(imx858_test_fail_register);
struct v4l2_subdev *imx858_test_sd;
EXPORT_SYMBOL_GPL(imx858_test_sd);

static struct firmware imx858_test_fw_obj;

static inline int
imx858_test_request_firmware(const struct firmware **fw, const char *name,
			     struct device *dev)
{
	if (imx858_test_fw_err)
		return imx858_test_fw_err;
	imx858_test_fw_obj.data = imx858_test_fw_data;
	imx858_test_fw_obj.size = imx858_test_fw_size;
	*fw = &imx858_test_fw_obj;
	imx858_test_fw_outstanding++;
	return 0;
}

static inline void
imx858_test_release_firmware(const struct firmware *fw)
{
	if (fw)
		imx858_test_fw_outstanding--;
}

static inline int
imx858_test_register_sensor(struct v4l2_subdev *sd)
{
	int ret;

	if (imx858_test_fail_register)
		return -ENOMEM;
	ret = v4l2_async_register_subdev_sensor(sd);
	if (!ret)
		imx858_test_sd = sd;
	return ret;
}

#undef request_firmware
#define request_firmware imx858_test_request_firmware
#undef release_firmware
#define release_firmware imx858_test_release_firmware
#undef v4l2_async_register_subdev_sensor
#define v4l2_async_register_subdev_sensor imx858_test_register_sensor
#endif
