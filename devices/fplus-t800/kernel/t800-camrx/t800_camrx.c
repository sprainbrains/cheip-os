// SPDX-License-Identifier: GPL-2.0
/*
 * Pipeline master / stub CSI receiver for the T800 (MT6771).
 *
 * The mainline sensor drivers (imx214, ov8858) register their sub-devices
 * asynchronously, but without a master that owns a struct v4l2_device and a
 * media device they stay invisible: no /dev/media*, no /dev/v4l-subdev*, no
 * way to stream.
 *
 * This module is that master.  It registers a media device (/dev/mediaN), a
 * sink sub-device, binds the sensors through the async notifier and - with
 * stream=1 - starts their MIPI output.  There is no capture engine yet:
 * sensor -> CSI-RX PHY -> seninf is all that happens.  The real seninf/CAMSV
 * receiver will grow out of this file.
 *
 * Sensors are matched by the compatible of their DT node, because runtime
 * overlays cannot refer to phandles created by another overlay.
 *
 * Note on ordering: the sink sub-device must be registered with the v4l2/media
 * device *before* the notifier is registered, otherwise its entity has no
 * graph (graph_obj.mdev == NULL) and media_create_pad_link() from the .bound
 * callback dereferences it (observed as a kernel Oops on this device).
 */

#include <linux/delay.h>
#include <linux/io.h>
#include <linux/media-bus-format.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/phy/phy.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/unaligned.h>

#include <media/media-entity.h>
#include <media/v4l2-async.h>
#include <media/v4l2-device.h>
#include <media/v4l2-subdev.h>
#include <uapi/linux/videodev2.h>

#define T800_CAMRX_MAX_SENSORS	2

static bool stream = true;
module_param(stream, bool, 0444);
MODULE_PARM_DESC(stream, "start sensor streaming once all sensors are bound");

static char *sensor1 = "sony,imx214";
module_param(sensor1, charp, 0444);
static char *sensor2 = "ovti,ov8858";
module_param(sensor2, charp, 0444);

struct t800_camrx {
	struct platform_device	*pdev;
	struct media_device	mdev;
	struct v4l2_device	v4l2_dev;
	struct v4l2_subdev	sd;
	struct media_pad	pads[1];
	struct v4l2_async_notifier nf;

	struct v4l2_subdev	*sensors[T800_CAMRX_MAX_SENSORS];
	unsigned int		n_sensors;
	unsigned int		n_wanted;

	void __iomem		*camsys;
	void __iomem		*seninf;
	void __iomem		*ana;
	struct phy		*phy;
	bool			hw_ready;
	/* Selected sensor output modes (0 = rear IMX214, 1 = front OV8858) */
	u32			mode_w[T800_CAMRX_MAX_SENSORS];
	u32			mode_h[T800_CAMRX_MAX_SENSORS];
};

static struct t800_camrx *t800_camrx_ctx;


/* Vendor SENINF / CSI-PHY / ANA power-up sequence (proved on the T800).
 * The table is the exact register write order from the vendor HAL trace:
 * pre-power writes, PLL/analog power bits, mid writes, lock poll, tail. */
struct t800_camrx_reg {
	u8 win;		/* 0 = SENINF, 1 = CSI PHY analog */
	u16 off;
	u32 val;
};

static const struct t800_camrx_reg seninf_pre[] = {
	{ 0, 0x001c, 0x00000000 },
	{ 0, 0x001c, 0x00000200 },
	{ 0, 0x001c, 0x80000200 },
	{ 0, 0x0200, 0x30000001 },
	{ 0, 0x0200, 0x00000001 },
	{ 0, 0x0200, 0x00000001 },
	{ 0, 0x0204, 0x00000040 },
	{ 0, 0x0204, 0x00000040 },
	{ 1, 0x0000, 0x00801a42 },
	{ 1, 0x0000, 0x00801a42 },
	{ 1, 0x0000, 0x00801a42 },
	{ 1, 0x0000, 0x00801a42 },
	{ 1, 0x0000, 0x00801a42 },
	{ 1, 0x0000, 0x00801a42 },
	{ 1, 0x0000, 0x00801a42 },
	{ 1, 0x1000, 0x00801242 },
	{ 1, 0x1000, 0x00801242 },
	{ 1, 0x1000, 0x00801242 },
	{ 1, 0x1000, 0x00801242 },
	{ 1, 0x1000, 0x00801242 },
	{ 1, 0x1000, 0x00801242 },
	{ 1, 0x1000, 0x00801242 },
	{ 1, 0x00a8, 0x00000007 },
	{ 1, 0x00a8, 0x00000007 },
	{ 1, 0x00a8, 0x00000007 },
	{ 1, 0x10a8, 0x00000007 },
	{ 1, 0x10a8, 0x00000007 },
	{ 1, 0x10a8, 0x00000007 },
	{ 1, 0x0018, 0x88508850 },
	{ 1, 0x0018, 0x88508850 },
	{ 1, 0x001c, 0x88508850 },
	{ 1, 0x001c, 0x88508850 },
	{ 1, 0x0020, 0x88508850 },
	{ 1, 0x0020, 0x88508850 },
	{ 1, 0x1018, 0x88508850 },
	{ 1, 0x1018, 0x88508850 },
	{ 1, 0x101c, 0x88508850 },
	{ 1, 0x101c, 0x88508850 },
	{ 1, 0x1020, 0x88508850 },
	{ 1, 0x1020, 0x88508850 },
	{ 1, 0x0040, 0x00000090 },
	{ 1, 0x0024, 0x40000000 },
	{ 1, 0x1024, 0x40000000 },
	{ 1, 0x0080, 0x00000002 },
	{ 1, 0x1080, 0x00000002 },
};

