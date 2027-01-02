// SPDX-License-Identifier: GPL-2.0-only
/*
 * Sony IMX858 image sensor driver (AI-written)
 *
 * The IMX858 is a Sony Bayer CMOS sensor with a 16-bit-address, 8-bit-value
 * CCS-style register map over I2C and a MIPI CSI-2 C-PHY output.
 *
 * Sensor initialisation and readout-mode register tables are not public;
 * they are loaded at probe time from a version-1 "OSCS" firmware file named
 * by the device tree's firmware-name property.
 */

#include <linux/build_bug.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/firmware.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/limits.h>
#include <linux/math.h>
#include <linux/minmax.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pm_runtime.h>
#include <linux/property.h>
#include <linux/regulator/consumer.h>
#include <linux/types.h>
#include <linux/unaligned.h>

#include <media/v4l2-cci.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-event.h>
#include <media/v4l2-fwnode.h>
#include <media/v4l2-mediabus.h>

/* Chip ID: read as two single-byte registers (high then low) */
#define IMX858_REG_CHIP_ID_HIGH		CCI_REG8(0x0016)
#define IMX858_REG_CHIP_ID_LOW		CCI_REG8(0x0017)
#define IMX858_CHIP_ID			0x0858

/* Standard CCS-style control registers */
#define IMX858_REG_MODE_SELECT		CCI_REG8(0x0100)
#define IMX858_MODE_STANDBY		0x00
#define IMX858_MODE_STREAMING		0x01

#define IMX858_REG_EXPOSURE		CCI_REG16(0x0202)
#define IMX858_EXPOSURE_MIN		1

#define IMX858_REG_ANALOG_GAIN		CCI_REG16(0x0204)

#define IMX858_REG_FRAME_LENGTH		CCI_REG16(0x0340)
#define IMX858_FLL_MAX			0xffff

/* Firmware file format ("OSCS" version 1, little-endian) */
#define IMX858_FW_MAGIC			0x5343534f	/* "OSCS" */
#define IMX858_FW_VERSION		1
#define IMX858_MAX_MODES		16
#define IMX858_MAX_REGS			4096

/*
 * Conservative power-sequencing delays inferred from imx386/imx355;
 * exact IMX858 datasheet minimums are unknown.
 */
#define IMX858_SUPPLY_DELAY_US		1000
#define IMX858_MCLK_DELAY_US		1000
#define IMX858_RESET_DELAY_US		10000

struct imx858_fw_header {
	__le32 magic;
	__le16 version;
	__le16 num_modes;
	__le16 chip_id;
	__le16 bayer;		/* 0 RGGB, 1 GRBG, 2 GBRG, 3 BGGR */
	__le16 again_min;
	__le16 again_max;
	__le16 exposure_margin;	/* lines below frame length */
	__le16 reserved;
	__le32 init_offset;	/* byte offset to init register records */
	__le32 init_count;	/* number of 4-byte register records */
} __packed;
static_assert(sizeof(struct imx858_fw_header) == 28);

struct imx858_fw_mode {
	__le16 width;
	__le16 height;
	__le16 line_length;	/* pixel clocks */
	__le16 frame_length;	/* default, lines */
	__le32 pixel_rate;	/* pixels/s */
	__le32 link_freq;	/* Hz (half C-PHY symbol rate per trio) */
	u8 bpp;			/* 10 */
	u8 binning;		/* informative */
	__le16 reserved;
	__le32 regs_offset;	/* byte offset to mode register records */
	__le32 regs_count;	/* number of 4-byte register records */
} __packed;
static_assert(sizeof(struct imx858_fw_mode) == 28);

struct imx858_reg {
	u16 addr;
	u8 val;
	u8 delay_ms;
};

struct imx858_mode {
	u32 width;
	u32 height;
	u32 line_length;
	u32 frame_length;
	u64 pixel_rate;
	s64 link_freq;
	struct v4l2_rect crop;	/* analogue crop in pixel-array coordinates */
	const struct imx858_reg *regs;
	unsigned int num_regs;
};

/*
 * Sensor power rails, enabled in array order and disabled in exact reverse
 * order. The interface (I/O) supply is raised last and dropped first so an
 * unpowered core never sees a live I/O rail.
 *
 * Board-level shared camera rails that are not pins of the IMX858 itself
 * (such as upstream PMIC bucks or shared rear-camera rails on a shared-I/O
 * board) belong in the regulator hierarchy or a platform power domain rather
 * than in this sensor's supply list.
 */
