/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Internal definitions shared by the CAM_A bring-up driver (cam_main.c) and
 * its V4L2 capture node (t800_cam_v4l2.c).
 *
 * Register offsets come from drivers/misc/mediatek/cameraisp/src/isp_50/inc/
 * cam_regs.h of the vendor 4.14 MT6771 kernel.
 */
#ifndef _T800_CAM_PRIV_H_
#define _T800_CAM_PRIV_H_

#include <linux/dma-mapping.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include <media/v4l2-device.h>
#include <media/videobuf2-v4l2.h>

#include "t800_cam.h"

/* CAM_A (cam2@1a004000) register offsets, isp_50 naming. */
#define CAM_CTL_START			0x0000
#define CAM_CTL_EN			0x0004
#define CAM_CTL_DMA_EN			0x0008
#define CAM_CTL_FMT_SEL			0x000c
#define CAM_CTL_SEL			0x0010
#define CAM_CTL_MISC			0x0014
#define CAM_CTL_EN2			0x0018
#define CAM_CTL_RAW_INT_EN		0x0020
#define CAM_CTL_RAW_INT_STATUS		0x0024
#define CAM_CTL_RAW_INT_STATUSX		0x0028
#define CAM_CTL_RAW_INT2_EN		0x0030
#define CAM_CTL_RAW_INT2_STATUS		0x0034
#define CAM_CTL_RAW_INT2_STATUSX	0x0038
#define CAM_CTL_RAW_INT3_EN		0x00c0
#define CAM_CTL_RAW_INT3_STATUS		0x00c4
#define CAM_CTL_SW_CTL			0x0040
#define CAM_CTL_TWIN_STATUS		0x0050
#define CAM_CTL_TG_INTER_ST		0x026c
#define CAM_DCM_STATUS			0x0094
#define CAM_IMGO_BASE_ADDR		0x1020
#define CAM_IMGO_XSIZE			0x1030
#define CAM_IMGO_YSIZE			0x1034
#define CAM_IMGO_STRIDE			0x1038
#define CAM_IMGO_CON			0x103c
#define CAM_IMGO_CON2			0x1040
#define CAM_IMGO_CON3			0x1044
#define CAM_IMGO_CROP			0x1048
#define CAM_IMGO_ERR_STAT		0x1360
#define CAM_DMA_DEBUG_SEL		0x13c8
#define CAM_CQ_THR0_CTL			0x0194
#define CAM_CQ_THR0_BASEADDR		0x0198
#define CAM_CQ_EN			BIT(0)
#define CAM_TG_SEN_MODE			0x0230
#define CAM_TG_SEN_EN			BIT(0)
#define CAM_TG_VF_CON			0x0234
#define CAM_TG_VF_ENABLE		BIT(0)
#define CAM_TG_SEN_GRAB_PXL		0x0238
#define CAM_TG_SEN_GRAB_LIN		0x023c
#define CAM_TG_PATH_CFG			0x0240
#define CAM_TG_MISC			0x025c
#define CAM_TG_SUB_PERIOD		0x02a4
#define CAM_CTL_DMA_CFG			0x0190
#define CAM_CTL_RAW_CFG			0x13c4
#define CAM_CTL_MMU_CFG			0x0088
#define CAM_CTL_DMA_CFG2		0x1400

/*
 * CAM_CTL_FMT_SEL value for RAW10 in 2-pixel mode, unpacked into 16-bit
 * little-endian containers (V4L2_PIX_FMT_SRGGB10).  Bits 8:4 = 13 select
 * 16 bpp; bit 24 makes the raw pipe emit both pixels of each two-pixel pair.
 * Without bit 24 only every second column reaches IMGO (960 of 1920 pixels
 * per line) even though SENINF already measures the full 1920x1080 stream.
 */
#define CAM_FMT_SEL_RAW10_16BIT		0x410010d4

/*
 * CAM_CTL_SEL value for the 2-pixel path.  Bit 16 must be set together with
 * FMT_SEL bit 24; with either one missing the odd/even pixel of each pair is
 * dropped and the frame comes out 960 pixels wide.
 */
#define CAM_CTL_SEL_VAL			0x00010000

/*
 * TG timing generator setup for the IMX214 1920x1080 RAW10 mode.
 * TG_SEN_MODE = bit0 (sensor enable) | bit1 (2-pixel mode, vendor pixmode 2).
 * Bits 13, 17, 18 (4-pixel / subsample controls) must stay clear.
 */