static const struct t800_camrx_reg seninf_mid[] = {
	{ 1, 0x0018, 0x88508851 },
	{ 1, 0x001c, 0x88518850 },
	{ 1, 0x0020, 0x88518850 },
	{ 1, 0x1018, 0x88508851 },
	{ 1, 0x101c, 0x88518850 },
	{ 1, 0x1020, 0x88518850 },
};

static const struct t800_camrx_reg seninf_post[] = {
	{ 0, 0x0824, 0xe5000000 },
	{ 0, 0x0824, 0xe9000000 },
	{ 0, 0x0824, 0xc9000000 },
	{ 0, 0x0824, 0xc9000000 },
	{ 0, 0x0a0c, 0x00000001 },
	{ 0, 0x0a08, 0x00001500 },
	{ 0, 0x0a00, 0x0009617f },
	{ 0, 0x0a74, 0x00000001 },
	{ 0, 0x0a74, 0x00000001 },
	{ 0, 0x0a74, 0x00000003 },
	{ 0, 0x0ae8, 0x00000000 },
	{ 0, 0x0ae8, 0x00000000 },
	{ 0, 0x0b20, 0x001dff00 },
	{ 0, 0x0b20, 0x001dff00 },
	{ 0, 0x0a20, 0xfffffffe },
	{ 0, 0x0a00, 0x0009617f },
	{ 0, 0x0a00, 0x0009617f },
	{ 0, 0x0a00, 0x0209617f },
	{ 0, 0x0a40, 0x00000008 },
	{ 0, 0x0a18, 0x8000001a },
	{ 0, 0x0a10, 0xffffffff },
	{ 0, 0x0a14, 0xffffffff },
	{ 0, 0x0b10, 0x0000001f },
	{ 0, 0x0200, 0x00000081 },
	{ 0, 0x0200, 0x00000001 },
};

/*
 * OV8858 path: CSI port 1 (ANA 0x2000/0x3000) and SENINF unit 2
 * (0x2000..0x2fff).  Same vendor setSeninfCsiMipi sequence as the main
 * sensor, with DPHY, RAW10, 2 data lanes and settle_dc=30.
 */
static const struct t800_camrx_reg seninf_sub_pre[] = {
	{ 0, 0x0020, 0x00000000 },
	{ 0, 0x0020, 0x00000200 },
	{ 0, 0x0020, 0x80000200 },
	{ 0, 0x2200, 0x00000001 },
	{ 0, 0x2200, 0x00000001 },
	{ 0, 0x2200, 0x00000001 },
	{ 0, 0x2204, 0x00000040 },
	{ 0, 0x2204, 0x00000040 },
	{ 1, 0x2000, 0x00000002 },
	{ 1, 0x2000, 0x00000042 },
	{ 1, 0x2000, 0x00000042 },
	{ 1, 0x2000, 0x00000242 },
	{ 1, 0x2000, 0x00000a42 },
	{ 1, 0x2000, 0x00001a42 },
	{ 1, 0x3000, 0x00000002 },
	{ 1, 0x3000, 0x00000042 },
	{ 1, 0x3000, 0x00000042 },
	{ 1, 0x3000, 0x00000242 },
	{ 1, 0x3000, 0x00000242 },
	{ 1, 0x3000, 0x00001242 },
	{ 1, 0x20a8, 0x00000007 },
	{ 1, 0x20a8, 0x00000007 },
	{ 1, 0x20a8, 0x00000007 },
	{ 1, 0x30a8, 0x00000007 },
	{ 1, 0x30a8, 0x00000007 },
	{ 1, 0x30a8, 0x00000007 },
	{ 1, 0x2018, 0x88508850 },
	{ 1, 0x2018, 0x88508850 },
	{ 1, 0x2018, 0x88508850 },
	{ 1, 0x2018, 0x88508850 },
	{ 1, 0x201c, 0x00008850 },
	{ 1, 0x201c, 0x00008850 },
	{ 1, 0x3018, 0x88508850 },
	{ 1, 0x3018, 0x88508850 },
	{ 1, 0x3018, 0x88508850 },
	{ 1, 0x3018, 0x88508850 },
	{ 1, 0x301c, 0x00008850 },
	{ 1, 0x301c, 0x00008850 },
	{ 1, 0x0040, 0x00000090 },
	{ 1, 0x2024, 0x40000000 },
	{ 1, 0x3024, 0x40000000 },
	{ 1, 0x2080, 0x00000002 },
	{ 1, 0x3080, 0x00000002 },
};