static const char * const imx858_supply_names[] = {
	"dvdd",
	"avdd",
	"dovdd",
};

#define IMX858_NUM_SUPPLIES		ARRAY_SIZE(imx858_supply_names)

static const u32 imx858_mbus_codes[] = {
	MEDIA_BUS_FMT_SRGGB10_1X10,
	MEDIA_BUS_FMT_SGRBG10_1X10,
	MEDIA_BUS_FMT_SGBRG10_1X10,
	MEDIA_BUS_FMT_SBGGR10_1X10,
};

struct imx858 {
	struct device *dev;
	struct regmap *regmap;
	struct v4l2_subdev sd;
	struct media_pad pad;

	struct clk *mclk;
	struct gpio_desc *reset;
	struct regulator *supplies[IMX858_NUM_SUPPLIES];

	struct v4l2_ctrl_handler ctrls;
	struct v4l2_ctrl *link_freq;
	struct v4l2_ctrl *pixel_rate;
	struct v4l2_ctrl *vblank;
	struct v4l2_ctrl *hblank;
	struct v4l2_ctrl *exposure;

	u32 code;
	u16 again_min;
	u16 again_max;
	u16 exposure_margin;
	const struct imx858_reg *init_regs;
	unsigned int num_init_regs;
	struct imx858_mode modes[IMX858_MAX_MODES];
	unsigned int num_modes;
	const struct imx858_mode *mode;
	struct v4l2_rect native;
	s64 link_freqs[IMX858_MAX_MODES];
	unsigned int num_link_freqs;
};

static inline struct imx858 *to_imx858(struct v4l2_subdev *sd)
{
	return container_of(sd, struct imx858, sd);
}

/* -----------------------------------------------------------------------------
 * Firmware parsing
 */

static int imx858_parse_regs(struct imx858 *s, const struct firmware *fw,
			     size_t data_start, u32 offset, u32 count,
			     const struct imx858_reg **regs)
{
	struct imx858_reg *out;
	const u8 *p;
	u32 i;

	if (!count || count > IMX858_MAX_REGS ||
	    offset < data_start || offset > fw->size ||
	    (size_t)count * 4 > fw->size - offset)
		return -EINVAL;

	out = devm_kcalloc(s->dev, count, sizeof(*out), GFP_KERNEL);
	if (!out)
		return -ENOMEM;

	p = fw->data + offset;
	for (i = 0; i < count; i++, p += 4) {
		out[i].addr = get_unaligned_le16(p);
		out[i].val = p[2];
		out[i].delay_ms = p[3];
		/* Never allow the firmware table to start streaming itself */
		if (out[i].addr == 0x0100)
			return -EINVAL;
	}

	*regs = out;

	return 0;
}

/*
 * Derive each mode's analogue crop from the CCS address registers in its
 * register list (0x0344..0x034b, big-endian 16-bit pairs). Fall back to
 * (0, 0, width, height) if the list does not write all four coordinates.
 */
static void imx858_mode_crop(struct imx858_mode *mode)
{
	u16 addr[4] = { };
	bool seen_hi[4] = { };
	bool seen_lo[4] = { };
	unsigned int i;

	for (i = 0; i < mode->num_regs; i++) {
		u16 a = mode->regs[i].addr;
		unsigned int r;

		if (a < 0x0344 || a > 0x034b)
			continue;
		r = (a - 0x0344) / 2;
		if (a & 1) {
			addr[r] = (addr[r] & 0xff00) | mode->regs[i].val;
			seen_lo[r] = true;
		} else {
			addr[r] = (addr[r] & 0x00ff) | ((u16)mode->regs[i].val << 8);
			seen_hi[r] = true;
		}
	}

	if (seen_hi[0] && seen_lo[0] && seen_hi[1] && seen_lo[1] &&
	    seen_hi[2] && seen_lo[2] && seen_hi[3] && seen_lo[3] &&
	    addr[2] > addr[0] && addr[3] > addr[1]) {
		mode->crop.left = addr[0];
		mode->crop.top = addr[1];
		mode->crop.width = addr[2] - addr[0] + 1;
		mode->crop.height = addr[3] - addr[1] + 1;
	} else {
		mode->crop = (struct v4l2_rect){
			.left = 0,
			.top = 0,
			.width = mode->width,
			.height = mode->height,
		};
	}
}

