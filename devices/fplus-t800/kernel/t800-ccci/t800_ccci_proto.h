/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Minimal MT6771 CCCI generation 6293 protocol definitions for the
 * Fplus T800 mainline port.  Layouts mirror the vendor ec-cct
 * (drivers/misc/mediatek/eccci) ABI observed on the stock 4.14 kernel.
 */
#ifndef T800_CCCI_PROTO_H
#define T800_CCCI_PROTO_H

#include <linux/types.h>

#define T800_CCCI_MAGIC_NUM		0xFFFFFFFFu
#define T800_CCCI_MTU			3456u	/* 3584 - 128 */
#define T800_CCCI_NET_RX_BUF		3584u
#define T800_CCCI_DBM_SIZE		160u
#define T800_CCCI_DBM_GUARD		8u
#define T800_CCCI_DBM_TOTAL		(T800_CCCI_DBM_SIZE + 2 * T800_CCCI_DBM_GUARD)
#define T800_CCCI_DBM_OFFSET		(64 * 1024 - T800_CCCI_DBM_TOTAL)
#define T800_CCCI_RUNTIME_AP_SIZE	0x800u
#define T800_CCCI_RUNTIME_MD_SIZE	0x800u
#define T800_CCCI_EE_SMEM_SIZE		(64 * 1024)

/* Control / system message ids (vendor enum in mtk_ccci_common.h). */
#define T800_MD_INIT_START_BOOT		0u
#define T800_MD_EX			4u
#define T800_MD_EX_REC_OK		6u
#define T800_MD_EX_PASS			8u
#define T800_MD_INIT_CHK_ID		0x5555FFFFu
#define T800_MD_EX			4u
#define T800_MD_EX_REC_OK		6u
#define T800_MD_EX_PASS			8u
#define T800_MD_EX_CHK_ID		0x45584350u
#define T800_MD_EX_REC_OK_CHK_ID	0x45524543u

/* CCCI logical channels (vendor enum CCCI_CH). */
#define T800_CH_CONTROL_RX		0
#define T800_CH_CONTROL_TX		1
#define T800_CH_SYSTEM_RX		2
#define T800_CH_SYSTEM_TX		3
#define T800_CH_PCM_RX			4
#define T800_CH_PCM_TX			5
#define T800_CH_UART1_RX		6
#define T800_CH_UART1_TX		8
#define T800_CH_UART2_RX		10
#define T800_CH_UART2_TX		12
#define T800_CH_FS_RX			14
#define T800_CH_FS_TX			15
#define T800_CH_RPC_RX			32
#define T800_CH_RPC_TX			33

/* RPC channel helpers (vendor port_rpc.c). */
#define T800_RPC_API_RESP_ID		0xffff0000u
#define T800_RPC_OP_GET_EINT_ATTR	0x4005u
#define T800_RPC_OP_GET_GPIO_ADC	0x4009u
#define T800_RPC_OP_CCMNI_DATA_PATH	0x400du
#define T800_RPC_OP_DTSI_QUERY		0x400eu
#define T800_RPC_REQ_PROP_VALUE		1u

/* Modem status events delivered through /dev/ccci_md1_sta. */
#define T800_MD_STA_EV_RESET_REQUEST	1
#define T800_MD_STA_EV_F_ASSERT_REQUEST	2
#define T800_MD_STA_EV_HS1		9
#define T800_MD_STA_EV_READY		10
#define T800_MD_STA_EV_EXCEPTION	11
#define T800_MD_STA_EV_STOP		12

/* Hardware queues (DATA_AT_CMD_Q etc. for MD_GENERATION >= 6293). */
#define T800_Q_CCMNI_TX			0
#define T800_Q_DATA_TX_ACK		1
#define T800_Q_DATA2			2
#define T800_Q_FSD			4
#define T800_Q_AT			5
#define T800_Q_CCISM_EXP		6

/* CCMNI netdevs: ccmni0..ccmni7 (vendor port table on gen 6293). */
#define T800_CCMNI_MAX			8

#define T800_CH_FEATURE_COUNT		64
#define T800_MD_FEATURE_QUERY_PATTERN	0x49434343u
#define T800_AP_FEATURE_QUERY_PATTERN	0x43434349u
#define T800_MD_RUNTIME_RESERVED_SIZE	152
#define T800_AP_RUNTIME_RESERVED_SIZE	120