static const struct t800_camrx_reg seninf_sub_post[] = {
	{ 0, 0x2824, 0xe5000000 },
	{ 0, 0x2824, 0xe9000000 },
	{ 0, 0x2824, 0xc9000000 },
	{ 0, 0x2824, 0xc9000000 },
	{ 0, 0x2a0c, 0x00000001 },
	{ 0, 0x2a08, 0x00001500 },
	{ 0, 0x2a00, 0x001e6173 },
	{ 0, 0x2a74, 0x00000001 },
	{ 0, 0x2a74, 0x00000001 },
	{ 0, 0x2a74, 0x00000003 },
	{ 0, 0x2ae8, 0x00000000 },
	{ 0, 0x2ae8, 0x00000000 },
	{ 0, 0x2b20, 0x001dff00 },
	{ 0, 0x2b20, 0x001dff00 },
	{ 0, 0x2a20, 0xfffffffe },
	{ 0, 0x2a00, 0x001e6173 },
	{ 0, 0x2a00, 0x001e6173 },
	{ 0, 0x2a00, 0x021e6173 },
	{ 0, 0x2a40, 0x00000008 },
	{ 0, 0x2a18, 0x8000001a },
	{ 0, 0x2a10, 0xffffffff },
	{ 0, 0x2a14, 0xffffffff },
	{ 0, 0x2b10, 0x0000001f },
	{ 0, 0x2200, 0x00000081 },
	{ 0, 0x2200, 0x00000001 },
};

static void t800_camrx_swr(struct t800_camrx *camrx, u32 off, u32 val)
{
	writel(val, camrx->seninf + off);
}

static u32 t800_camrx_ard(struct t800_camrx *camrx, u32 off)
{
	return readl(camrx->ana + off);
}


static void t800_camrx_awr(struct t800_camrx *camrx, u32 off, u32 val)
{
	writel(val, camrx->ana + off);
}

static u32 t800_camrx_bfi(u32 old, u32 val, unsigned int shift)
{
	u32 mask = ((1u << 5) - 1) << shift;

	return (old & ~mask) | ((val << shift) & mask);
}

static void t800_camrx_regs(struct t800_camrx *camrx,
			    const struct t800_camrx_reg *regs, size_t n)
{
	size_t i;

	for (i = 0; i < n; i++) {
		if (regs[i].win)
			t800_camrx_awr(camrx, regs[i].off, regs[i].val);
		else
			t800_camrx_swr(camrx, regs[i].off, regs[i].val);
	}
}

static void t800_camrx_ana_trim(struct t800_camrx *camrx, u32 base, u32 word)
{
	u32 v;

	v = t800_camrx_ard(camrx, base + 0x8);
	v = t800_camrx_bfi(v, (word >> 27) & 0x1f, 0);
	v = t800_camrx_bfi(v, (word >> 27) & 0x1f, 8);
	v = t800_camrx_bfi(v, (word >> 22) & 0x1f, 16);
	v = t800_camrx_bfi(v, (word >> 22) & 0x1f, 24);
	t800_camrx_awr(camrx, base + 0x8, v);

	v = t800_camrx_ard(camrx, base + 0xc);
	v = t800_camrx_bfi(v, (word >> 17) & 0x1f, 0);
	v = t800_camrx_bfi(v, (word >> 17) & 0x1f, 8);
	t800_camrx_awr(camrx, base + 0xc, v);

	v = t800_camrx_ard(camrx, base + 0x1008);
	v = t800_camrx_bfi(v, (word >> 12) & 0x1f, 0);
	v = t800_camrx_bfi(v, (word >> 12) & 0x1f, 8);
	v = t800_camrx_bfi(v, (word >> 7) & 0x1f, 16);
	v = t800_camrx_bfi(v, (word >> 7) & 0x1f, 24);
	t800_camrx_awr(camrx, base + 0x1008, v);
}