static int imx858_load_firmware(struct imx858 *s)
{
	const struct imx858_fw_header *h;
	const struct firmware *fw;
	const char *name;
	size_t data_start;
	unsigned int i;
	u16 bayer;
	int ret;

	ret = device_property_read_string(s->dev, "firmware-name", &name);
	if (ret)
		return dev_err_probe(s->dev, ret, "missing firmware-name\n");

	ret = request_firmware(&fw, name, s->dev);
	if (ret)
		return dev_err_probe(s->dev, ret,
				     "failed to load firmware %s\n", name);

	if (fw->size < sizeof(*h)) {
		ret = -EINVAL;
		goto err_bad;
	}

	h = (const struct imx858_fw_header *)fw->data;
	if (le32_to_cpu(h->magic) != IMX858_FW_MAGIC ||
	    le16_to_cpu(h->version) != IMX858_FW_VERSION ||
	    le16_to_cpu(h->chip_id) != IMX858_CHIP_ID ||
	    le16_to_cpu(h->reserved) != 0) {
		ret = -EINVAL;
		goto err_bad;
	}

	s->num_modes = le16_to_cpu(h->num_modes);
	if (!s->num_modes || s->num_modes > IMX858_MAX_MODES) {
		ret = -EINVAL;
		goto err_bad;
	}

	data_start = sizeof(*h) +
		     (size_t)s->num_modes * sizeof(struct imx858_fw_mode);
	if (data_start > fw->size) {
		ret = -EINVAL;
		goto err_bad;
	}

	bayer = le16_to_cpu(h->bayer);
	if (bayer >= ARRAY_SIZE(imx858_mbus_codes)) {
		ret = -EINVAL;
		goto err_bad;
	}
	s->code = imx858_mbus_codes[bayer];

	/*
	 * Read analogue gain limits from the firmware header rather than
	 * hardcoding an unverified IMX858 maximum.
	 */
	s->again_min = le16_to_cpu(h->again_min);
	s->again_max = le16_to_cpu(h->again_max);
	if (s->again_min > s->again_max) {
		ret = -EINVAL;
		goto err_bad;
	}
	s->exposure_margin = le16_to_cpu(h->exposure_margin);

	s->num_init_regs = le32_to_cpu(h->init_count);
	ret = imx858_parse_regs(s, fw, data_start,
				le32_to_cpu(h->init_offset),
				s->num_init_regs, &s->init_regs);
	if (ret)
		goto err_bad;

	for (i = 0; i < s->num_modes; i++) {
		const struct imx858_fw_mode *m =
			(const struct imx858_fw_mode *)(fw->data + sizeof(*h)) + i;
		struct imx858_mode *mode = &s->modes[i];

		if (m->bpp != 10 || le16_to_cpu(m->reserved) != 0) {
			ret = -EINVAL;
			goto err_bad;
		}

		mode->width = le16_to_cpu(m->width);
		mode->height = le16_to_cpu(m->height);
		mode->line_length = le16_to_cpu(m->line_length);
		mode->frame_length = le16_to_cpu(m->frame_length);
		mode->pixel_rate = le32_to_cpu(m->pixel_rate);
		mode->link_freq = le32_to_cpu(m->link_freq);
		mode->num_regs = le32_to_cpu(m->regs_count);

		if (!mode->width || !mode->height ||
		    mode->line_length < mode->width ||
		    mode->frame_length < mode->height ||
		    mode->frame_length <= s->exposure_margin ||
		    !mode->pixel_rate || !mode->link_freq) {
			ret = -EINVAL;
			goto err_bad;
		}

		ret = imx858_parse_regs(s, fw, data_start,
					le32_to_cpu(m->regs_offset),
					mode->num_regs, &mode->regs);
		if (ret)
			goto err_bad;

		imx858_mode_crop(mode);
		s->native.width = max_t(u32, s->native.width,
					mode->crop.left + mode->crop.width);
		s->native.height = max_t(u32, s->native.height,
					 mode->crop.top + mode->crop.height);
	}

	release_firmware(fw);
	return 0;

err_bad:
	if (ret == -EINVAL)
		dev_err(s->dev, "%s: invalid IMX858 firmware file\n", name);
	release_firmware(fw);
	return ret;
}