/* Runtime feature support masks (vendor enum CCCI_RUNTIME_FEATURE_SUPPORT_TYPE). */
#define T800_FEAT_NOT_EXIST		0
#define T800_FEAT_NOT_SUPPORT		1
#define T800_FEAT_MUST_SUPPORT		2
#define T800_FEAT_OPTIONAL_SUPPORT	3
#define T800_FEAT_BACKWARD_COMPAT	4

/* Runtime feature ids (vendor enum MD_CCCI_RUNTIME_FEATURE_ID). */
#define T800_FEAT_BOOT_INFO			0
#define T800_FEAT_EXCEPTION_SHARE_MEMORY	1
#define T800_FEAT_CCIF_SHARE_MEMORY		2
#define T800_FEAT_SMART_LOGGING_SHARE_MEMORY	3
#define T800_FEAT_MD1MD3_SHARE_MEMORY		4
#define T800_FEAT_MISC_INFO_HIF_DMA_REMAP	5
#define T800_FEAT_MISC_INFO_RTC_32K_LESS	6
#define T800_FEAT_MISC_INFO_RANDOM_SEED_NUM	7
#define T800_FEAT_MISC_INFO_GPS_COCLOCK		8
#define T800_FEAT_MISC_INFO_SBP_ID		9
#define T800_FEAT_MISC_INFO_CCCI		10
#define T800_FEAT_MISC_INFO_CLIB_TIME		11
#define T800_FEAT_MISC_INFO_C2K			12
#define T800_FEAT_MD_IMAGE_START_MEMORY		13
#define T800_FEAT_CCISM_SHARE_MEMORY		14
#define T800_FEAT_CCB_SHARE_MEMORY		15
#define T800_FEAT_DHL_RAW_SHARE_MEMORY		16
#define T800_FEAT_DT_NETD_SHARE_MEMORY		17
#define T800_FEAT_DT_USB_SHARE_MEMORY		18
#define T800_FEAT_EE_AFTER_EPOF			19
#define T800_FEAT_AP_CCMNI_MTU			20
#define T800_FEAT_MISC_INFO_CUSTOMER_VAL	21
#define T800_FEAT_CCCI_FAST_HEADER		22
#define T800_FEAT_MISC_INFO_C2K_MEID		24
#define T800_FEAT_LWA_SHARE_MEMORY		25
#define T800_FEAT_AUDIO_RAW_SHARE_MEMORY	26
#define T800_FEAT_MULTI_MD_MPU			27
#define T800_FEAT_CCISM_SHARE_MEMORY_EXP	28
#define T800_FEAT_MD_PHY_CAPTURE		29
#define T800_FEAT_MD_CONSYS_SHARE_MEMORY	30
#define T800_FEAT_MD_USIP_SHARE_MEMORY		31
#define T800_FEAT_MD_MTEE_SHARE_MEMORY_ENABLE	32
#define T800_FEAT_MD_POS_SHARE_MEMORY		33
#define T800_FEAT_UDC_RAW_SHARE_MEMORY		34
#define T800_FEAT_MD_WIFI_PROXY_SHARE_MEMORY	35
#define T800_FEAT_NVRAM_CACHE_SHARE_MEMORY	36
#define T800_FEAT_SECURITY_SHARE_MEMORY		37
#define T800_FEAT_MD_MEM_AP_VIEW_INF		38

/* Vendor SMEM_USER_ID values (mtk_ccci_common.h, generation 6293). */
enum t800_smem_id {
	T800_SMEM_RAW_DBM = 0,
	T800_SMEM_CCB_DHL = 1,
	T800_SMEM_CCB_MD_MONITOR = 2,
	T800_SMEM_CCB_META = 3,
	T800_SMEM_RAW_CCB_CTRL = 4,
	T800_SMEM_RAW_DHL = 5,
	T800_SMEM_RAW_MDM = 6,
	T800_SMEM_RAW_NETD = 7,
	T800_SMEM_RAW_USB = 8,
	T800_SMEM_RAW_AUDIO = 9,
	T800_SMEM_RAW_DFD = 10,
	T800_SMEM_RAW_LWA = 11,
	T800_SMEM_RAW_MDCCCI_DBG = 12,
	T800_SMEM_RAW_MDSS_DBG = 13,
	T800_SMEM_RAW_RUNTIME_DATA = 14,
	T800_SMEM_RAW_FORCE_ASSERT = 15,
	T800_SMEM_CCISM_SCP = 16,
	T800_SMEM_RAW_MD2MD = 17,
	T800_SMEM_RAW_RESERVED = 18,
	T800_SMEM_CCISM_MCU = 19,
	T800_SMEM_CCISM_MCU_EXP = 20,
	T800_SMEM_SMART_LOGGING = 21,
	T800_SMEM_RAW_MD_CONSYS = 22,
	T800_SMEM_RAW_PHY_CAP = 23,
	T800_SMEM_RAW_USIP = 24,
	T800_SMEM_RESV_0 = 25,
	T800_SMEM_ALIGN_PADDING = 26,
	T800_SMEM_RAW_UDC_DATA = 27,
	T800_SMEM_RAW_UDC_DESCTAB = 28,
	T800_SMEM_RAW_AMMS_POS = 29,
	T800_SMEM_RAW_ALIGN_PADDING = 30,
	T800_SMEM_MD_WIFI_PROXY = 31,
	T800_SMEM_MD_NVRAM_CACHE = 32,
	T800_SMEM_LOW_POWER = 33,
	T800_SMEM_SECURITY_SMEM = 34,
	T800_SMEM_MAX
};