#define CAM_TG_SEN_MODE_RAW10		0x00000003
#define CAM_TG_VF_CON_STREAM		1
#define CAM_TG_PATH_CFG_VAL		0x00008000
#define CAM_TG_MISC_VAL			0x00000020

/* IMGO DMA configuration values (empirical, clear in this mode). */
#define CAM_DMA_CFG_VAL			0x00000010
#define CAM_DMA_CFG2_VAL		0x00000001
#define CAM_RAW_CFG_VAL			0xffffffff
#define CAM_MMU_CFG_VAL			0x00000001

/* Module parameters - override in /etc/modprobe.d/t800-cam.conf
 *   options t800_cam ctl_en=0x8001 reg_1018=0x71000000 frame_mb=0
 */
extern u32 g_ctl_en_val;
extern u32 g_reg_1018_val;

/* CTL_MISC bit 4: "double buffer" - while set, register writes are shadowed
 * until the next TG vertical sync.  The vendor clears it in its CQ-recovery
 * path (isp_50 camera_isp.c:7687-7690) so that hand-programmed values take
 * effect immediately; we do the same while bring-up is manual. */
#define CAM_CTL_MISC_DB_EN		BIT(4)

/* CTL_DMA_EN port enables, decoded from ISP_GetDmaPortsStatus()
 * (isp_50 camera_isp.c:6463-6487). */
#define CAM_DMA_IMGO			BIT(0)
#define CAM_DMA_UFEO			BIT(1)
#define CAM_DMA_RRZO			BIT(2)
#define CAM_DMA_AFO			BIT(3)
#define CAM_DMA_LCSO			BIT(4)
#define CAM_DMA_AAO			BIT(5)
#define CAM_DMA_PSO			BIT(6)
#define CAM_DMA_PDO			BIT(10)
#define CAM_DMA_FLKO			BIT(13)
#define CAM_DMA_LMVO			BIT(14)
#define CAM_DMA_RSSO			BIT(15)
#define CAM_DMA_UFGO			BIT(16)

/* CAM_UNI (cam1@1a003000, "CAMTOP" in the vendor tree) register offsets.
 * This is the raw-input unicore in front of CAM_A: seninf data enters here. */
#define UNI_TOP_SW_CTL			0x0008
#define UNI_TOP_DMA_EN			0x0014
#define UNI_TOP_DBG_SET			0x002c
#define UNI_TOP_DBG_PORT		0x0030
#define UNI_RAWI_CON			0x013c
#define UNI_RAWI_CON2			0x0140
#define UNI_RAWI_CON3			0x0144
#define UNI_RAWI_ERR_STAT		0x0154

/* CAMSYS top (camsys@1a000000): the clock-gate triple.
 * CG_SET closes a gate, CG_CLR opens it; isp_50 opens all of them with
 * CG_CLR = 0xffffffff.  Bit indices are proven from the stock MT6771 DTB. */
#define CAMSYS_CG_CON			0x000
#define CAMSYS_CG_SET			0x004
#define CAMSYS_CG_CLR			0x008
#define CAMSYS_CG_CAM			BIT(3)
#define CAMSYS_CG_CAMTG			BIT(4)
#define CAMSYS_CG_SENINF		BIT(5)
#define CAMSYS_CG_CAMSV0		BIT(6)

/* CAM_A interrupt status bits, isp_50/inc/cam_regs.h. */
#define CAM_INT_VS			BIT(0)
#define CAM_INT_TG1			BIT(1)
#define CAM_INT_TG2			BIT(2)
#define CAM_INT_EXPDON			BIT(3)
#define CAM_INT_TG_ERR			BIT(4)
#define CAM_INT_TG_GBERR		BIT(5)
#define CAM_INT_HW_PASS1_DONE		BIT(11)
#define CAM_INT_SOF			BIT(12)
#define CAM_INT_IMGO_ERR		BIT(20)
#define CAM_INT_SW_PASS1_DONE		BIT(30)
#define CAM_INT_ERR_MASK		(CAM_INT_TG_ERR | CAM_INT_TG_GBERR | \
					 CAM_INT_IMGO_ERR)
/* Interrupts we want while capturing: frame boundaries plus errors. */
#define CAM_INT_CAP_ENABLE		(CAM_INT_VS | CAM_INT_EXPDON | \
					 CAM_INT_HW_PASS1_DONE | \
					 CAM_INT_SOF | CAM_INT_SW_PASS1_DONE)