static int imx858_parse_endpoint(struct imx858 *s)
{
	struct v4l2_fwnode_endpoint bus = {
		.bus_type = V4L2_MBUS_CSI2_CPHY,
	};
	struct fwnode_handle *ep;
	unsigned int i, j;
	int ret;

	ep = fwnode_graph_get_next_endpoint(dev_fwnode(s->dev), NULL);
	if (!ep)
		return dev_err_probe(s->dev, -ENXIO, "no endpoint\n");

	ret = v4l2_fwnode_endpoint_alloc_parse(ep, &bus);
	fwnode_handle_put(ep);
	if (ret)
		return dev_err_probe(s->dev, ret, "failed to parse endpoint\n");

	if (bus.bus.mipi_csi2.num_data_lanes != 3) {
		dev_err(s->dev, "expected 3 C-PHY trios, got %u\n",
			bus.bus.mipi_csi2.num_data_lanes);
		v4l2_fwnode_endpoint_free(&bus);
		return -EINVAL;
	}

	if (!bus.nr_of_link_frequencies) {
		dev_err(s->dev, "no link-frequencies in endpoint\n");
		v4l2_fwnode_endpoint_free(&bus);
		return -EINVAL;
	}

	/* Only expose modes whose link frequency is listed in the DT */
	for (i = 0; i < s->num_modes; i++) {
		for (j = 0; j < bus.nr_of_link_frequencies; j++)
			if (bus.link_frequencies[j] == s->modes[i].link_freq)
				break;
		if (j == bus.nr_of_link_frequencies) {
			dev_warn(s->dev,
				 "mode %ux%u: link frequency %lld Hz not in DT, dropped\n",
				 s->modes[i].width, s->modes[i].height,
				 s->modes[i].link_freq);
			s->modes[i].width = 0;
			continue;
		}

		for (j = 0; j < s->num_link_freqs; j++)
			if (s->link_freqs[j] == s->modes[i].link_freq)
				break;
		if (j == s->num_link_freqs)
			s->link_freqs[s->num_link_freqs++] = s->modes[i].link_freq;
	}

	v4l2_fwnode_endpoint_free(&bus);

	if (!s->num_link_freqs)
		return dev_err_probe(s->dev, -EINVAL, "no usable mode\n");

	return 0;
}

static const struct imx858_mode *imx858_find_mode(struct imx858 *s,
						  u32 width, u32 height)
{
	const struct imx858_mode *best = NULL;
	u32 best_dist = U32_MAX;
	unsigned int i;

	for (i = 0; i < s->num_modes; i++) {
		const struct imx858_mode *m = &s->modes[i];
		u32 dist;

		if (!m->width)
			continue;
		dist = abs((int)m->width - (int)width) +
		       abs((int)m->height - (int)height);
		if (dist < best_dist) {
			best = m;
			best_dist = dist;
		}
	}

	return best;
}

static unsigned int imx858_link_freq_index(struct imx858 *s, s64 freq)
{
	unsigned int i;

	for (i = 0; i < s->num_link_freqs; i++)
		if (s->link_freqs[i] == freq)
			return i;

	return 0;
}

/* -----------------------------------------------------------------------------
 * Power management
 */

static int imx858_power_on(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct imx858 *s = to_imx858(sd);
	int i, ret;

	gpiod_set_value_cansleep(s->reset, 1);

	for (i = 0; i < IMX858_NUM_SUPPLIES; i++) {
		ret = regulator_enable(s->supplies[i]);
		if (ret)
			goto err_supplies;
	}
	fsleep(IMX858_SUPPLY_DELAY_US);

	ret = clk_prepare_enable(s->mclk);
	if (ret)
		goto err_supplies;
	fsleep(IMX858_MCLK_DELAY_US);

	gpiod_set_value_cansleep(s->reset, 0);
	fsleep(IMX858_RESET_DELAY_US);

	return 0;

err_supplies:
	while (--i >= 0)
		regulator_disable(s->supplies[i]);
	return ret;
}

static int imx858_power_off(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct imx858 *s = to_imx858(sd);
	int i;

	gpiod_set_value_cansleep(s->reset, 1);
	fsleep(IMX858_MCLK_DELAY_US);

	clk_disable_unprepare(s->mclk);
	fsleep(IMX858_SUPPLY_DELAY_US);

	for (i = IMX858_NUM_SUPPLIES - 1; i >= 0; i--)
		regulator_disable(s->supplies[i]);

	return 0;
}

