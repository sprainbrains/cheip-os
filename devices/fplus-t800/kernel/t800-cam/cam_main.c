// SPDX-License-Identifier: GPL-2.0
/*
 * t800_cam - MT6771 CAM_A (raw capture engine) driver.
 *
 * The vendor MT6771 capture driver (cameraisp/src/isp_50) is not usable on a
 * mainline kernel: it depends on the MTK CCF gate clocks of "mediatek,camsys",
 * on MTK SMI/M4U and on the command-queue firmware.  This driver therefore
 * takes only the pieces that cannot live in userspace:
 *
 *   - the register windows (camsys clock gates, CAM_A, CAM_UNI, SMI larbs, M4U),
 *   - the CAM_A interrupt (SPI 254) with its status bookkeeping,
 *   - the engine programming (clock gates, CAM_UNI raw input, CAM_A IMGO DMA),
 *   - a V4L2 capture node (/dev/videoN) on top of videobuf2,
 *   - one DMA-coherent frame buffer plus raw register ioctls (/dev/t800_cam)
 *     so the bring-up sequences can still be driven from Python.
 *
 * The seninf front-end stays in userspace (/dev/seninf), see
 * t800/camera/tools/seninf_seq.py.
 */

#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_irq.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/slab.h>

#include "t800_cam_priv.h"

static bool v4l2_enable = true;
module_param(v4l2_enable, bool, 0444);
MODULE_PARM_DESC(v4l2_enable, "register the /dev/videoN capture node (default: on)");

static unsigned int frame_mb;
module_param(frame_mb, uint, 0444);
MODULE_PARM_DESC(frame_mb, "size of the legacy ioctl buffer in MiB, 0 to skip (default)");

u32 g_ctl_en_val = 0x8001;
module_param_named(ctl_en, g_ctl_en_val, uint, 0444);
MODULE_PARM_DESC(ctl_en, "CAM_A CTL_EN value for capture (default: 0x8001)");

u32 g_reg_1018_val = 0x71000000;
module_param_named(reg_1018, g_reg_1018_val, uint, 0444);
MODULE_PARM_DESC(reg_1018, "CAM_A internal register 0x1018 (default: 0x71000000)");

static const char *const win_names[T800_CAM_WIN_MAX] = {
	"camsys", "cam_a", "larb6", "larb3", "m4u", "scpsys", "smi_common",
	"cam_uni", "seninf",
};

static struct t800_cam *g_cam;	/* single instance, miscdevice is global */

u32 t800_cam_rd(struct t800_cam *cam, unsigned int win, u32 off)
{
	return readl(cam->win[win] + off);
}

void t800_cam_wr(struct t800_cam *cam, unsigned int win, u32 off, u32 val)
{
	writel(val, cam->win[win] + off);
}

/* ------------------------------------------------------------------ */
/* Engine programming                                                  */
/* ------------------------------------------------------------------ */

/*
 * Vendor ISP_Reset() for CAM_A and CAM_UNI (isp_50/camera_isp.c:1437):
 * CAM_A  SW_CTL 0x2 -> 0x1, wait for 0x2, then 0x4 -> 0x0;
 * CAM_UNI TOP_SW_CTL 0x222 -> 0x111 -> 0x0444 -> 0x0.
 */
void t800_cam_hw_reset(struct t800_cam *cam)
{
	unsigned long end = jiffies + msecs_to_jiffies(200);
	u32 v;

	t800_cam_wr(cam, T800_CAM_WIN_CAM_A, CAM_CTL_SW_CTL, 0x2);
	t800_cam_wr(cam, T800_CAM_WIN_CAM_A, CAM_CTL_SW_CTL, 0x1);
	do {
		v = t800_cam_rd(cam, T800_CAM_WIN_CAM_A, CAM_CTL_SW_CTL);
	} while ((v & 0x2) != 0x2 && time_before(jiffies, end));
	if ((v & 0x2) != 0x2)
		dev_warn(cam->dev, "CAM_A SW_CTL stuck at 0x%08x\n", v);
	t800_cam_wr(cam, T800_CAM_WIN_CAM_A, CAM_CTL_SW_CTL, 0x4);
	t800_cam_wr(cam, T800_CAM_WIN_CAM_A, CAM_CTL_SW_CTL, 0x0);

	if (cam->win[T800_CAM_WIN_CAM_UNI]) {
		unsigned long uni_end = jiffies + msecs_to_jiffies(100);
		u32 uv;

		/*
		 * The successful cam_seq.py reset: request reset with 0x1001,
		 * wait for the idle/status bit 1, then release (4) and clear.
		 */
		t800_cam_wr(cam, T800_CAM_WIN_CAM_UNI, UNI_TOP_SW_CTL, 0x1001);
		do {
			uv = t800_cam_rd(cam, T800_CAM_WIN_CAM_UNI, UNI_TOP_SW_CTL);
		} while ((uv & 0x2) != 0x2 && time_before(jiffies, uni_end));
		t800_cam_wr(cam, T800_CAM_WIN_CAM_UNI, UNI_TOP_SW_CTL, 0x4);
		t800_cam_wr(cam, T800_CAM_WIN_CAM_UNI, UNI_TOP_SW_CTL, 0x0);
	}
}