/* SMEM region flags. */
#define T800_SMF_CLR_RESET	BIT(0)
#define T800_SMF_NCLR_FIRST	BIT(1)
#define T800_SMF_MD3_RELATED	BIT(2)

/* CCCI packet header shared with the modem (16 bytes). */
struct t800_ccci_header {
	__le32 data[2];
	__le16 channel;
	__le16 seq_assert;
	__le32 reserved;
} __packed;

static inline u16 t800_hdr_seq(const struct t800_ccci_header *h)
{
	return le16_to_cpu(h->seq_assert) & 0x7fffu;
}

static inline u16 t800_hdr_assert(const struct t800_ccci_header *h)
{
	return le16_to_cpu(h->seq_assert) >> 15;
}

static inline void t800_hdr_set_seq(struct t800_ccci_header *h, u16 seq,
				    bool assert_bit)
{
	u16 v = (seq & 0x7fffu) | (assert_bit ? 0x8000u : 0);

	h->seq_assert = cpu_to_le16(v);
}

struct t800_feature_support {
	u8 raw;
} __packed;

static inline u8 t800_fs_mask(u8 raw) { return raw & 0x0f; }
static inline u8 t800_fs_ver(u8 raw) { return raw >> 4; }
static inline u8 t800_fs_make(u8 mask, u8 ver)
{
	return (mask & 0x0f) | ((ver & 0x0f) << 4);
}

struct t800_md_query_ap_feature {
	__le32 head_pattern;
	u8 feature_set[T800_CH_FEATURE_COUNT];
	__le32 tail_pattern;
	u8 reserved[T800_MD_RUNTIME_RESERVED_SIZE];
} __packed;

struct t800_ap_query_md_feature {
	__le32 head_pattern;
	u8 feature_set[T800_CH_FEATURE_COUNT];
	__le32 share_memory_support;
	__le32 ap_runtime_data_addr;
	__le32 ap_runtime_data_size;
	__le32 md_runtime_data_addr;
	__le32 md_runtime_data_size;
	__le32 set_md_mpu_start_addr;
	__le32 set_md_mpu_total_size;
	__le32 tail_pattern;
	u8 reserved[T800_AP_RUNTIME_RESERVED_SIZE];
} __packed;

struct t800_ap_query_md_feature_v2_1 {
	__le32 head_pattern;
	u8 feature_set[T800_CH_FEATURE_COUNT];
	__le32 share_memory_support;
	__le32 ap_runtime_data_addr;
	__le32 ap_runtime_data_size;
	__le32 md_runtime_data_addr;
	__le32 md_runtime_data_size;
	__le32 noncached_mpu_start_addr;
	__le32 noncached_mpu_total_size;
	__le32 cached_mpu_start_addr;
	__le32 cached_mpu_total_size;
	__le32 reserve_addr[12];
	__le32 tail_pattern;
} __packed;

struct t800_runtime_feature {
	u8 feature_id;
	u8 support_info;
	u8 reserved[2];
	__le32 data_len;
} __packed;

struct t800_runtime_boot_info {
	__le32 boot_channel;
	__le32 booting_start_id;
	__le32 boot_attributes;
	__le32 boot_ready_id;
} __packed;

struct t800_runtime_share_memory {
	__le32 addr;
	__le32 size;
} __packed;

struct t800_misc_info_element {
	__le32 feature[4];
} __packed;

#define T800_SHARE_MEMORY_SUPPORT_INTERNAL_MODEM	1u
#define T800_SHARE_MEMORY_SUPPORT_MULTI_MD_MPU		2u