/* -----------------------------------------------------------------------------
 * V4L2 controls
 */

static int imx858_set_ctrl(struct v4l2_ctrl *ctrl)
{
	struct imx858 *s = container_of(ctrl->handler, struct imx858, ctrls);
	int ret = 0;

	if (ctrl->id == V4L2_CID_VBLANK) {
		s64 max = (s64)s->mode->height + ctrl->val - s->exposure_margin;

		__v4l2_ctrl_modify_range(s->exposure, s->exposure->minimum, max,
					 s->exposure->step,
					 min_t(s64, s->exposure->val, max));
	}

	/*
	 * Only write registers while powered on. Also covers probe before
	 * runtime PM is enabled (get_if_in_use returns -EINVAL).
	 */
	if (pm_runtime_get_if_in_use(s->dev) <= 0)
		return 0;

	switch (ctrl->id) {
	case V4L2_CID_EXPOSURE:
		cci_write(s->regmap, IMX858_REG_EXPOSURE, ctrl->val, &ret);
		break;
	case V4L2_CID_ANALOGUE_GAIN:
		cci_write(s->regmap, IMX858_REG_ANALOG_GAIN, ctrl->val, &ret);
		break;
	case V4L2_CID_VBLANK:
		cci_write(s->regmap, IMX858_REG_FRAME_LENGTH,
			  s->mode->height + ctrl->val, &ret);
		break;
	default:
		ret = -EINVAL;
		break;
	}

	pm_runtime_put(s->dev);

	return ret;
}

static const struct v4l2_ctrl_ops imx858_ctrl_ops = {
	.s_ctrl = imx858_set_ctrl,
};

static void imx858_update_mode_ctrls(struct imx858 *s)
{
	const struct imx858_mode *m = s->mode;
	u32 hblank = m->line_length - m->width;
	u32 vblank = m->frame_length - m->height;
	u32 exp_max = m->frame_length - s->exposure_margin;

	__v4l2_ctrl_s_ctrl(s->link_freq,
			   imx858_link_freq_index(s, m->link_freq));
	__v4l2_ctrl_s_ctrl_int64(s->pixel_rate, m->pixel_rate);
	__v4l2_ctrl_modify_range(s->hblank, hblank, hblank, 1, hblank);
	__v4l2_ctrl_modify_range(s->vblank, vblank,
				 IMX858_FLL_MAX - m->height, 1, vblank);
	__v4l2_ctrl_s_ctrl(s->vblank, vblank);
	__v4l2_ctrl_modify_range(s->exposure, IMX858_EXPOSURE_MIN, exp_max,
				 1, exp_max);
	__v4l2_ctrl_s_ctrl(s->exposure, exp_max);
}

static int imx858_init_controls(struct imx858 *s)
{
	struct v4l2_fwnode_device_properties props;
	struct v4l2_ctrl_handler *hdl = &s->ctrls;
	const struct imx858_mode *m = s->mode;
	u32 hblank = m->line_length - m->width;
	u32 vblank = m->frame_length - m->height;
	u32 exp_max = m->frame_length - s->exposure_margin;
	int ret;

	ret = v4l2_ctrl_handler_init(hdl, 8);
	if (ret)
		return ret;

	s->link_freq = v4l2_ctrl_new_int_menu(hdl, NULL,
					      V4L2_CID_LINK_FREQ,
					      s->num_link_freqs - 1, 0,
					      s->link_freqs);
	if (s->link_freq)
		s->link_freq->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	s->pixel_rate = v4l2_ctrl_new_std(hdl, NULL,
					  V4L2_CID_PIXEL_RATE, 1, U32_MAX, 1,
					  m->pixel_rate);
	if (s->pixel_rate)
		s->pixel_rate->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	s->hblank = v4l2_ctrl_new_std(hdl, NULL, V4L2_CID_HBLANK,
				      hblank, hblank, 1, hblank);
	if (s->hblank)
		s->hblank->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	s->vblank = v4l2_ctrl_new_std(hdl, &imx858_ctrl_ops, V4L2_CID_VBLANK,
				      vblank, IMX858_FLL_MAX - m->height, 1,
				      vblank);

	s->exposure = v4l2_ctrl_new_std(hdl, &imx858_ctrl_ops,
					V4L2_CID_EXPOSURE, IMX858_EXPOSURE_MIN,
					exp_max, 1, exp_max);

	v4l2_ctrl_new_std(hdl, &imx858_ctrl_ops, V4L2_CID_ANALOGUE_GAIN,
			  s->again_min, s->again_max, 1, s->again_min);

	if (hdl->error) {
		ret = hdl->error;
		goto err_free;
	}

	ret = v4l2_fwnode_device_parse(s->dev, &props);
	if (ret)
		goto err_free;

	ret = v4l2_ctrl_new_fwnode_properties(hdl, &imx858_ctrl_ops, &props);
	if (ret)
		goto err_free;

	mutex_lock(hdl->lock);
	imx858_update_mode_ctrls(s);
	mutex_unlock(hdl->lock);
	s->sd.ctrl_handler = hdl;

	return 0;

err_free:
	v4l2_ctrl_handler_free(hdl);
	return ret;
}