/*
 * Set the capture geometry and the DMA path: CAM_UNI takes the raw samples
 * from seninf, CAM_A writes them to "base".  Vendor constants from
 * ISP_ConfigDMAControl(); xsize is bytes per line, ysize the line count.
 *
 * Order follows the vendor "CQ recover" flow (isp_50 camera_isp.c ~7600-8330),
 * minus the CQ parts: reset (caller) -> double buffer off -> program the
 * registers -> timing generator on.  Double buffering stays off while we
 * stream so that the IMGO base address we write from the IRQ handler takes
 * effect immediately instead of at the next vsync.
 */
void t800_cam_hw_arm(struct t800_cam *cam, struct t800_cam_node *node,
		     dma_addr_t base)
{
	u32 bpl = node->cap_bpl;
	u32 lines = node->cap_h;
	u32 x0 = node->cap_x;
	u32 y0 = node->cap_y;
	u32 misc;

	if (cam->win[T800_CAM_WIN_CAM_UNI]) {
		t800_cam_wr(cam, T800_CAM_WIN_CAM_UNI, UNI_RAWI_CON,
			    UNI_RAWI_CON_VAL);
		t800_cam_wr(cam, T800_CAM_WIN_CAM_UNI, UNI_RAWI_CON2,
			    UNI_RAWI_CON2_VAL);
		t800_cam_wr(cam, T800_CAM_WIN_CAM_UNI, UNI_RAWI_CON3,
			    UNI_RAWI_CON3_VAL);
		t800_cam_wr(cam, T800_CAM_WIN_CAM_UNI, UNI_TOP_DMA_EN, 1);
		/* CAM_UNI TOP_MISC bit4 + TOP_MOD_EN + RAWI_TRIG */
		t800_cam_wr(cam, T800_CAM_WIN_CAM_UNI, 0x04,
			    t800_cam_rd(cam, T800_CAM_WIN_CAM_UNI, 0x04) | 0x10);
		t800_cam_wr(cam, T800_CAM_WIN_CAM_UNI, 0x10,
			    (g_ctl_en_val | 0x20000000) & 0xffffffff);
		t800_cam_wr(cam, T800_CAM_WIN_CAM_UNI, 0x1c,
			    CAM_FMT_SEL_RAW10_16BIT);
		t800_cam_wr(cam, T800_CAM_WIN_CAM_UNI, 0x20,
			    t800_cam_rd(cam, T800_CAM_WIN_CAM_UNI, 0x20) | 1);
		t800_cam_wr(cam, T800_CAM_WIN_CAM_UNI, 0x0c,
			    t800_cam_rd(cam, T800_CAM_WIN_CAM_UNI, 0x0c) | 1);
	}

	/* CTL_MISC bit 4 = double buffer: shadowing would hide our writes. */
	misc = t800_cam_rd(cam, T800_CAM_WIN_CAM_A, CAM_CTL_MISC);
	cam->ctl_misc_saved = misc;
	t800_cam_wr(cam, T800_CAM_WIN_CAM_A, CAM_CTL_MISC,
		    misc & ~CAM_CTL_MISC_DB_EN);

	/*
	 * RAW10 samples enter IMGO unpacked into 16-bit LE containers.
	 * Both the 2-pixel path select (CTL_SEL bit 16) and FMT_SEL bit 24
	 * are required; otherwise IMGO keeps only the even column of every
	 * pixel pair and the image comes out half width.
	 */
	t800_cam_wr(cam, T800_CAM_WIN_CAM_A, CAM_CTL_FMT_SEL,
		    CAM_FMT_SEL_RAW10_16BIT);
	t800_cam_wr(cam, T800_CAM_WIN_CAM_A, CAM_CTL_SEL, CAM_CTL_SEL_VAL);
	t800_cam_wr(cam, T800_CAM_WIN_CAM_A, CAM_CTL_TWIN_STATUS, 0);

	/*
	 * The line buffer advances by round_up(XSIZE + 1, 16) bytes per
	 * line and writes XSIZE + 1 bytes per line.  With bpl a multiple of
	 * 16, XSIZE = bpl - 1 both writes the full line (including the last
	 * pixel) and advances exactly bpl bytes: XSIZE = bpl - 2 truncates
	 * the last sample's high byte, while XSIZE >= bpl shifts each line
	 * and loses rows.
	 */
	t800_cam_wr(cam, T800_CAM_WIN_CAM_A, CAM_IMGO_BASE_ADDR, base);
	t800_cam_wr(cam, T800_CAM_WIN_CAM_A, CAM_IMGO_XSIZE, bpl - 1);
	t800_cam_wr(cam, T800_CAM_WIN_CAM_A, CAM_IMGO_YSIZE, lines - 1);
	t800_cam_wr(cam, T800_CAM_WIN_CAM_A, CAM_IMGO_STRIDE, bpl);
	t800_cam_wr(cam, T800_CAM_WIN_CAM_A, CAM_IMGO_CON, CAM_IMGO_CON_VAL);
	t800_cam_wr(cam, T800_CAM_WIN_CAM_A, CAM_IMGO_CON2, CAM_IMGO_CON2_VAL);
	t800_cam_wr(cam, T800_CAM_WIN_CAM_A, CAM_IMGO_CON3, CAM_IMGO_CON3_VAL);
	t800_cam_wr(cam, T800_CAM_WIN_CAM_A, CAM_IMGO_CROP, 0);

	/* Bring-up DMA/top bits verified on the T800 CAM_A. */
	t800_cam_wr(cam, T800_CAM_WIN_CAM_A, CAM_CTL_DMA_CFG,
		    t800_cam_rd(cam, T800_CAM_WIN_CAM_A, CAM_CTL_DMA_CFG) |
		    CAM_DMA_CFG_VAL);
	t800_cam_wr(cam, T800_CAM_WIN_CAM_A, CAM_CTL_RAW_CFG,
		    CAM_RAW_CFG_VAL);
	t800_cam_wr(cam, T800_CAM_WIN_CAM_A, CAM_CTL_MMU_CFG,
		    CAM_MMU_CFG_VAL);
	t800_cam_wr(cam, T800_CAM_WIN_CAM_A, CAM_CTL_DMA_CFG2,
		    t800_cam_rd(cam, T800_CAM_WIN_CAM_A, CAM_CTL_DMA_CFG2) |
		    CAM_DMA_CFG2_VAL);
	t800_cam_wr(cam, T800_CAM_WIN_CAM_A, 0x1018, g_reg_1018_val);

	/*
	 * Timing generator: the grab register packs low 16 bits = start
	 * offset, high 16 bits = start + width/height.  With no crop offset,
	 * width is bpl / 2 16-bit samples and height is the frame line count.
	 */
	t800_cam_wr(cam, T800_CAM_WIN_CAM_A, CAM_TG_SEN_GRAB_PXL,
		    ((x0 + node->cap_w) << 16) | x0);
	t800_cam_wr(cam, T800_CAM_WIN_CAM_A, CAM_TG_SEN_GRAB_LIN,
		    ((y0 + lines) << 16) | y0);
	t800_cam_wr(cam, T800_CAM_WIN_CAM_A, CAM_TG_PATH_CFG,
		    CAM_TG_PATH_CFG_VAL);
	t800_cam_wr(cam, T800_CAM_WIN_CAM_A, CAM_TG_MISC, CAM_TG_MISC_VAL);
	t800_cam_wr(cam, T800_CAM_WIN_CAM_A, CAM_TG_SUB_PERIOD, 0);
	t800_cam_wr(cam, T800_CAM_WIN_CAM_A, CAM_TG_SEN_MODE,
		    CAM_TG_SEN_MODE_RAW10);
	t800_cam_wr(cam, T800_CAM_WIN_CAM_A, CAM_TG_VF_CON,
		    CAM_TG_VF_CON_STREAM);

	t800_cam_wr(cam, T800_CAM_WIN_CAM_A, CAM_CTL_RAW_INT_EN,
		    CAM_INT_CAP_ENABLE);
	t800_cam_wr(cam, T800_CAM_WIN_CAM_A, CAM_CTL_RAW_INT2_EN, 0);
	t800_cam_wr(cam, T800_CAM_WIN_CAM_A, CAM_CTL_RAW_INT3_EN, 0);
}