static void t800_camrx_hw_init(struct t800_camrx *camrx, bool initial)
{
	struct device *dev = &camrx->pdev->dev;
	struct device_node *chosen;
	const void *devinfo;
	int len = 0;
	u32 w0 = 0, w1 = 0, d00, d3c;
	int i, q;

	if (camrx->hw_ready)
		return;

	chosen = of_find_node_by_path("/chosen");
	if (chosen) {
		devinfo = of_get_property(chosen, "atag,devinfo", &len);
		if (devinfo && len >= 0x1a4)
			w0 = get_unaligned_le32(devinfo + 0x1a0);
		if (devinfo && len >= 0x1a8)
			w1 = get_unaligned_le32(devinfo + 0x1a4);
		of_node_put(chosen);
	}
	dev_info(dev, "camera hw init, devinfo words=%08x/%08x\n", w0, w1);

	/* open CAMSYS gates before touching SENINF/CSI PHY registers */
	writel(0xffffffff, camrx->camsys + 0x8);
	udelay(10);

	/* efuse trims for CSI port 0 (IMX214) and port 1 (OV8858) */
	t800_camrx_ana_trim(camrx, 0x0000, w0);
	t800_camrx_ana_trim(camrx, 0x2000, w1);

	/* Sensors are still in standby before s_stream(1). */
	msleep(20);

	/* idle analog: both banks of both CSI ports, bandgaps off */
	t800_camrx_awr(camrx, 0x0000, t800_camrx_ard(camrx, 0x0000) & ~0xc);
	t800_camrx_awr(camrx, 0x1000, t800_camrx_ard(camrx, 0x1000) & ~0xc);
	t800_camrx_awr(camrx, 0x2000, t800_camrx_ard(camrx, 0x2000) & ~0xc);
	t800_camrx_awr(camrx, 0x3000, t800_camrx_ard(camrx, 0x3000) & ~0xc);

	/* top mux: clear other slots, source 0 for mux 0.
	 * On resume t800_cam restores the active sensor's route; do not
	 * overwrite it here (resume order of the two drivers is not fixed).
	 */
	if (initial) {
		for (q = 0; q < 3; q++)
			t800_camrx_swr(camrx, 0x1c + 4 * q, 0);
		t800_camrx_swr(camrx, 0x8, 0x00043210);
		t800_camrx_swr(camrx, 0x10, 0x76543200);
	}

	/* mux 0: CSI-2 source 8, enabled */
	d00 = 0x06df0080;
	d3c = 0;
	d00 = (d00 & ~0xf000) | (8 << 12);
	d3c = (d3c & ~3) | 1;
	d3c &= ~0x10;
	d00 |= 0x100 | 0x20000000;
	d00 = (d00 & ~(0x3f << 22)) | (0x1b << 22);
	d00 = (d00 & ~(0x1f << 16)) | (0x1f << 16);
	d00 &= ~(0x3 << 9);
	d00 = (d00 | 3) & ~3;
	t800_camrx_swr(camrx, 0xd3c, d3c);
	t800_camrx_swr(camrx, 0xd00, d00);
	t800_camrx_swr(camrx, 0xd00, (d00 & 0x7fffffff) | 0x80000000);

	/* main camera: CSI port 0 / SENINF unit 0, IMX214 */
	t800_camrx_regs(camrx, seninf_pre, ARRAY_SIZE(seninf_pre));

	/* bring the main sensor's analog bandgaps up */
	t800_camrx_awr(camrx, 0, t800_camrx_ard(camrx, 0) | 8);
	t800_camrx_awr(camrx, 0x1000, t800_camrx_ard(camrx, 0x1000) | 8);
	udelay(30);
	t800_camrx_awr(camrx, 0, t800_camrx_ard(camrx, 0) | 4);
	t800_camrx_awr(camrx, 0x1000, t800_camrx_ard(camrx, 0x1000) | 4);
	udelay(1);

	t800_camrx_regs(camrx, seninf_mid, ARRAY_SIZE(seninf_mid));
	udelay(1);

	for (i = 0; i < 100; i++) {
		if ((t800_camrx_ard(camrx, 0x48) & 0x3f) == 0x3f)
			break;
		udelay(30);
	}
	if (i == 100)
		dev_warn(dev, "SENINF/ANA lock poll timed out\n");

	t800_camrx_regs(camrx, seninf_post, ARRAY_SIZE(seninf_post));

	/* sub camera: CSI port 1 / SENINF unit 2, OV8858 2-lane */
	t800_camrx_regs(camrx, seninf_sub_pre, ARRAY_SIZE(seninf_sub_pre));

	t800_camrx_awr(camrx, 0x2000, t800_camrx_ard(camrx, 0x2000) | 8);
	t800_camrx_awr(camrx, 0x3000, t800_camrx_ard(camrx, 0x3000) | 8);
	udelay(30);
	t800_camrx_awr(camrx, 0x2000, t800_camrx_ard(camrx, 0x2000) | 4);
	t800_camrx_awr(camrx, 0x3000, t800_camrx_ard(camrx, 0x3000) | 4);
	udelay(1);

	t800_camrx_regs(camrx, seninf_sub_post, ARRAY_SIZE(seninf_sub_post));
	udelay(1);

	camrx->hw_ready = true;
	dev_info(dev, "SENINF/CSI/ANA ready (poll %d)\n", i);
}