/* -----------------------------------------------------------------------------
 * V4L2 subdev operations
 */

static int imx858_write_table(struct imx858 *s, const struct imx858_reg *regs,
			      unsigned int n)
{
	unsigned int i;
	int ret = 0;

	for (i = 0; i < n && !ret; i++) {
		cci_write(s->regmap, CCI_REG8(regs[i].addr), regs[i].val, &ret);
		if (!ret && regs[i].delay_ms)
			msleep(regs[i].delay_ms);
	}

	return ret;
}

static int imx858_enable_streams(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *state, u32 pad,
				 u64 streams_mask)
{
	struct imx858 *s = to_imx858(sd);
	int ret;

	ret = pm_runtime_resume_and_get(s->dev);
	if (ret)
		return ret;

	ret = imx858_write_table(s, s->init_regs, s->num_init_regs);
	if (!ret)
		ret = imx858_write_table(s, s->mode->regs, s->mode->num_regs);
	if (!ret)
		ret = __v4l2_ctrl_handler_setup(&s->ctrls);
	if (!ret)
		ret = cci_write(s->regmap, IMX858_REG_MODE_SELECT,
				IMX858_MODE_STREAMING, NULL);
	if (ret) {
		pm_runtime_put_sync(s->dev);
		return ret;
	}

	return 0;
}

static int imx858_disable_streams(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *state, u32 pad,
				  u64 streams_mask)
{
	struct imx858 *s = to_imx858(sd);
	int ret;

	ret = cci_write(s->regmap, IMX858_REG_MODE_SELECT,
			IMX858_MODE_STANDBY, NULL);
	pm_runtime_put_sync(s->dev);

	return ret;
}

static void imx858_fill_fmt(struct imx858 *s, const struct imx858_mode *m,
			    struct v4l2_mbus_framefmt *fmt)
{
	fmt->code = s->code;
	fmt->width = m->width;
	fmt->height = m->height;
	fmt->field = V4L2_FIELD_NONE;
	fmt->colorspace = V4L2_COLORSPACE_RAW;
	fmt->ycbcr_enc = V4L2_YCBCR_ENC_601;
	fmt->quantization = V4L2_QUANTIZATION_FULL_RANGE;
	fmt->xfer_func = V4L2_XFER_FUNC_NONE;
}

static int imx858_enum_mbus_code(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *state,
				 struct v4l2_subdev_mbus_code_enum *code)
{
	if (code->index)
		return -EINVAL;

	code->code = to_imx858(sd)->code;

	return 0;
}

static int imx858_enum_frame_size(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *state,
				  struct v4l2_subdev_frame_size_enum *fse)
{
	struct imx858 *s = to_imx858(sd);
	unsigned int i, n = 0;

	if (fse->code != s->code)
		return -EINVAL;

	for (i = 0; i < s->num_modes; i++) {
		if (!s->modes[i].width)
			continue;
		if (n++ == fse->index) {
			fse->min_width = s->modes[i].width;
			fse->max_width = s->modes[i].width;
			fse->min_height = s->modes[i].height;
			fse->max_height = s->modes[i].height;
			return 0;
		}
	}

	return -EINVAL;
}

static int imx858_set_fmt(struct v4l2_subdev *sd,
			  const struct v4l2_subdev_client_info *ci,
			  struct v4l2_subdev_state *state,
			  struct v4l2_subdev_format *sdf)
{
	struct imx858 *s = to_imx858(sd);
	const struct imx858_mode *m;