/*
 * CTL_START only holds CQ thread start bits (isp_50/inc/cam_regs.h
 * CAMCTL_START_); the vendor kicks a thread only when its CQ_EN is set.
 * Without CQ the register values we programmed are what the engine uses.
 */
void t800_cam_hw_start(struct t800_cam *cam)
{
	u32 cq_en;

	cq_en = t800_cam_rd(cam, T800_CAM_WIN_CAM_A, CAM_CQ_THR0_CTL) & CAM_CQ_EN;

	t800_cam_wr(cam, T800_CAM_WIN_CAM_A, 0x1018, g_reg_1018_val);
	t800_cam_wr(cam, T800_CAM_WIN_CAM_A, 0x1400,
		    t800_cam_rd(cam, T800_CAM_WIN_CAM_A, 0x1400) | 1);
	t800_cam_wr(cam, T800_CAM_WIN_CAM_A, CAM_CTL_DMA_EN, CAM_DMA_IMGO);
	t800_cam_wr(cam, T800_CAM_WIN_CAM_A, CAM_CTL_EN, g_ctl_en_val);
	t800_cam_wr(cam, T800_CAM_WIN_CAM_A, CAM_CTL_START, 0);
	if (cq_en)
		t800_cam_wr(cam, T800_CAM_WIN_CAM_A, CAM_CTL_START, 1);
}