static unsigned int t800_camrx_slot(const char *name)
{
	if (strstr(name, "imx214"))
		return 0;
	if (strstr(name, "ov8858"))
		return 1;
	return ~0u;
}

static struct v4l2_subdev *t800_camrx_sensor(struct t800_camrx *camrx,
					     unsigned int sensor)
{
	unsigned int i;

	for (i = 0; i < camrx->n_sensors; i++) {
		if (t800_camrx_slot(camrx->sensors[i]->name) == sensor)
			return camrx->sensors[i];
	}
	return NULL;
}

static int t800_camrx_apply_sensor_mode(struct device *dev,
					struct v4l2_subdev *sd,
					u32 width, u32 height)
{
	struct v4l2_subdev_state *state;
	struct v4l2_subdev_format fmt = {
		.which = V4L2_SUBDEV_FORMAT_ACTIVE,
		.pad = 0,
		.format = {
			.field = V4L2_FIELD_NONE,
			.colorspace = V4L2_COLORSPACE_SRGB,
		},
	};
	int ret;

	if (t800_camrx_slot(sd->name) == 0)
		fmt.format.code = MEDIA_BUS_FMT_SRGGB10_1X10;
	else
		fmt.format.code = MEDIA_BUS_FMT_SBGGR10_1X10;
	fmt.format.width = width;
	fmt.format.height = height;

	state = v4l2_subdev_lock_and_get_active_state(sd);
	if (!state) {
		dev_warn(dev, "%s: no active state for set_fmt\n", sd->name);
		return -EINVAL;
	}
	ret = v4l2_subdev_call(sd, pad, set_fmt, state, &fmt);
	v4l2_subdev_unlock_state(state);
	if (ret < 0) {
		dev_err(dev, "set_fmt %s %ux%u -> %d\n",
			sd->name, width, height, ret);
		return ret;
	}
	dev_info(dev, "set_fmt %s -> %ux%u\n",
		 sd->name, fmt.format.width, fmt.format.height);
	return 0;
}

static u32 t800_camrx_default_w(struct v4l2_subdev *sd)
{
	return t800_camrx_slot(sd->name) == 0 ? 1920 : 1632;
}

static u32 t800_camrx_default_h(struct v4l2_subdev *sd)
{
	return t800_camrx_slot(sd->name) == 0 ? 1080 : 1224;
}

static int t800_camrx_setup_sensor(struct device *dev,
				   struct t800_camrx *camrx,
				   struct v4l2_subdev *sd)
{
	unsigned int slot = t800_camrx_slot(sd->name);
	u32 width, height;
	int ret;

	if (slot >= T800_CAMRX_MAX_SENSORS)
		return 0;
	width = camrx->mode_w[slot] ? camrx->mode_w[slot] : t800_camrx_default_w(sd);
	height = camrx->mode_h[slot] ? camrx->mode_h[slot] : t800_camrx_default_h(sd);
	ret = t800_camrx_apply_sensor_mode(dev, sd, width, height);
	if (!ret) {
		camrx->mode_w[slot] = width;
		camrx->mode_h[slot] = height;
	}
	return ret;
}

/*
 * Select the sensor output mode (e.g. 1080p60, 4K, 13 MP on IMX214 or
 * 1632x1224 / 3264x2448 on OV8858).  Called from t800_cam's VIDIOC_S_FMT
 * before streaming starts; the sensor is stopped, reformatted and restarted.
 */