	if (sdf->which == V4L2_SUBDEV_FORMAT_ACTIVE &&
	    v4l2_subdev_is_streaming(sd))
		return -EBUSY;

	m = imx858_find_mode(s, sdf->format.width, sdf->format.height);
	if (!m)
		return -EINVAL;

	imx858_fill_fmt(s, m, &sdf->format);
	*v4l2_subdev_state_get_format(state, 0) = sdf->format;

	if (sdf->which == V4L2_SUBDEV_FORMAT_ACTIVE) {
		s->mode = m;
		imx858_update_mode_ctrls(s);
	}

	return 0;
}

static int imx858_get_selection(struct v4l2_subdev *sd,
				const struct v4l2_subdev_client_info *ci,
				struct v4l2_subdev_state *state,
				struct v4l2_subdev_selection *sel)
{
	struct imx858 *s = to_imx858(sd);
	const struct v4l2_mbus_framefmt *fmt;
	const struct imx858_mode *m;

	if (sel->pad)
		return -EINVAL;

	switch (sel->target) {
	case V4L2_SEL_TGT_CROP:
		fmt = v4l2_subdev_state_get_format(state, 0);
		m = imx858_find_mode(s, fmt->width, fmt->height);
		if (!m)
			return -EINVAL;
		sel->r = m->crop;
		return 0;
	case V4L2_SEL_TGT_NATIVE_SIZE:
	case V4L2_SEL_TGT_CROP_BOUNDS:
	case V4L2_SEL_TGT_CROP_DEFAULT:
		sel->r = s->native;
		return 0;
	default:
		return -EINVAL;
	}
}

static int imx858_init_state(struct v4l2_subdev *sd,
			     struct v4l2_subdev_state *state)
{
	struct imx858 *s = to_imx858(sd);

	imx858_fill_fmt(s, s->mode, v4l2_subdev_state_get_format(state, 0));

	return 0;
}

static const struct v4l2_subdev_core_ops imx858_core_ops = {
	.subscribe_event = v4l2_ctrl_subdev_subscribe_event,
	.unsubscribe_event = v4l2_event_subdev_unsubscribe,
};

static const struct v4l2_subdev_video_ops imx858_video_ops = {
	.s_stream = v4l2_subdev_s_stream_helper,
};

static const struct v4l2_subdev_pad_ops imx858_pad_ops = {
	.enum_mbus_code = imx858_enum_mbus_code,
	.enum_frame_size = imx858_enum_frame_size,
	.get_fmt = v4l2_subdev_get_fmt,
	.set_fmt = imx858_set_fmt,
	.get_selection = imx858_get_selection,
	.enable_streams = imx858_enable_streams,
	.disable_streams = imx858_disable_streams,
};

static const struct v4l2_subdev_ops imx858_subdev_ops = {
	.core = &imx858_core_ops,
	.video = &imx858_video_ops,
	.pad = &imx858_pad_ops,
};

static const struct media_entity_operations imx858_entity_ops = {
	.link_validate = v4l2_subdev_link_validate,
};

static const struct v4l2_subdev_internal_ops imx858_internal_ops = {
	.init_state = imx858_init_state,
};

/* -----------------------------------------------------------------------------
 * Probe and remove
 */

static int imx858_identify(struct imx858 *s)
{
	u64 hi = 0, lo = 0;
	u16 id;
	int ret = 0;

	cci_read(s->regmap, IMX858_REG_CHIP_ID_HIGH, &hi, &ret);
	cci_read(s->regmap, IMX858_REG_CHIP_ID_LOW, &lo, &ret);
	if (ret)
		return dev_err_probe(s->dev, ret, "chip ID read failed\n");

	id = ((u16)hi << 8) | (u16)lo;
	if (id != IMX858_CHIP_ID)
		return dev_err_probe(s->dev, -ENODEV,
				     "chip ID 0x%04x, expected 0x%04x\n",
				     id, IMX858_CHIP_ID);

	dev_info(s->dev, "identified IMX858 (0x%04x)\n", id);

	return 0;
}