void t800_cam_hw_stop(struct t800_cam *cam)
{
	t800_cam_wr(cam, T800_CAM_WIN_CAM_A, CAM_CTL_START, 0);
	t800_cam_wr(cam, T800_CAM_WIN_CAM_A, 0x1400,
		    t800_cam_rd(cam, T800_CAM_WIN_CAM_A, 0x1400) & ~1);
	t800_cam_wr(cam, T800_CAM_WIN_CAM_A, CAM_CTL_EN, 0);
	t800_cam_wr(cam, T800_CAM_WIN_CAM_A, CAM_CTL_DMA_EN, 0);
	t800_cam_wr(cam, T800_CAM_WIN_CAM_A, CAM_CTL_MISC, cam->ctl_misc_saved);
	t800_cam_wr(cam, T800_CAM_WIN_CAM_A, CAM_TG_VF_CON,
		    t800_cam_rd(cam, T800_CAM_WIN_CAM_A, CAM_TG_VF_CON) &
		    ~CAM_TG_VF_ENABLE);
	t800_cam_wr(cam, T800_CAM_WIN_CAM_A, CAM_TG_SEN_MODE,
		    t800_cam_rd(cam, T800_CAM_WIN_CAM_A, CAM_TG_SEN_MODE) &
		    ~CAM_TG_SEN_EN);
	if (cam->win[T800_CAM_WIN_CAM_UNI])
		t800_cam_wr(cam, T800_CAM_WIN_CAM_UNI, UNI_TOP_DMA_EN, 0);
}

void t800_cam_hw_set_base(struct t800_cam *cam, dma_addr_t base)
{
	t800_cam_wr(cam, T800_CAM_WIN_CAM_A, CAM_IMGO_BASE_ADDR, base);
}

/* ------------------------------------------------------------------ */
/* Interrupt                                                           */
/* ------------------------------------------------------------------ */

static irqreturn_t t800_cam_irq(int irq, void *data)
{
	struct t800_cam *cam = data;
	u32 s1, s2, s3, err;

	s1 = t800_cam_rd(cam, T800_CAM_WIN_CAM_A, CAM_CTL_RAW_INT_STATUS);
	s2 = t800_cam_rd(cam, T800_CAM_WIN_CAM_A, CAM_CTL_RAW_INT2_STATUS);
	s3 = t800_cam_rd(cam, T800_CAM_WIN_CAM_A, CAM_CTL_RAW_INT3_STATUS);

	if (!(s1 | s2 | s3))
		return IRQ_NONE;

	cam->irq_status = s1;
	cam->irq_status2 = s2;
	cam->irq_status3 = s3;
	cam->irq_count++;

	/* status fields are write-1-to-clear */
	t800_cam_wr(cam, T800_CAM_WIN_CAM_A, CAM_CTL_RAW_INT_STATUS, s1);
	t800_cam_wr(cam, T800_CAM_WIN_CAM_A, CAM_CTL_RAW_INT2_STATUS, s2);
	t800_cam_wr(cam, T800_CAM_WIN_CAM_A, CAM_CTL_RAW_INT3_STATUS, s3);

	if (READ_ONCE(cam->active_node)) {
		struct t800_cam_node *node = READ_ONCE(cam->active_node);

		if (node->streaming)
			t800_cam_v4l2_isr(node, s1);
	} else if (s1 & (CAM_INT_SOF | CAM_INT_VS | CAM_INT_HW_PASS1_DONE |
			 CAM_INT_SW_PASS1_DONE)) {
		dev_info_ratelimited(cam->dev,
			"irq#%u RAW_INT_STATUS=0x%08x INT2=0x%08x INT3=0x%08x TG_INTER_ST=0x%08x IMGO_ERR=0x%08x\n",
			cam->irq_count, s1, s2, s3,
			t800_cam_rd(cam, T800_CAM_WIN_CAM_A,
				    CAM_CTL_TG_INTER_ST),
			t800_cam_rd(cam, T800_CAM_WIN_CAM_A,
				    CAM_IMGO_ERR_STAT));
	}

	err = s1 & CAM_INT_ERR_MASK;
	if (err)
		dev_warn_ratelimited(cam->dev, "irq#%u error status 0x%08x\n",
				     cam->irq_count, err);

	return IRQ_HANDLED;
}

/* ------------------------------------------------------------------ */
/* Diagnostics dump                                                    */
/* ------------------------------------------------------------------ */