int t800_camrx_set_sensor_mode(unsigned int sensor, u32 width, u32 height)
{
	struct t800_camrx *camrx = READ_ONCE(t800_camrx_ctx);
	struct device *dev;
	struct v4l2_subdev *sd;
	int ret, ret2 = 0;

	if (!camrx || sensor >= T800_CAMRX_MAX_SENSORS || !width || !height)
		return -EINVAL;
	dev = &camrx->pdev->dev;
	sd = t800_camrx_sensor(camrx, sensor);
	if (!sd)
		return -ENODEV;
	if (camrx->mode_w[sensor] == width && camrx->mode_h[sensor] == height)
		return 0;

	dev_info(dev, "switching %s to %ux%u\n", sd->name, width, height);
	ret = v4l2_subdev_call(sd, video, s_stream, 0);
	if (ret < 0 && ret != -ENOIOCTLCMD)
		dev_warn(dev, "s_stream(0) %s -> %d\n", sd->name, ret);

	ret = t800_camrx_apply_sensor_mode(dev, sd, width, height);
	if (!ret) {
		camrx->mode_w[sensor] = width;
		camrx->mode_h[sensor] = height;
	}

	if (stream) {
		ret2 = v4l2_subdev_call(sd, video, s_stream, 1);
		if (ret2 < 0) {
			dev_err(dev, "s_stream(1) %s -> %d\n", sd->name, ret2);
			if (!ret)
				ret = ret2;
		}
	}
	return ret;
}
EXPORT_SYMBOL_GPL(t800_camrx_set_sensor_mode);

static struct t800_camrx *camrx_from_notifier(struct v4l2_async_notifier *n)
{
	return container_of(n, struct t800_camrx, nf);
}

static int t800_camrx_notify_bound(struct v4l2_async_notifier *notifier,
				   struct v4l2_subdev *sd,
				   struct v4l2_async_connection *asc)
{
	struct t800_camrx *camrx = camrx_from_notifier(notifier);
	int ret;

	if (camrx->n_sensors >= T800_CAMRX_MAX_SENSORS) {
		dev_warn(&camrx->pdev->dev, "too many sensors, ignoring %s\n",
			 sd->name);
		return -ENOSPC;
	}

	ret = media_create_pad_link(&sd->entity, 0, &camrx->sd.entity, 0,
				    MEDIA_LNK_FL_ENABLED);
	if (ret) {
		dev_warn(&camrx->pdev->dev,
			 "link %s -> camrx failed: %d\n", sd->name, ret);
		return ret;
	}

	camrx->sensors[camrx->n_sensors++] = sd;
	dev_info(&camrx->pdev->dev, "bound %s\n", sd->name);

	return 0;
}

static int t800_camrx_notify_complete(struct v4l2_async_notifier *notifier)
{
	struct t800_camrx *camrx = camrx_from_notifier(notifier);
	unsigned int i;
	int ret;

	dev_info(&camrx->pdev->dev, "pipeline complete, %u sensor(s), stream=%d\n",
		 camrx->n_sensors, stream);

	ret = v4l2_device_register_subdev_nodes(&camrx->v4l2_dev);
	if (ret)
		dev_warn(&camrx->pdev->dev,
			 "registering subdev nodes failed: %d\n", ret);

	if (!stream)
		return 0;

	for (i = 0; i < camrx->n_sensors; i++)
		t800_camrx_setup_sensor(&camrx->pdev->dev, camrx,
					camrx->sensors[i]);

	/* Configure SENINF/CSI PHY before the sensors start their MIPI TX. */
	t800_camrx_hw_init(camrx, true);

	for (i = 0; i < camrx->n_sensors; i++) {
		struct v4l2_subdev *sd = camrx->sensors[i];

		ret = v4l2_subdev_call(sd, video, s_stream, 1);
		dev_info(&camrx->pdev->dev, "s_stream(1) %s -> %d\n",
			 sd->name, ret);
	}

	return 0;
}

static int t800_camrx_resume(struct device *dev)
{
	struct t800_camrx *camrx = dev_get_drvdata(dev);
	unsigned int i;
	int ret;

	if (!camrx || !stream || !camrx->n_sensors)
		return 0;

	dev_info(dev, "resuming camera pipeline\n");
	camrx->hw_ready = false;

	/* Stop the sensors first so their stream state is reset cleanly and
	 * the v4l2 core does not reject a repeated s_stream(1). */
	for (i = 0; i < camrx->n_sensors; i++) {
		struct v4l2_subdev *sd = camrx->sensors[i];

		v4l2_subdev_call(sd, video, s_stream, 0);
	}

	t800_camrx_hw_init(camrx, false);

	for (i = 0; i < camrx->n_sensors; i++) {
		struct v4l2_subdev *sd = camrx->sensors[i];

		t800_camrx_setup_sensor(dev, camrx, sd);
		ret = v4l2_subdev_call(sd, video, s_stream, 1);
		dev_info(dev, "s_stream(1) %s -> %d\n", sd->name, ret);
	}

	return 0;
}