static int imx858_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct imx858 *s;
	unsigned int i;
	int ret;

	s = devm_kzalloc(dev, sizeof(*s), GFP_KERNEL);
	if (!s)
		return -ENOMEM;

	s->dev = dev;
	v4l2_i2c_subdev_init(&s->sd, client, &imx858_subdev_ops);
	s->sd.internal_ops = &imx858_internal_ops;

	s->regmap = devm_cci_regmap_init_i2c(client, 16);
	if (IS_ERR(s->regmap))
		return dev_err_probe(dev, PTR_ERR(s->regmap),
				     "failed to init CCI regmap\n");

	for (i = 0; i < IMX858_NUM_SUPPLIES; i++) {
		/*
		 * Plain devm_regulator_get() hands out a dummy for a supply
		 * that the device tree forgot. Refuse instead of powering up
		 * the sensor with one rail missing.
		 */
		s->supplies[i] = devm_regulator_get_optional(dev,
							     imx858_supply_names[i]);
		if (IS_ERR(s->supplies[i]))
			return dev_err_probe(dev, PTR_ERR(s->supplies[i]),
					     "failed to get %s supply\n",
					     imx858_supply_names[i]);
	}

	s->mclk = devm_clk_get(dev, NULL);
	if (IS_ERR(s->mclk))
		return dev_err_probe(dev, PTR_ERR(s->mclk),
				     "failed to get mclk\n");

	s->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(s->reset))
		return dev_err_probe(dev, PTR_ERR(s->reset),
				     "failed to get reset gpio\n");

	ret = imx858_load_firmware(s);
	if (ret)
		return ret;

	ret = imx858_parse_endpoint(s);
	if (ret)
		return ret;

	/* Default to the largest mode allowed by the DT */
	s->mode = imx858_find_mode(s, U16_MAX, U16_MAX);

	ret = imx858_power_on(dev);
	if (ret)
		return ret;

	ret = imx858_identify(s);
	if (ret)
		goto err_power_off;

	ret = imx858_init_controls(s);
	if (ret)
		goto err_power_off;

	s->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE | V4L2_SUBDEV_FL_HAS_EVENTS;
	s->sd.entity.ops = &imx858_entity_ops;
	s->sd.entity.function = MEDIA_ENT_F_CAM_SENSOR;
	s->pad.flags = MEDIA_PAD_FL_SOURCE;
	ret = media_entity_pads_init(&s->sd.entity, 1, &s->pad);
	if (ret)
		goto err_ctrls;

	s->sd.state_lock = s->ctrls.lock;
	ret = v4l2_subdev_init_finalize(&s->sd);
	if (ret)
		goto err_entity;

	pm_runtime_set_active(dev);
	pm_runtime_enable(dev);

	ret = v4l2_async_register_subdev_sensor(&s->sd);
	if (ret)
		goto err_pm;

	pm_runtime_idle(dev);

	return 0;

err_pm:
	pm_runtime_disable(dev);
	pm_runtime_set_suspended(dev);
	v4l2_subdev_cleanup(&s->sd);
err_entity:
	media_entity_cleanup(&s->sd.entity);
err_ctrls:
	v4l2_ctrl_handler_free(&s->ctrls);
err_power_off:
	imx858_power_off(dev);
	return ret;
}

static void imx858_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct imx858 *s = to_imx858(sd);

	v4l2_async_unregister_subdev(sd);
	v4l2_subdev_cleanup(sd);
	media_entity_cleanup(&sd->entity);
	v4l2_ctrl_handler_free(&s->ctrls);
	pm_runtime_disable(s->dev);
	if (!pm_runtime_status_suspended(s->dev))
		imx858_power_off(s->dev);
	pm_runtime_set_suspended(s->dev);
}

static DEFINE_RUNTIME_DEV_PM_OPS(imx858_pm_ops, imx858_power_off,
				 imx858_power_on, NULL);

static const struct of_device_id imx858_of_match[] = {
	{ .compatible = "sony,imx858" },
	{ }
};
MODULE_DEVICE_TABLE(of, imx858_of_match);

static const struct i2c_device_id imx858_id_table[] = {
	{ "imx858" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, imx858_id_table);

static struct i2c_driver imx858_driver = {
	.probe = imx858_probe,
	.remove = imx858_remove,
	.id_table = imx858_id_table,
	.driver = {
		.name = "imx858",
		.of_match_table = imx858_of_match,
		.pm = pm_ptr(&imx858_pm_ops),
	},
};
module_i2c_driver(imx858_driver);

MODULE_DESCRIPTION("Sony IMX858 image sensor driver");
MODULE_LICENSE("GPL");
