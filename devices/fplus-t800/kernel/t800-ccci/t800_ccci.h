/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef T800_CCCI_H
#define T800_CCCI_H

#include <linux/atomic.h>
#include <linux/io.h>
#include <linux/kobject.h>
#include <linux/list.h>
#include <linux/platform_device.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

#include "t800_ccci_hw.h"
#include "t800_ccci_uapi.h"
#include "t800_ccci_proto.h"

#define T800_CCCI_MD_DISABLED		0
#define T800_CCCI_MD_WAIT_HS1		2
#define T800_CCCI_MD_WAIT_HS2		3
#define T800_CCCI_MD_READY		4
#define T800_CCCI_MD_EXCEPTION		5

#define T800_MAX_REGIONS		32
#define T800_CCCI_NUM_CH		256
#define T800_CCCI_MAX_MD		5

struct t800_region {
	u32 id;
	u32 offset;
	u32 size;
	u32 flags;
	void __iomem *ap_vir;
	phys_addr_t ap_phy;
	u64 md_phy;
};

struct t800_ccci_mem {
	void __iomem *tag_vir;
	size_t tag_size;

	void __iomem *nc_vir;
	phys_addr_t nc_phys;
	size_t nc_size;
	u64 nc_md_base;

	void __iomem *c_vir;
	phys_addr_t c_phys;
	size_t c_size;
	u64 c_md_base;

	struct t800_region nc[T800_MAX_REGIONS];
	int nr_nc;
	struct t800_region cache[T800_MAX_REGIONS];
	int nr_cache;

	u64 md_img_base;
	u32 md_img_size;
	u32 phy_cap_size;
	u32 smem_cache_offset;
};

struct t800_ccci;
struct t800_ringbuf;
struct t800_cldma;
struct sk_buff;

struct t800_pkt {
	struct list_head list;
	size_t len;
	u8 data[] __aligned(8);
};

struct t800_port {
	struct t800_ccci *c;
	const char *name;
	int rx_ch;
	int tx_ch;
	int txq;
	int rxq;
	bool user_header;
	bool adjust_header;
	wait_queue_head_t wq;
	spinlock_t lock;
	struct list_head rxq_list;
	struct t800_pkt *cur;
	size_t cur_off;
};

struct t800_ccci {
	struct device *dev;
	int irq;
	int irq1;
	void __iomem *ap_io[T800_CCIF_AP_COUNT];
	void __iomem *md_io[T800_CCIF_MD_COUNT];

	struct t800_ccci_mem mem;

	/* Power/clock register windows. */
	void __iomem *topckgen;
	void __iomem *infracfg;
	void __iomem *spm;
	void __iomem *apmixed;
	void __iomem *md_pll;
	void __iomem *md_clksw;
	void __iomem *md_rgu;
	void __iomem *md_boot_slave;
	void __iomem *cldma_ao;
	void __iomem *cldma_pdn;
	void __iomem *md1_cfg;

	spinlock_t state_lock;
	wait_queue_head_t state_wq;
	int md_state;
	bool started;
	bool irq_requested;
	bool irq1_requested;
	bool multi_md_mpu;

	/* Boot data supplied by ccci_mdinit via CCCI_IOC_SET_BOOT_DATA. */
	u32 mdlg_mode;
	u32 sbp_code;
	u32 md_dump_flag;
	u32 md_boot_mode;

	u32 seq_tx[T800_CCCI_NUM_CH];
	s32 seq_rx[T800_CCCI_NUM_CH];

	/* CCMNI TX ring queues (MD may remap via RPC 0x400d). */
	int ccmni_txq[T800_CCMNI_MAX];

	/* CCIF ring buffers (normal and exception ring sets). */
	struct t800_ringbuf *rings[T800_QUEUE_NUM];
	struct t800_ringbuf *rings_exp[T800_QUEUE_NUM];
	spinlock_t ring_lock[T800_QUEUE_NUM];

	/* Deferred CCIF TX notification when the MD busy bit is still set. */
	struct delayed_work tx_notify_work;
	spinlock_t tx_notify_lock;
	unsigned long tx_notify_pending;