static void cam_dump_reset_state(struct t800_cam *cam)
{
	static const struct { u32 off; const char *name; } regs[] = {
		{ CAM_CTL_START, "CTL_START" },
		{ CAM_CTL_EN, "CTL_EN" },
		{ CAM_CTL_DMA_EN, "CTL_DMA_EN" },
		{ CAM_CTL_FMT_SEL, "CTL_FMT_SEL" },
		{ CAM_CTL_SEL, "CTL_SEL" },
		{ CAM_CTL_MISC, "CTL_MISC" },
		{ CAM_CTL_EN2, "CTL_EN2" },
		{ CAM_CTL_RAW_INT_EN, "RAW_INT_EN" },
		{ CAM_CTL_RAW_INT_STATUS, "RAW_INT_STATUS" },
		{ CAM_CTL_RAW_INT2_EN, "RAW_INT2_EN" },
		{ CAM_CTL_RAW_INT2_STATUS, "RAW_INT2_STATUS" },
		{ CAM_CTL_SW_CTL, "CTL_SW_CTL" },
		{ CAM_CTL_TWIN_STATUS, "CTL_TWIN_STATUS" },
		{ CAM_TG_SEN_MODE, "TG_SEN_MODE" },
		{ CAM_TG_VF_CON, "TG_VF_CON" },
		{ CAM_CTL_TG_INTER_ST, "TG_INTER_ST" },
		{ CAM_CQ_THR0_CTL, "CQ_THR0_CTL" },
		{ CAM_CQ_THR0_BASEADDR, "CQ_THR0_BASEADDR" },
		{ CAM_DCM_STATUS, "DCM_STATUS" },
		{ CAM_IMGO_BASE_ADDR, "IMGO_BASE_ADDR" },
		{ CAM_IMGO_XSIZE, "IMGO_XSIZE" },
		{ CAM_IMGO_YSIZE, "IMGO_YSIZE" },
		{ CAM_IMGO_CON, "IMGO_CON" },
		{ CAM_IMGO_CON2, "IMGO_CON2" },
		{ CAM_IMGO_CON3, "IMGO_CON3" },
		{ CAM_IMGO_ERR_STAT, "IMGO_ERR_STAT" },
	};
	static const struct { u32 off; const char *name; } uni_regs[] = {
		{ UNI_TOP_SW_CTL, "TOP_SW_CTL" },
		{ UNI_TOP_DMA_EN, "TOP_DMA_EN" },
		{ UNI_TOP_DBG_SET, "TOP_DBG_SET" },
		{ UNI_TOP_DBG_PORT, "TOP_DBG_PORT" },
		{ UNI_RAWI_CON, "RAWI_CON" },
		{ UNI_RAWI_CON2, "RAWI_CON2" },
		{ UNI_RAWI_CON3, "RAWI_CON3" },
		{ UNI_RAWI_ERR_STAT, "RAWI_ERR_STAT" },
	};
	unsigned int i;

	dev_info(cam->dev, "camsys CG_CON=0x%08x\n",
		 t800_cam_rd(cam, T800_CAM_WIN_CAMSYS, CAMSYS_CG_CON));

	for (i = 0; i < ARRAY_SIZE(regs); i++)
		dev_info(cam->dev, "cam_a %-16s 0x%03x = 0x%08x\n",
			 regs[i].name, regs[i].off,
			 t800_cam_rd(cam, T800_CAM_WIN_CAM_A, regs[i].off));

	if (cam->win[T800_CAM_WIN_CAM_UNI]) {
		for (i = 0; i < ARRAY_SIZE(uni_regs); i++)
			dev_info(cam->dev, "cam_uni %-15s 0x%03x = 0x%08x\n",
				 uni_regs[i].name, uni_regs[i].off,
				 t800_cam_rd(cam, T800_CAM_WIN_CAM_UNI,
					     uni_regs[i].off));
	}
}

/* ------------------------------------------------------------------ */
/* Raw register interface for the bring-up scripts                     */
/* ------------------------------------------------------------------ */

static int t800_cam_open(struct inode *inode, struct file *filp)
{
	filp->private_data = g_cam;
	return 0;
}