static void t800_camrx_notify_unbind(struct v4l2_async_notifier *notifier,
				     struct v4l2_subdev *sd,
				     struct v4l2_async_connection *asc)
{
	struct t800_camrx *camrx = camrx_from_notifier(notifier);
	unsigned int i;

	for (i = 0; i < camrx->n_sensors; i++) {
		if (camrx->sensors[i] == sd) {
			camrx->sensors[i] = camrx->sensors[--camrx->n_sensors];
			break;
		}
	}

	dev_info(&camrx->pdev->dev, "unbind %s\n", sd->name);
}

static const struct v4l2_async_notifier_operations t800_camrx_notify_ops = {
	.bound = t800_camrx_notify_bound,
	.complete = t800_camrx_notify_complete,
	.unbind = t800_camrx_notify_unbind,
};

static const struct v4l2_subdev_ops t800_camrx_subdev_ops = {
};

static int t800_camrx_add_sensor(struct t800_camrx *camrx, const char *compat)
{
	struct device_node *np;
	struct fwnode_handle *fwnode;
	struct v4l2_async_connection *asc;

	np = of_find_compatible_node(NULL, NULL, compat);
	if (!np) {
		dev_info(&camrx->pdev->dev, "no DT node for %s\n", compat);
		return -ENODEV;
	}

	fwnode = of_fwnode_handle(np);
	asc = v4l2_async_nf_add_fwnode(&camrx->nf, fwnode,
				       struct v4l2_async_connection);
	of_node_put(np);
	if (IS_ERR(asc))
		return PTR_ERR(asc);

	camrx->n_wanted++;
	dev_info(&camrx->pdev->dev, "waiting for %s\n", compat);
	return 0;
}

static int t800_camrx_probe(struct platform_device *pdev)
{
	struct t800_camrx *camrx;
	int ret;

	camrx = devm_kzalloc(&pdev->dev, sizeof(*camrx), GFP_KERNEL);
	if (!camrx)
		return -ENOMEM;

	camrx->pdev = pdev;
	platform_set_drvdata(pdev, camrx);
	WRITE_ONCE(t800_camrx_ctx, camrx);

	camrx->camsys = devm_ioremap(&pdev->dev, 0x1a000000, 0x1000);
	if (!camrx->camsys) {
		dev_err(&pdev->dev, "cannot map CAMSYS\n");
		return -ENOMEM;
	}
	camrx->seninf = devm_ioremap(&pdev->dev, 0x1a040000, 0x8000);
	if (!camrx->seninf) {
		dev_err(&pdev->dev, "cannot map SENINF\n");
		return -ENOMEM;
	}
	camrx->ana = devm_ioremap(&pdev->dev, 0x11c80000, 0x6000);
	if (!camrx->ana) {
		dev_err(&pdev->dev, "cannot map CSI PHY analog\n");
		return -ENOMEM;
	}
	camrx->phy = devm_phy_get(&pdev->dev, "csi0");
	if (IS_ERR(camrx->phy)) {
		ret = PTR_ERR(camrx->phy);
		dev_err(&pdev->dev, "phy_get csi0 failed: %d\n", ret);
		return ret;
	}
	ret = phy_init(camrx->phy);
	if (ret) {
		dev_err(&pdev->dev, "phy_init failed: %d\n", ret);
		return ret;
	}
	ret = phy_power_on(camrx->phy);
	if (ret) {
		dev_err(&pdev->dev, "phy_power_on failed: %d\n", ret);
		phy_exit(camrx->phy);
		return ret;
	}

	media_device_init(&camrx->mdev);
	camrx->mdev.dev = &pdev->dev;
	strscpy(camrx->mdev.model, "t800-camrx", sizeof(camrx->mdev.model));
	strscpy(camrx->mdev.driver_name, KBUILD_MODNAME,
		sizeof(camrx->mdev.driver_name));
	camrx->v4l2_dev.mdev = &camrx->mdev;

	ret = v4l2_device_register(&pdev->dev, &camrx->v4l2_dev);
	if (ret) {
		dev_err(&pdev->dev, "v4l2_device_register failed: %d\n", ret);
		goto err_mdev_cleanup;
	}

	v4l2_subdev_init(&camrx->sd, &t800_camrx_subdev_ops);
	camrx->sd.owner = THIS_MODULE;
	camrx->sd.dev = &pdev->dev;
	snprintf(camrx->sd.name, sizeof(camrx->sd.name), "%s %s",
		 "t800-camrx", dev_name(&pdev->dev));
	camrx->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	camrx->sd.entity.function = MEDIA_ENT_F_VID_IF_BRIDGE;
	v4l2_set_subdevdata(&camrx->sd, camrx);

	camrx->pads[0].flags = MEDIA_PAD_FL_SINK;
	ret = media_entity_pads_init(&camrx->sd.entity, 1, camrx->pads);
	if (ret) {
		dev_err(&pdev->dev, "pads init failed: %d\n", ret);
		goto err_v4l2_unregister;
	}

	ret = v4l2_subdev_init_finalize(&camrx->sd);
	if (ret) {
		dev_err(&pdev->dev, "subdev finalize failed: %d\n", ret);
		goto err_entity_cleanup;
	}

	/*
	 * Register our own sub-device directly with the v4l2/media device
	 * first: media_create_pad_link() from the .bound callback needs both
	 * entities attached to the media graph (an async-registered sink would
	 * have graph_obj.mdev == NULL and the link creation oopsed).
	 */
	ret = v4l2_device_register_subdev(&camrx->v4l2_dev, &camrx->sd);
	if (ret) {
		dev_err(&pdev->dev, "registering camrx subdev failed: %d\n",
			ret);
		goto err_subdev_cleanup;
	}

	camrx->nf.ops = &t800_camrx_notify_ops;
	v4l2_async_nf_init(&camrx->nf, &camrx->v4l2_dev);

	t800_camrx_add_sensor(camrx, sensor1);
	t800_camrx_add_sensor(camrx, sensor2);

	if (!camrx->n_wanted) {
		dev_err(&pdev->dev, "no sensors to bind\n");
		ret = -ENODEV;
		goto err_nf_cleanup;
	}

	ret = v4l2_async_nf_register(&camrx->nf);
	if (ret) {
		dev_err(&pdev->dev, "async nf register failed: %d\n", ret);
		goto err_nf_cleanup;
	}

	ret = media_device_register(&camrx->mdev);
	if (ret) {
		dev_err(&pdev->dev, "media_device_register failed: %d\n", ret);
		goto err_nf_unregister;
	}

	dev_info(&pdev->dev, "camrx registered, bound %u sensor(s)\n",
		 camrx->n_sensors);
	return 0;

err_nf_unregister:
	v4l2_async_nf_unregister(&camrx->nf);
err_nf_cleanup:
	v4l2_async_nf_cleanup(&camrx->nf);
	v4l2_device_unregister_subdev(&camrx->sd);
err_subdev_cleanup:
	v4l2_subdev_cleanup(&camrx->sd);
err_entity_cleanup:
	media_entity_cleanup(&camrx->sd.entity);
err_v4l2_unregister:
	v4l2_device_unregister(&camrx->v4l2_dev);
err_mdev_cleanup:
	media_device_cleanup(&camrx->mdev);
	return ret;
}

