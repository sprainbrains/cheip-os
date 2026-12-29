/* SPDX-License-Identifier: GPL-2.0 */
/*
 * t800_cam - userspace ABI of the MT6771 capture-engine bring-up driver.
 *
 * The driver only owns the hardware windows, the CAM_A interrupt and one
 * coherent capture buffer; the register sequencing stays in userspace so it
 * can be changed without reflashing or reloading the module.
 */
#ifndef _T800_CAM_H_
#define _T800_CAM_H_

#include <linux/ioctl.h>
#include <linux/types.h>

#define T800_CAM_IOC_MAGIC 'C'

/* Register window indices, identical to the order of reg-names in DT. */
#define T800_CAM_WIN_CAMSYS	0
#define T800_CAM_WIN_CAM_A	1
#define T800_CAM_WIN_LARB6	2
#define T800_CAM_WIN_LARB3	3
#define T800_CAM_WIN_M4U	4
#define T800_CAM_WIN_SCPSYS	5
#define T800_CAM_WIN_SMI_COMMON	6
#define T800_CAM_WIN_CAM_UNI	7	/* cam1 = CAMTOP / RAWI input */
#define T800_CAM_WIN_SENINF	8	/* seninf top: active sensor mux route */
#define T800_CAM_WIN_MAX	9

struct t800_cam_reg {
	__u32 win;	/* T800_CAM_WIN_* */
	__u32 off;	/* byte offset inside the window */
	__u32 val;	/* in for WRITE, out for READ */
};

struct t800_cam_status {
	__u32 irq_count;		/* CAM_A interrupts seen */
	__u32 raw_int_status;		/* cam_a + 0x024 */
	__u32 raw_int2_status;		/* cam_a + 0x034 */
	__u32 raw_int3_status;		/* cam_a + 0x0c4 */
	__u32 imgo_err_stat;		/* cam_a + 0x1360 */
	__u32 tg_inter_st;		/* cam_a + 0x026c */
	__u32 ctl_en;			/* cam_a + 0x004 */
	__u32 ctl_dma_en;		/* cam_a + 0x008 */
	__u32 cg_con;			/* camsys + 0x000 */
	__u64 dma_addr;			/* IOVA/PA of the capture buffer */
	__u32 buf_size;
	__u32 reserved;
};

#define T800_CAM_IOCTL_REG_READ		_IOWR(T800_CAM_IOC_MAGIC, 0x01, struct t800_cam_reg)
#define T800_CAM_IOCTL_REG_WRITE	_IOW(T800_CAM_IOC_MAGIC, 0x02, struct t800_cam_reg)
#define T800_CAM_IOCTL_STATUS		_IOR(T800_CAM_IOC_MAGIC, 0x03, struct t800_cam_status)
/* IRQ bit fields are write-1-to-clear, so this only clears what is given. */
#define T800_CAM_IOCTL_IRQ_CLEAR	_IOW(T800_CAM_IOC_MAGIC, 0x04, __u32)

#endif /* _T800_CAM_H_ */