static long t800_cam_ioctl(struct file *filp, unsigned int cmd,
			   unsigned long arg)
{
	struct t800_cam *cam = filp->private_data;
	struct t800_cam_reg reg;
	struct t800_cam_status st;
	u32 mask;

	switch (cmd) {
	case T800_CAM_IOCTL_REG_READ:
		if (copy_from_user(&reg, (void __user *)arg, sizeof(reg)))
			return -EFAULT;
		if (reg.win >= T800_CAM_WIN_MAX || !cam->win[reg.win] ||
		    reg.off + 4 > cam->win_len[reg.win])
			return -EINVAL;
		mutex_lock(&cam->lock);
		reg.val = t800_cam_rd(cam, reg.win, reg.off);
		mutex_unlock(&cam->lock);
		if (copy_to_user((void __user *)arg, &reg, sizeof(reg)))
			return -EFAULT;
		return 0;

	case T800_CAM_IOCTL_REG_WRITE:
		if (copy_from_user(&reg, (void __user *)arg, sizeof(reg)))
			return -EFAULT;
		if (reg.win >= T800_CAM_WIN_MAX || !cam->win[reg.win] ||
		    reg.off + 4 > cam->win_len[reg.win])
			return -EINVAL;
		mutex_lock(&cam->lock);
		t800_cam_wr(cam, reg.win, reg.off, reg.val);
		mutex_unlock(&cam->lock);
		return 0;

	case T800_CAM_IOCTL_STATUS:
		memset(&st, 0, sizeof(st));
		mutex_lock(&cam->lock);
		st.irq_count = cam->irq_count;
		st.raw_int_status = cam->irq_status;
		st.raw_int2_status = cam->irq_status2;
		st.raw_int3_status = cam->irq_status3;
		st.imgo_err_stat = t800_cam_rd(cam, T800_CAM_WIN_CAM_A,
					      CAM_IMGO_ERR_STAT);
		st.tg_inter_st = t800_cam_rd(cam, T800_CAM_WIN_CAM_A,
					     CAM_CTL_TG_INTER_ST);
		st.ctl_en = t800_cam_rd(cam, T800_CAM_WIN_CAM_A, CAM_CTL_EN);
		st.ctl_dma_en = t800_cam_rd(cam, T800_CAM_WIN_CAM_A,
					    CAM_CTL_DMA_EN);
		st.cg_con = t800_cam_rd(cam, T800_CAM_WIN_CAMSYS,
					CAMSYS_CG_CON);
		st.dma_addr = cam->buf_dma;
		st.buf_size = cam->buf_size;
		mutex_unlock(&cam->lock);
		if (copy_to_user((void __user *)arg, &st, sizeof(st)))
			return -EFAULT;
		return 0;

	case T800_CAM_IOCTL_IRQ_CLEAR:
		if (get_user(mask, (u32 __user *)arg))
			return -EFAULT;
		mutex_lock(&cam->lock);
		t800_cam_wr(cam, T800_CAM_WIN_CAM_A, CAM_CTL_RAW_INT_STATUS,
			    mask);
		t800_cam_wr(cam, T800_CAM_WIN_CAM_A, CAM_CTL_RAW_INT2_STATUS,
			    mask);
		t800_cam_wr(cam, T800_CAM_WIN_CAM_A, CAM_CTL_RAW_INT3_STATUS,
			    mask);
		mutex_unlock(&cam->lock);
		return 0;

	default:
		return -ENOTTY;
	}
}

static int t800_cam_mmap(struct file *filp, struct vm_area_struct *vma)
{
	struct t800_cam *cam = filp->private_data;
	size_t size = vma->vm_end - vma->vm_start;

	if (!cam->buf_virt)
		return -ENODEV;
	if (size > cam->buf_size)
		return -EINVAL;

	return dma_mmap_coherent(cam->dev, vma, cam->buf_virt, cam->buf_dma,
				 size);
}

static const struct file_operations t800_cam_fops = {
	.owner		= THIS_MODULE,
	.open		= t800_cam_open,
	.unlocked_ioctl	= t800_cam_ioctl,
	.compat_ioctl	= compat_ptr_ioctl,
	.mmap		= t800_cam_mmap,
};

static struct miscdevice t800_cam_misc = {
	.minor	= MISC_DYNAMIC_MINOR,
	.name	= "t800_cam",
	.fops	= &t800_cam_fops,
};

/* ------------------------------------------------------------------ */
/* Probe/remove                                                        */
/* ------------------------------------------------------------------ */

/*
 * Open the CAMSYS clock gates and bypass the SMI LARB MMU translation.
 * LK leaves the LARB MMU-enable bits set on nearly every camera port, and
 * the mainline kernel has no MT6771 M4U driver, so with these bits set IMGO
 * writes go through an unprogrammed translation and the V4L2 buffers stay
 * all zero.  The same setup is needed again after a deep-suspend resume,
 * which resets the gate and LARB state.
 */
void t800_cam_hw_ungate(struct t800_cam *cam)
{
	int i;

	t800_cam_wr(cam, T800_CAM_WIN_CAMSYS, CAMSYS_CG_CLR, 0xffffffff);
	for (i = 0; i < 24; i++) {
		t800_cam_wr(cam, T800_CAM_WIN_LARB6, 0x380 + 4 * i, 0);
		t800_cam_wr(cam, T800_CAM_WIN_LARB3, 0x380 + 4 * i, 0);
	}
}