	struct work_struct irq_work;
	atomic_t pending_rings;
	atomic_t pending_sram;
	atomic_t pending_exc;

	/* CLDMA HIF (network data path). */
	struct t800_cldma *cldma;

	/* Character ports. */
	struct t800_port fs_port;
	struct t800_port ctl_port;
	struct t800_port aud_port;
	bool ports_inited;
};

/* Memory/tag parsing. */
int t800_ccci_mem_init(struct t800_ccci *c);
void t800_ccci_mem_exit(struct t800_ccci *c);
void __iomem *t800_ccci_smem(struct t800_ccci *c, u32 id, u32 *size);
u64 t800_ccci_smem_md_phy(struct t800_ccci *c, u32 id, u32 *size);
struct t800_region *t800_ccci_smem_region(struct t800_ccci *c, u32 id);
u64 t800_ccci_smem_extent_md_phy(struct t800_ccci *c, u32 *start, u32 *total);

/* Power/clock sequencing. */
int t800_ccci_power_init(struct t800_ccci *c);
void t800_ccci_power_exit(struct t800_ccci *c);
int t800_ccci_power_on(struct t800_ccci *c);
void t800_ccci_cldma_prepare(struct t800_ccci *c);

/* CLDMA HIF data path. */
int t800_cldma_init(struct t800_ccci *c);
void t800_cldma_exit(struct t800_ccci *c);
void t800_cldma_prepare(struct t800_ccci *c);
int t800_cldma_start(struct t800_ccci *c);
void t800_cldma_stop(struct t800_ccci *c);
bool t800_cldma_tx_ready(struct t800_ccci *c);
int t800_cldma_send_skb(struct t800_ccci *c, int qno, struct sk_buff *skb);
int t800_ccci_let_md_go(struct t800_ccci *c);
void t800_ccci_power_off(struct t800_ccci *c);

/* CCIF transport, IRQ and FSM. */
int t800_ccci_ccif_init(struct t800_ccci *c);
void t800_ccci_ccif_exit(struct t800_ccci *c);
int t800_ccci_start(struct t800_ccci *c);
void t800_ccci_stop(struct t800_ccci *c);
int t800_ccci_get_state(struct t800_ccci *c);
int t800_ccci_get_user_state(struct t800_ccci *c);
int t800_ccci_send_packet(struct t800_ccci *c, int qno, u16 channel,
			  const void *payload, size_t len);
int t800_ccci_send_raw(struct t800_ccci *c, int qno, const void *pkt,
		       size_t len);
int t800_ccci_get_ccmni_txq(struct t800_ccci *c, int idx);
struct t800_ccci *t800_ccci_get_instance(void);

typedef int (*t800_ccci_rx_cb_t)(void *ctx,
				 const struct t800_ccci_header *h,
				 const u8 *payload, size_t len);
int t800_ccci_register_rx(u16 channel, t800_ccci_rx_cb_t cb, void *ctx);
void t800_ccci_inject_net_rx(struct t800_ccci *c, u8 netif,
			     const u8 *payload, size_t len);
void t800_ccci_unregister_rx(u16 channel, t800_ccci_rx_cb_t cb, void *ctx);

/* Character device ABI and ports. */
int t800_ccci_uapi_init(struct t800_ccci *c);
void t800_ccci_uapi_exit(struct t800_ccci *c);
int t800_ccci_port_init(struct t800_ccci *c, struct t800_port *p,
			const char *name, int rx_ch, int tx_ch, int rxq, int txq,
			bool user_header);
void t800_ccci_port_exit(struct t800_port *p);
void t800_ccci_port_rx(struct t800_port *p, const u8 *data, size_t len);

/* ttyC0..C6. */
int t800_ccci_tty_init(struct t800_ccci *c);
void t800_ccci_tty_exit(void);
void t800_ccci_tty_rx(struct t800_ccci *c, const u8 *data, size_t len);

/* Status broadcast (ccci_md1_sta / ccci_mdx_sta). */
void t800_ccci_status_event(struct t800_ccci *c, int event_type,
			    const char *reason);

#endif /* T800_CCCI_H */