/* Vendor ISP_ConfigDMAControl() values, isp_50/camera_isp.c:1288-1330. */
#define CAM_IMGO_CON_VAL		0x80000180
#define CAM_IMGO_CON2_VAL		0x00400040
#define CAM_IMGO_CON3_VAL		0x00200020
#define UNI_RAWI_CON_VAL		0x80a0a0a0
#define UNI_RAWI_CON2_VAL		0x00a0a000
#define UNI_RAWI_CON3_VAL		0x00a0a000

#define T800_CAM_SENSORS		2
/* Largest active frame mode: IMX214 4208x3120 RAW10 in 16-bit containers. */
#define T800_CAM_STARVE_SIZE		(4208U * 3120U * 2U)

/* Implemented by t800_camrx.ko; looked up with symbol_get so the capture
 * module can load independently and fall back if the pipeline master is
 * absent. */
int t800_camrx_set_sensor_mode(unsigned int sensor, u32 width, u32 height);

struct cam_buffer {
	struct vb2_v4l2_buffer	vb;
	struct list_head	node;
	dma_addr_t		dma;
};

struct t800_cam;

struct t800_cam_node {
	struct t800_cam		*cam;
	unsigned int		sensor;		/* 0 = rear IMX214, 1 = front OV8858 */
	const char		*name;

	/* V4L2 capture node */
	struct video_device	vdev;
	struct vb2_queue	vbq;
	spinlock_t		qlock;
	struct list_head	queued;		/* buffers ready for DMA */
	struct cam_buffer	*active;	/* buffer DMA writes now */
	bool			streaming;
	u32			sequence;
	bool			discard_first;

	/* Fixed sensor mode and current crop in it. */
	u32			sensor_w;
	u32			sensor_h;
	u32			cap_w;
	u32			cap_h;
	u32			cap_x;
	u32			cap_y;
	u32			cap_bpl;	/* bytes per line */
	u32			cap_size;	/* bpl * height */
	u32			pixelformat;
};

struct t800_cam {
	struct device		*dev;
	void __iomem		*win[T800_CAM_WIN_MAX];
	resource_size_t		win_len[T800_CAM_WIN_MAX];

	int			irq;
	u32			irq_count;
	u32			irq_status;	/* latched RAW_INT_STATUS */
	u32			irq_status2;
	u32			irq_status3;

	void			*buf_virt;	/* legacy buffer for the ioctl */
	dma_addr_t		buf_dma;
	size_t			buf_size;

	/* Where IMGO goes while userspace has no free buffer queued. */
	void			*starve_virt;
	dma_addr_t		starve_dma;
	size_t			starve_size;

	struct mutex		lock;		/* register access serialization */

	/* V4L2 capture nodes (t800_cam_v4l2.c), sharing one CAM_A/TG. */
	struct v4l2_device	v4l2_dev;
	struct mutex		vb_lock;
	struct t800_cam_node	nodes[T800_CAM_SENSORS];
	struct t800_cam_node	*active_node;
	u32			ctl_misc_saved;	/* CTL_MISC before we touched it */
};

/* Register access, serialised by cam->lock (cam_main.c). */
u32 t800_cam_rd(struct t800_cam *cam, unsigned int win, u32 off);
void t800_cam_wr(struct t800_cam *cam, unsigned int win, u32 off, u32 val);

/* Engine control implemented in cam_main.c, used by the V4L2 node. */
void t800_cam_hw_ungate(struct t800_cam *cam);
int t800_cam_hw_select_sensor(struct t800_cam *cam, unsigned int sensor);
void t800_cam_hw_reset(struct t800_cam *cam);
void t800_cam_hw_arm(struct t800_cam *cam, struct t800_cam_node *node,
		     dma_addr_t base);
void t800_cam_hw_start(struct t800_cam *cam);
void t800_cam_hw_stop(struct t800_cam *cam);
void t800_cam_hw_set_base(struct t800_cam *cam, dma_addr_t base);

/* V4L2 capture nodes (t800_cam_v4l2.c). */
int t800_cam_v4l2_register(struct t800_cam *cam);
void t800_cam_v4l2_unregister(struct t800_cam *cam);
void t800_cam_v4l2_isr(struct t800_cam_node *node, u32 status);

#endif /* _T800_CAM_PRIV_H_ */