/*
 * Route MUX0/TG0 to the selected sensor's SENINF receiver:
 * main IMX214 is SENINF unit 0, front OV8858 (CSI port 1) is unit 2.
 * CAMTG0 must read MUX0; t800_camrx sets both top-mux registers once at
 * boot, and this only changes the MUX0 source nibble.
 */
int t800_cam_hw_select_sensor(struct t800_cam *cam, unsigned int sensor)
{
	u32 v;

	if (sensor >= T800_CAM_SENSORS)
		return -EINVAL;
	if (!cam->win[T800_CAM_WIN_SENINF])
		return -ENODEV;

	v = t800_cam_rd(cam, T800_CAM_WIN_SENINF, 0x8);
	v = (v & ~0xfu) | (sensor ? 2u : 0u);
	t800_cam_wr(cam, T800_CAM_WIN_SENINF, 0x8, v);

	v = t800_cam_rd(cam, T800_CAM_WIN_SENINF, 0x10);
	v &= ~0xfu;
	t800_cam_wr(cam, T800_CAM_WIN_SENINF, 0x10, v);

	return 0;
}

static int t800_cam_map_windows(struct t800_cam *cam,
				struct platform_device *pdev)
{
	struct device_node *np = pdev->dev.of_node;
	struct resource res;
	const char *name;
	int i, ret;

	for (i = 0; i < T800_CAM_WIN_MAX; i++) {
		ret = of_address_to_resource(np, i, &res);
		if (ret) {
			/*
			 * Older DTBs have only the eight capture windows; the
			 * SENINF top block address is fixed on MT6771.
			 */
			if (i == T800_CAM_WIN_SENINF) {
				cam->win[i] = devm_ioremap(&pdev->dev,
							   0x1a040000, 0x1000);
				if (!cam->win[i])
					return -ENOMEM;
				cam->win_len[i] = 0x1000;
				dev_info(&pdev->dev,
					 "win %-11s 0x1a040000 (fallback)\n",
					 win_names[i]);
				continue;
			}
			dev_err(&pdev->dev,
				"no reg window %d (%s) in DT: %d\n", i,
				win_names[i], ret);
			return ret;
		}
		if (!of_property_read_string_index(np, "reg-names", i, &name) &&
		    strcmp(name, win_names[i]))
			dev_warn(&pdev->dev,
				 "window %d is named \"%s\", expected \"%s\"\n",
				 i, name, win_names[i]);

		/*
		 * devm_ioremap_resource() also requests the region, but the
		 * platform bus core already claimed the larb/iommu nodes'
		 * own reg ranges (they exist in the boot DTB), which made
		 * the probe fail with -EBUSY.  The cam windows must be
		 * mapped regardless, so fall back to a plain ioremap for
		 * regions somebody else holds.
		 */
		cam->win[i] = devm_ioremap_resource(&pdev->dev, &res);
		if (IS_ERR(cam->win[i])) {
			int err = PTR_ERR(cam->win[i]);

			cam->win[i] = devm_ioremap(&pdev->dev, res.start,
						   resource_size(&res));
			if (!cam->win[i]) {
				dev_err(&pdev->dev,
					"ioremap %s (%pa) failed after %d\n",
					win_names[i], &res.start, err);
				return err;
			}
			dev_info(&pdev->dev,
				 "win %-11s %pa borrowed (region busy, %d)\n",
				 win_names[i], &res.start, err);
		}
		cam->win_len[i] = resource_size(&res);
		dev_info(&pdev->dev, "win %-11s %pa %pap\n", win_names[i],
			 &res.start, &res.end);
	}

	return 0;
}

