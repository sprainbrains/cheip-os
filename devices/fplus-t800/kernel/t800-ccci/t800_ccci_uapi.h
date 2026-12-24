/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Observed vendor CCCI userspace ABI for the Fplus T800 mainline port.
 * Values come from stock 4.14 vmlinux and vendor ccci_mdinit/ccci_fsd/
 * libccci_util (see docs/ccci-mainline-abi.md). Keep numeric values stable:
 * the vendor binaries use them directly.
 */
#ifndef T800_CCCI_UAPI_H
#define T800_CCCI_UAPI_H

#include <linux/ioctl.h>
#include <linux/stringify.h>
#include <linux/types.h>

#define T800_CCCI_FS_DEV		"/dev/ccci_fs"
#define T800_CCCI_IOCTL_DEV(n)		"/dev/ccci_ioctl" __stringify(n)
#define T800_CCCI_CCB_CTRL_DEV		"/dev/ccci_ccb_ctrl"
#define T800_CCCI_CCB_MD_MON_DEV	"/dev/ccci_ccb_md_monitor"
#define T800_CCCI_CCB_DHL_DEV		"/dev/ccci_ccb_dhl"
#define T800_CCCI_CCB_META_DEV		"/dev/ccci_ccb_meta"
#define T800_CCCI_PCM_RX_DEV		"/dev/ccci_pcm_rx"
#define T800_CCCI_PCM_TX_DEV		"/dev/ccci_pcm_tx"
#define T800_CCCI_UEM_RX_DEV		"/dev/ccci_uem_rx"
#define T800_CCCI_UEM_TX_DEV		"/dev/ccci_uem_tx"
#define T800_CCCI_RAW_AUDIO_DEV		"/dev/ccci_raw_audio"
#define T800_CCCI_RAW_DHL_DEV		"/dev/ccci_raw_dhl"
#define T800_CCCI_RAW_MDM_DEV		"/dev/ccci_raw_mdm"
#define T800_CCCI_RAW_NETD_DEV		"/dev/ccci_raw_netd"
#define T800_CCCI_RAW_USB_DEV		"/dev/ccci_raw_usb"
#define T800_CCCI_MONITOR_DEV		"/dev/ccci_monitor"
#define T800_CCCI_RPC_DEV		"/dev/ccci_rpc"
#define T800_CCCI_AT_TTY_DEV		"/dev/ttyC0"

#define T800_CCCI_SYSFS_BOOT		"/sys/kernel/ccci/boot"
#define T800_CCCI_SYSFS_VERSION		"/sys/kernel/ccci/version"
#define T800_CCCI_SYSFS_KCFG		"/sys/kernel/ccci/kcfg_setting"
#define T800_CCCI_SYSFS_LK_MD		"/sys/kernel/ccci/lk_md"
#define T800_CCCI_NVRAM_MD1IMG		"/dev/block/by-name/md1img"
#define T800_CCCI_NVRAM_MD3IMG		"/dev/block/by-name/md3img"

/*
 * OBSERVED ioctl words. Names record encoding (R/W, magic, nr, size);
 * semantic names are mapped in docs/ccci-mainline-abi.md and are refined
 * by disassembling the matching kernel handlers.
 */
#define T800_CCCI_IOC_R_C_01_4		0x80044301u
#define T800_CCCI_IOC_R_C_08_4		0x80044308u
#define T800_CCCI_IOC_R_C_09_4		0x80044309u
#define T800_CCCI_IOC_R_C_0C_4		0x8004430Cu
#define T800_CCCI_IOC_R_C_15_4		0x80044315u
#define T800_CCCI_IOC_R_C_19_4		0x80044319u
#define T800_CCCI_IOC_R_C_1F_4		0x8004431Fu
#define T800_CCCI_IOC_R_C_21_4		0x80044321u
#define T800_CCCI_IOC_R_C_30_4		0x80044330u
#define T800_CCCI_IOC_R_C_35_4		0x80044335u
#define T800_CCCI_IOC_R_C_39_4		0x80044339u
#define T800_CCCI_IOC_R_C_3B_4		0x8004433Bu
#define T800_CCCI_IOC_R_C_3F_4		0x8004433Fu
#define T800_CCCI_IOC_R_C_48_4		0x80044348u
#define T800_CCCI_IOC_W_C_1D_4		0x4004431Du
#define T800_CCCI_IOC_W_C_2E_4		0x4004432Eu
#define T800_CCCI_IOC_W_C_32_4		0x40044332u
#define T800_CCCI_IOC_W_C_37_4		0x40044337u
#define T800_CCCI_IOC_W_C_40_4		0x40044340u
#define T800_CCCI_IOC_W_C_2F_64		0x4040432Fu
#define T800_CCCI_IOC_RW_C_40_24		0xC0184340u
#define T800_CCCI_IOC_RW_C_47_16		0xC0104347u
#define T800_CCCI_IOC_R_B_02_4		0x80044202u
#define T800_CCCI_IOC_R_B_03_4		0x80044203u

enum t800_ccci_md_state {
	T800_CCCI_MD_STATE_STOP = 0,
	T800_CCCI_MD_STATE_READY = 4,
	T800_CCCI_MD_STATE_EXCEPTION = 5,
};

/* Boot string is "md1:<state> | md2:n/a | md3:n/a | md4:n/a | md5:n/a". */
#define T800_CCCI_SYSFS_BOOT_FMT	"md1:%d | md2:n/a | md3:n/a | md4:n/a | md5:n/a\n"

/* shared limits used by the driver and userspace helper */
#define T800_CCCI_MAX_CHANNELS		4
#define T800_CCCI_MAX_MD		5

#endif /* T800_CCCI_UAPI_H */