static void t800_camrx_remove(struct platform_device *pdev)
{
	struct t800_camrx *camrx = platform_get_drvdata(pdev);
	unsigned int i;

	WRITE_ONCE(t800_camrx_ctx, NULL);

	for (i = 0; i < camrx->n_sensors; i++)
		v4l2_subdev_call(camrx->sensors[i], video, s_stream, 0);

	v4l2_async_nf_unregister(&camrx->nf);
	v4l2_async_nf_cleanup(&camrx->nf);
	v4l2_device_unregister_subdev(&camrx->sd);
	v4l2_subdev_cleanup(&camrx->sd);
	media_entity_cleanup(&camrx->sd.entity);
	media_device_unregister(&camrx->mdev);
	v4l2_device_unregister(&camrx->v4l2_dev);
	media_device_cleanup(&camrx->mdev);
	if (camrx->phy) {
		phy_power_off(camrx->phy);
		phy_exit(camrx->phy);
	}

	dev_info(&pdev->dev, "camrx removed\n");
}

static const struct of_device_id t800_camrx_of_match[] = {
	{ .compatible = "t800,camrx-test" },
	{ /* sentinel */ },
};
MODULE_DEVICE_TABLE(of, t800_camrx_of_match);

static const struct dev_pm_ops t800_camrx_pm_ops = {
	.resume = t800_camrx_resume,
};

static struct platform_driver t800_camrx_driver = {
	.probe = t800_camrx_probe,
	.remove = t800_camrx_remove,
	.driver = {
		.name = "t800-camrx",
		.of_match_table = t800_camrx_of_match,
		.pm = &t800_camrx_pm_ops,
	},
};
module_platform_driver(t800_camrx_driver);

MODULE_DESCRIPTION("T800 camera pipeline master (stub CSI receiver)");
MODULE_AUTHOR("Leonid");
MODULE_LICENSE("GPL");