static int t800_cam_probe(struct platform_device *pdev)
{
	struct t800_cam *cam;
	int ret;

	if (g_cam)
		return -EBUSY;

	cam = devm_kzalloc(&pdev->dev, sizeof(*cam), GFP_KERNEL);
	if (!cam)
		return -ENOMEM;

	cam->dev = &pdev->dev;
	mutex_init(&cam->lock);
	mutex_init(&cam->vb_lock);
	platform_set_drvdata(pdev, cam);

	/* The MT6771 M4U translates 32-bit addresses; stay inside 32 bits so
	 * the buffers work with or without the IOMMU enabled.
	 */
	ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
	if (ret)
		dev_warn(&pdev->dev, "32-bit DMA mask failed: %d\n", ret);

	/* Frame sink while the V4L2 queue has no free buffer. */
	cam->starve_size = T800_CAM_STARVE_SIZE;
	cam->starve_virt = dma_alloc_coherent(&pdev->dev, cam->starve_size,
					      &cam->starve_dma, GFP_KERNEL);
	if (!cam->starve_virt) {
		cam->starve_size = 0;
		dev_warn(&pdev->dev,
			 "no starvation buffer, frames may overwrite a queued buffer\n");
	}

	ret = t800_cam_map_windows(cam, pdev);
	if (ret)
		return ret;

	t800_cam_hw_ungate(cam);

	/* Legacy single buffer for the Python bring-up tools (cam_seq.py). */
	if (frame_mb) {
		cam->buf_size = (size_t)frame_mb << 20;
		for (; cam->buf_size >= 8 << 20; cam->buf_size >>= 1) {
			cam->buf_virt = dma_alloc_coherent(&pdev->dev,
							   cam->buf_size,
							   &cam->buf_dma,
							   GFP_KERNEL);
			if (cam->buf_virt)
				break;
		}
		if (cam->buf_virt)
			dev_info(&pdev->dev,
				 "ioctl buffer %zu bytes, dma %pad\n",
				 cam->buf_size, &cam->buf_dma);
		else
			dev_warn(&pdev->dev, "no ioctl buffer available\n");
	}

	cam->irq = platform_get_irq(pdev, 0);
	if (cam->irq < 0)
		return cam->irq;

	/*
	 * The vendor DTB declares this line IRQ_TYPE_LEVEL_LOW
	 * (interrupts = <0 0xfe 8>).  The runtime overlay we apply does not
	 * carry the polarity reliably through irq_set_type(), so force it
	 * here: with level-high the line is seen as permanently asserted
	 * (idle high) and the kernel disables it with "nobody cared".
	 */
	ret = irq_set_irq_type(cam->irq, IRQ_TYPE_LEVEL_LOW);
	if (ret)
		dev_warn(&pdev->dev, "irq_set_irq_type(%d) failed: %d\n",
			 cam->irq, ret);

	ret = request_irq(cam->irq, t800_cam_irq, 0, "t800_cam_a", cam);
	if (ret) {
		dev_err(&pdev->dev, "request_irq(%d) failed: %d\n", cam->irq,
			ret);
		return ret;
	}

	cam_dump_reset_state(cam);

	ret = misc_register(&t800_cam_misc);
	if (ret) {
		free_irq(cam->irq, cam);
		return ret;
	}

	if (v4l2_enable) {
		ret = t800_cam_v4l2_register(cam);
		if (ret)
			dev_warn(&pdev->dev,
				 "V4L2 capture node failed: %d\n", ret);
	}

	g_cam = cam;

	dev_info(&pdev->dev, "CAM_A ready, irq %d, /dev/t800_cam\n", cam->irq);

	return 0;
}

static void t800_cam_remove(struct platform_device *pdev)
{
	struct t800_cam *cam = platform_get_drvdata(pdev);

	if (v4l2_enable)
		t800_cam_v4l2_unregister(cam);
	misc_deregister(&t800_cam_misc);
	free_irq(cam->irq, cam);
	g_cam = NULL;

	if (cam->starve_virt)
		dma_free_coherent(&pdev->dev, cam->starve_size,
				  cam->starve_virt, cam->starve_dma);
	cam->starve_virt = NULL;

	if (cam->buf_virt)
		dma_free_coherent(&pdev->dev, cam->buf_size, cam->buf_virt,
				  cam->buf_dma);
	cam->buf_virt = NULL;
}

static int t800_cam_resume(struct device *dev)
{
	struct t800_cam *cam = dev_get_drvdata(dev);

	if (cam) {
		struct t800_cam_node *node = READ_ONCE(cam->active_node);

		t800_cam_hw_ungate(cam);
		if (node) {
			t800_cam_hw_select_sensor(cam, node->sensor);
			/*
			 * Deep suspend powers off the CAM domain, so an active
			 * stream loses CAM_A/CAM_UNI/TG state.  Re-arm the
			 * engine with the buffer it was using and restart it;
			 * t800_camrx_resume restarts the sensor/SENINF side.
			 */
			if (READ_ONCE(node->streaming)) {
				dma_addr_t base = node->active ?
						  node->active->dma :
						  cam->starve_dma;

				/* The restarted engine may begin mid-frame. */
				WRITE_ONCE(node->discard_first, true);
				t800_cam_hw_reset(cam);
				t800_cam_hw_arm(cam, node, base);
				t800_cam_hw_start(cam);
				dev_info(cam->dev,
					 "%s capture restarted after resume\n",
					 node->name);
			}
		}
	}

	return 0;
}

static const struct dev_pm_ops t800_cam_pm_ops = {
	.resume = t800_cam_resume,
};

static const struct of_device_id t800_cam_of_match[] = {
	{ .compatible = "t800,cam-capture" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, t800_cam_of_match);

static struct platform_driver t800_cam_driver = {
	.driver = {
		.name = "t800-cam",
		.of_match_table = t800_cam_of_match,
		.pm = &t800_cam_pm_ops,
	},
	.probe = t800_cam_probe,
	.remove = t800_cam_remove,
};
module_platform_driver(t800_cam_driver);

MODULE_DESCRIPTION("MT6771 CAM_A capture driver (V4L2 + raw register ioctls)");
MODULE_LICENSE("GPL");