/* CCIF SRAM layout offsets (generation 6293, SRAM size 512). */
#define T800_CCIF_SRAM_SIZE		512
#define T800_SRAM_DL_HEADER		0x00
#define T800_SRAM_MD_RT_DATA		0x10
#define T800_SRAM_UP_HEADER		0xf0
#define T800_SRAM_AP_RT_DATA		0x100

/* Ring queue count and per-queue sizes for generation 6293 (bytes). */
#define T800_QUEUE_NUM			8
static const unsigned int t800_rx_queue_size[T800_QUEUE_NUM] = {
	80 * 1024, 80 * 1024, 40 * 1024, 80 * 1024,
	20 * 1024, 20 * 1024, 64 * 1024, 0,
};
static const unsigned int t800_tx_queue_size[T800_QUEUE_NUM] = {
	128 * 1024, 40 * 1024, 8 * 1024, 40 * 1024,
	20 * 1024, 20 * 1024, 64 * 1024, 0,
};
static const unsigned int t800_rx_exp_queue_size[T800_QUEUE_NUM] = {
	12 * 1024, 32 * 1024, 8 * 1024, 0,
	0, 0, 8 * 1024, 0,
};
static const unsigned int t800_tx_exp_queue_size[T800_QUEUE_NUM] = {
	12 * 1024, 32 * 1024, 8 * 1024, 0,
	0, 0, 8 * 1024, 0,
};

/* Vendor ioctl numbers from the stock 4.14 kernel ABI. */
#define T800_IOC_GET_MD_STATE		0x80044301u
#define T800_IOC_GET_MD_INFO		0x80044308u
#define T800_IOC_GET_MD_EX_TYPE		0x80044309u
#define T800_IOC_GET_MD_TYPE		0x8004431fu
#define T800_IOC_GET_MD_TYPE_SAVING	0x80044321u
#define T800_IOC_GET_OTHER_MD_STATE	0x80044339u
#define T800_IOC_GET_MD_BOOT_MODE	0x8004433bu
#define T800_IOC_SMEM_BASE		0x80044330u
#define T800_IOC_SMEM_LEN		0x80044331u
#define T800_IOC_SMEM_GET_STATE		0x80044335u
#define T800_IOC_GET_CCB_CONFIG_LENGTH	0x8004433fu
#define T800_IOC_GET_MD_INFO_ALT	0x80044348u
#define T800_IOC_DO_STOP_MD		0x0000430cu
#define T800_IOC_DO_START_MD		0x0000430du
#define T800_IOC_SEND_RUNTIME_DATA	0x00004307u
#define T800_IOC_SEND_BATTERY_INFO	0x00004315u
#define T800_IOC_RELOAD_MD_TYPE		0x00004319u
#define T800_IOC_RESET_MD1_MD3_PCCIF	0x0000432du
#define T800_IOC_SET_MD_IMG_EXIST	0x4004431du
#define T800_IOC_SIM_LOCK_RANDOM_PATTERN 0x4004432eu
#define T800_IOC_SET_BOOT_DATA		0x4040432fu
#define T800_IOC_SET_EFUN		0x40044337u
#define T800_IOC_SET_HEADER		0x00004370u
#define T800_IOC_CLR_HEADER		0x00004371u
#define T800_IOC_CCB_CTRL_BASE		0x8004433du
#define T800_IOC_CCB_CTRL_LEN		0x8004433eu
#define T800_IOC_GET_CCB_CONFIG		0xc0184340u
#define T800_IOC_CCB_CTRL_OFFSET	0x80044341u
#define T800_IOC_CCB_CTRL_INFO		0xc0104347u
#define T800_IOC_GET_CCB_DEBUG_VAL	0xc00c4343u
#define T800_IOC_SMEM_TX_NOTIFY		0x40044332u
#define T800_IOC_SMEM_RX_POLL		0x80044333u
#define T800_IOC_SMEM_SET_STATE		0x40044334u

/* Vendor CCB ABI structures (must match stock 32-bit userspace layout). */
struct t800_ccb_config {
	__u32 user_id;
	__u8 core_id;
	__u8 pad[3];
	__u32 dl_page_size;
	__u32 ul_page_size;
	__u32 dl_buff_size;
	__u32 ul_buff_size;
} __packed;

struct t800_ccb_ctrl_info {
	__u32 user_id;
	__u32 ctrl_offset;
	__u32 ctrl_addr;
	__u32 ctrl_length;
} __packed;

struct t800_ccb_debug {
	__u32 buffer_id;
	__u32 page_id;
	__u32 value;
} __packed;

#endif /* T800_CCCI_PROTO_H */
