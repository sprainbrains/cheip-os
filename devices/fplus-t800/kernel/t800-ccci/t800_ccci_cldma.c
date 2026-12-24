// SPDX-License-Identifier: GPL-2.0-only
/*
 * T800 CLDMA HIF data path (gen 6293).
 *
 * The stock MT6771 modem uses CLDMA (HIF 0) for CCMNI network data while
 * AT/FS/RPC stay on CCIF (HIF 1).  This is a compact implementation of the
 * vendor GPD/BD ring model: four TX queues (queues 0..3) and one RX queue
 * (queue 0) over coherent descriptor memory.
 */
#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/irqdomain.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/skbuff.h>
#include <linux/netdevice.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

#include "t800_ccci.h"

#define T800_CLDMA_TXQ_NUM	4
#define T800_CLDMA_RXQ_NUM	1
#define T800_CLDMA_TX_RING_LEN	256
#define T800_CLDMA_RX_RING_LEN	512
#define T800_CLDMA_RX_BUF_SIZE	3584
#define T800_CLDMA_MAX_BD	(MAX_SKB_FRAGS + 1)
#define T800_CLDMA_ALL_QUEUES	0x0f

/* CLDMA register offsets (MT6771 gen6293, see vendor cldma_reg.h). */
#define CLDMA_SO_CFG		0x0400
#define CLDMA_SO_START_ADDR0	0x0404
#define CLDMA_SO_START_4MSB	0x040c
#define CLDMA_SO_STATUS		0x0414
#define CLDMA_DL_MTU_SIZE	0x0418
#define CLDMA_SO_RESUME_CMD	0x0408
#define CLDMA_SO_START_CMD	0x0404
#define CLDMA_SO_STOP_CMD	0x040c
#define CLDMA_UL_START_CMD	0x0030
#define CLDMA_UL_RESUME_CMD	0x0034
#define CLDMA_UL_STOP_CMD	0x0038
#define CLDMA_UL_STATUS		0x0028
#define CLDMA_UL_START_4MSB	0x0010
#define CLDMA_UL_START_BK0	0x0004
#define CLDMA_UL_START_BK_4MSB	0x0014
#define CLDMA_L2TISAR0		0x0800
#define CLDMA_L2TIMR0		0x0804
#define CLDMA_L2TIMCR0		0x0808
#define CLDMA_L2TIMSR0		0x080c
#define CLDMA_L2RISAR0		0x0830
#define CLDMA_L2RIMR0		0x0800
#define CLDMA_L2RIMCR0		0x0804
#define CLDMA_L2RIMSR0		0x0808
#define CLDMA_IP_BUSY		0x0860

#define CLDMA_TX_DONE_MASK	0x0000000f
#define CLDMA_RX_DONE_MASK	0x00000003
#define CLDMA_RX_MASK_ALL	0x00000007

struct t800_cldma_tgpd {
	u8 gpd_flags;
	u8 non_used;
	u8 msb;
	u8 netif;
	__le32 next_gpd_ptr;
	__le32 data_buff_bd_ptr;
	__le16 data_buff_len;
	__le16 psn;
} __packed;

struct t800_cldma_tbd {
	u8 bd_flags;
	u8 non_used;
	u8 msb;
	u8 non_used2;
	__le32 next_bd_ptr;
	__le32 data_buff_ptr;
	__le16 data_buff_len;
	__le16 non_used3;
} __packed;

struct t800_cldma_rgpd {
	u8 gpd_flags;
	u8 non_used;
	__le16 data_allow_len;
	__le32 next_gpd_ptr;
	__le32 data_buff_bd_ptr;
	__le16 data_buff_len;
	u8 msb;
	u8 non_used2;
} __packed;

struct t800_cldma_bd_meta {
	dma_addr_t dma;
	unsigned int len;
	bool mapped;
};

struct t800_cldma_tx_slot {
	struct sk_buff *skb;
	struct t800_cldma_bd_meta bds[T800_CLDMA_MAX_BD];
};

struct t800_cldma_txq {
	struct t800_cldma_tgpd *gpd;
	dma_addr_t gpd_dma;
	struct t800_cldma_tbd *bd;
	dma_addr_t bd_dma;
	struct t800_cldma_tx_slot *slots;
	int xmit_idx;
	int done_idx;
	int budget;
	spinlock_t lock;
};

struct t800_cldma_rx_slot {
	void *buf;
	dma_addr_t dma;
};

struct t800_cldma_rxq {
	struct t800_cldma_rgpd *gpd;
	dma_addr_t gpd_dma;
	struct t800_cldma_rx_slot *slots;
	int done_idx;
};

struct t800_cldma {
	struct t800_ccci *c;
	void __iomem *ao;
	void __iomem *pdn;
	int irq;
	bool irq_requested;
	bool irq_enabled;
	bool started;
	bool txq_started;
	u32 txq_active;
	u32 rxq_active;
	struct t800_cldma_txq txq[T800_CLDMA_TXQ_NUM];
	struct t800_cldma_rxq rxq;
	struct work_struct work;
	spinlock_t hw_lock;
};

static inline u32 t800_cldma_read(void __iomem *base, u32 off)
{
	return readl(base + off);
}

static inline void t800_cldma_write(void __iomem *base, u32 off, u32 val)
{
	writel(val, base + off);
}

static void t800_cldma_rx_mask_write(struct t800_cldma *d, u32 off, u32 val)
{
	u32 other = (off == CLDMA_L2RIMSR0) ? CLDMA_L2RIMCR0 :
		    (off == CLDMA_L2RIMCR0) ? CLDMA_L2RIMSR0 : 0;

	if (other) {
		u32 v = t800_cldma_read(d->ao, other);

		v &= ~val;
		t800_cldma_write(d->ao, other, v);
	}
	t800_cldma_write(d->ao, off, val);
}

static inline u32 t800_cldma_gather(u32 reg)
{
	u32 out = 0;
	int i = 0;

	while (reg) {
		out |= ((reg & 0x1) << i);
		reg >>= 8;
		i++;
	}
	return out;
}

static inline u32 t800_cldma_scatter(u32 reg)
{
	u32 out = 0;
	int i = 0;

	while (reg && i < 4) {
		out |= ((reg & 0x1) << (8 * i));
		reg >>= 1;
		i++;
	}
	return out;
}

static void t800_cldma_set_ptr(u8 *msb, __le32 *lo, dma_addr_t addr,
			       bool data_ptr)
{
	*lo = cpu_to_le32((u32)addr);
	if (data_ptr)
		*msb = (*msb & 0xf0) | ((u8)((addr >> 32) & 0xf));
	else
		*msb = (*msb & 0x0f) | ((u8)(((addr >> 32) & 0xf) << 4));
}

static void t800_cldma_tgpd_set_data(struct t800_cldma_tgpd *g, dma_addr_t a)
{
	t800_cldma_set_ptr(&g->msb, &g->data_buff_bd_ptr, a, true);
}

static void t800_cldma_tgpd_set_next(struct t800_cldma_tgpd *g, dma_addr_t a)
{
	t800_cldma_set_ptr(&g->msb, &g->next_gpd_ptr, a, false);
}

static void t800_cldma_tbd_set_data(struct t800_cldma_tbd *b, dma_addr_t a)
{
	t800_cldma_set_ptr(&b->msb, &b->data_buff_ptr, a, true);
}

static void t800_cldma_tbd_set_next(struct t800_cldma_tbd *b, dma_addr_t a)
{
	t800_cldma_set_ptr(&b->msb, &b->next_bd_ptr, a, false);
}

static void t800_cldma_rgpd_set_data(struct t800_cldma_rgpd *g, dma_addr_t a)
{
	t800_cldma_set_ptr(&g->msb, &g->data_buff_bd_ptr, a, true);
}

static void t800_cldma_rgpd_set_next(struct t800_cldma_rgpd *g, dma_addr_t a)
{
	t800_cldma_set_ptr(&g->msb, &g->next_gpd_ptr, a, false);
}

static int t800_cldma_map_irq(struct device *dev, u32 spi, int *out)
{
	struct irq_fwspec fwspec = { };
	struct device_node *intc;
	unsigned int type = IRQ_TYPE_LEVEL_HIGH;
	int virq, ret;

	intc = of_find_compatible_node(NULL, NULL, "mediatek,mt8183-sysirq");
	if (!intc)
		intc = of_find_compatible_node(NULL, NULL,
					       "mediatek,mt6577-sysirq");
	if (!intc)
		intc = of_find_compatible_node(NULL, NULL, "arm,gic-v3");
	if (!intc) {
		dev_err(dev, "cldma: no interrupt controller\n");
		return -ENODEV;
	}
	fwspec.fwnode = of_fwnode_handle(intc);
	fwspec.param_count = 3;
	fwspec.param[0] = 0;
	fwspec.param[1] = spi;
	fwspec.param[2] = type;
	virq = irq_create_fwspec_mapping(&fwspec);
	of_node_put(intc);
	if (!virq)
		return -EINVAL;
	ret = irq_set_irq_type(virq, type);
	if (ret)
		dev_warn(dev, "cldma: irq_set_type failed %d\n", ret);
	*out = virq;
	dev_info(dev, "cldma irq mapped: virq=%d spi=0x%x high\n", virq, spi);
	return 0;
}

static void t800_cldma_free_tx_slot(struct t800_cldma *d,
				    struct t800_cldma_txq *q, int idx)
{
	struct t800_cldma_tx_slot *slot = &q->slots[idx];
	int i;

	for (i = 0; i < T800_CLDMA_MAX_BD; i++) {
		if (slot->bds[i].mapped) {
			dma_unmap_single(d->c->dev, slot->bds[i].dma,
					 slot->bds[i].len, DMA_TO_DEVICE);
			slot->bds[i].mapped = false;
		}
	}
	if (slot->skb) {
		dev_kfree_skb_any(slot->skb);
		slot->skb = NULL;
	}
}

static void t800_cldma_reset_rings(struct t800_ccci *c)
{
	struct t800_cldma *d = c->cldma;
	struct t800_cldma_txq *q;
	int qi, i, j;

	if (!d)
		return;
	for (qi = 0; qi < T800_CLDMA_TXQ_NUM; qi++) {
		q = &d->txq[qi];
		spin_lock_bh(&q->lock);
		for (i = 0; i < T800_CLDMA_TX_RING_LEN; i++) {
			t800_cldma_free_tx_slot(d, q, i);
			q->gpd[i].gpd_flags = 0x82;
			q->gpd[i].non_used = 0;
			q->gpd[i].data_buff_len = 0;
			q->gpd[i].psn = 0;
			for (j = 0; j < T800_CLDMA_MAX_BD; j++) {
				struct t800_cldma_tbd *bd =
					&q->bd[i * T800_CLDMA_MAX_BD + j];

				bd->bd_flags = (j == T800_CLDMA_MAX_BD - 1) ?
					0x1 : 0;
				bd->non_used = 0;
				bd->data_buff_len = 0;
			}
		}
		q->xmit_idx = 0;
		q->done_idx = 0;
		q->budget = T800_CLDMA_TX_RING_LEN;
		spin_unlock_bh(&q->lock);
	}
	for (i = 0; i < T800_CLDMA_RX_RING_LEN; i++) {
		d->rxq.gpd[i].gpd_flags = 0x81;
		d->rxq.gpd[i].non_used = 0;
		d->rxq.gpd[i].data_buff_len = 0;
	}
	d->rxq.done_idx = 0;
	dma_wmb();
}

static int t800_cldma_alloc_rings(struct t800_ccci *c)
{
	struct t800_cldma *d = c->cldma;
	struct device *dev = c->dev;
	size_t gpd_size, bd_size;
	int qi, i, j;

	gpd_size = T800_CLDMA_TX_RING_LEN * sizeof(struct t800_cldma_tgpd);
	bd_size = T800_CLDMA_TX_RING_LEN * T800_CLDMA_MAX_BD *
		  sizeof(struct t800_cldma_tbd);

	for (qi = 0; qi < T800_CLDMA_TXQ_NUM; qi++) {
		struct t800_cldma_txq *q = &d->txq[qi];

		spin_lock_init(&q->lock);
		q->slots = kcalloc(T800_CLDMA_TX_RING_LEN,
				   sizeof(*q->slots), GFP_KERNEL);
		if (!q->slots)
			return -ENOMEM;
		q->gpd = dma_alloc_coherent(dev, gpd_size, &q->gpd_dma,
					    GFP_KERNEL);
		q->bd = dma_alloc_coherent(dev, bd_size, &q->bd_dma,
					   GFP_KERNEL);
		if (!q->gpd || !q->bd) {
			dev_err(dev, "cldma: TX ring %d alloc failed\n", qi);
			return -ENOMEM;
		}
		memset(q->gpd, 0, gpd_size);
		memset(q->bd, 0, bd_size);
		for (i = 0; i < T800_CLDMA_TX_RING_LEN; i++) {
			struct t800_cldma_tgpd *g = &q->gpd[i];
			dma_addr_t next_gpd = q->gpd_dma +
				((i + 1) % T800_CLDMA_TX_RING_LEN) *
				sizeof(*g);
			dma_addr_t first_bd = q->bd_dma +
				i * T800_CLDMA_MAX_BD * sizeof(struct t800_cldma_tbd);

			g->gpd_flags = 0x82; /* IOC | BDP */
			g->non_used = 0;
			g->msb = 0;
			g->netif = 0;
			t800_cldma_tgpd_set_next(g, next_gpd);
			t800_cldma_tgpd_set_data(g, first_bd);
			g->data_buff_len = 0;
			g->psn = 0;
			for (j = 0; j < T800_CLDMA_MAX_BD; j++) {
				struct t800_cldma_tbd *bd =
					&q->bd[i * T800_CLDMA_MAX_BD + j];
				dma_addr_t bd_addr = q->bd_dma +
					(i * T800_CLDMA_MAX_BD + j) *
					sizeof(*bd);

				bd->bd_flags = (j == T800_CLDMA_MAX_BD - 1) ?
					0x1 : 0; /* EOL */
				bd->non_used = 0;
				bd->msb = 0;
				bd->non_used2 = 0;
				if (j < T800_CLDMA_MAX_BD - 1) {
					dma_addr_t next_bd = q->bd_dma +
						(i * T800_CLDMA_MAX_BD + j + 1) *
						sizeof(*bd);

					t800_cldma_tbd_set_next(bd, next_bd);
				} else {
					t800_cldma_tbd_set_next(bd, 0);
				}
				t800_cldma_tbd_set_data(bd, 0);
				bd->data_buff_len = 0;
				bd->non_used3 = 0;
				bd->bd_flags |= 0;
				(void)bd_addr;
			}
		}
		q->xmit_idx = 0;
		q->done_idx = 0;
		q->budget = T800_CLDMA_TX_RING_LEN;
	}

	{
		struct t800_cldma_rxq *rq = &d->rxq;
		size_t rgpd_size = T800_CLDMA_RX_RING_LEN *
				   sizeof(struct t800_cldma_rgpd);

		rq->slots = kcalloc(T800_CLDMA_RX_RING_LEN,
				    sizeof(*rq->slots), GFP_KERNEL);
		if (!rq->slots)
			return -ENOMEM;
		rq->gpd = dma_alloc_coherent(dev, rgpd_size, &rq->gpd_dma,
					     GFP_KERNEL);
		if (!rq->gpd)
			return -ENOMEM;
		memset(rq->gpd, 0, rgpd_size);
		for (i = 0; i < T800_CLDMA_RX_RING_LEN; i++) {
			struct t800_cldma_rgpd *g = &rq->gpd[i];
			dma_addr_t next_gpd = rq->gpd_dma +
				((i + 1) % T800_CLDMA_RX_RING_LEN) *
				sizeof(*g);

			rq->slots[i].buf = dma_alloc_coherent(dev,
				T800_CLDMA_RX_BUF_SIZE, &rq->slots[i].dma,
				GFP_KERNEL);
			if (!rq->slots[i].buf) {
				dev_err(dev, "cldma: RX buffer %d alloc failed\n", i);
				return -ENOMEM;
			}
			memset(rq->slots[i].buf, 0, T800_CLDMA_RX_BUF_SIZE);
			g->gpd_flags = 0x81; /* IOC | HWO */
			g->non_used = 0;
			g->data_allow_len = cpu_to_le16(T800_CLDMA_RX_BUF_SIZE);
			t800_cldma_rgpd_set_next(g, next_gpd);
			t800_cldma_rgpd_set_data(g, rq->slots[i].dma);
			g->data_buff_len = 0;
			g->non_used2 = 0;
		}
		rq->done_idx = 0;
	}
	dma_wmb();
	dev_info(dev, "cldma: rings ready txq=%d x %d gpd/rx %d x %u\n",
		 T800_CLDMA_TXQ_NUM, T800_CLDMA_TX_RING_LEN,
		 T800_CLDMA_RX_RING_LEN, T800_CLDMA_RX_BUF_SIZE);
	return 0;
}

static void t800_cldma_free_rings(struct t800_ccci *c)
{
	struct t800_cldma *d = c->cldma;
	int qi, i;

	if (!d)
		return;
	for (qi = 0; qi < T800_CLDMA_TXQ_NUM; qi++) {
		struct t800_cldma_txq *q = &d->txq[qi];

		if (q->slots) {
			for (i = 0; i < T800_CLDMA_TX_RING_LEN; i++)
				t800_cldma_free_tx_slot(d, q, i);
			kfree(q->slots);
			q->slots = NULL;
		}
		if (q->gpd) {
			dma_free_coherent(c->dev,
				T800_CLDMA_TX_RING_LEN * sizeof(*q->gpd),
				q->gpd, q->gpd_dma);
			q->gpd = NULL;
		}
		if (q->bd) {
			dma_free_coherent(c->dev,
				T800_CLDMA_TX_RING_LEN * T800_CLDMA_MAX_BD *
				sizeof(*q->bd), q->bd, q->bd_dma);
			q->bd = NULL;
		}
	}
	if (d->rxq.slots) {
		for (i = 0; i < T800_CLDMA_RX_RING_LEN; i++) {
			if (d->rxq.slots[i].buf) {
				dma_free_coherent(c->dev,
					T800_CLDMA_RX_BUF_SIZE,
					d->rxq.slots[i].buf,
					d->rxq.slots[i].dma);
				d->rxq.slots[i].buf = NULL;
			}
		}
		kfree(d->rxq.slots);
		d->rxq.slots = NULL;
	}
	if (d->rxq.gpd) {
		dma_free_coherent(c->dev,
			T800_CLDMA_RX_RING_LEN * sizeof(*d->rxq.gpd),
			d->rxq.gpd, d->rxq.gpd_dma);
		d->rxq.gpd = NULL;
	}
}

static void t800_cldma_tx_collect(struct t800_cldma *d, int qi)
{
	struct t800_cldma_txq *q = &d->txq[qi];
	unsigned long flags;

	spin_lock_irqsave(&q->lock, flags);
	while (1) {
		struct t800_cldma_tx_slot *slot = &q->slots[q->done_idx];
		struct t800_cldma_tgpd *g = &q->gpd[q->done_idx];

		dma_rmb();
		if (!slot->skb || (READ_ONCE(g->gpd_flags) & 0x1))
			break;
		t800_cldma_free_tx_slot(d, q, q->done_idx);
		q->budget++;
		q->done_idx = (q->done_idx + 1) % T800_CLDMA_TX_RING_LEN;
	}
	spin_unlock_irqrestore(&q->lock, flags);
}

static void t800_cldma_tx_resume_pending(struct t800_cldma *d, int qi)
{
	struct t800_cldma_txq *q = &d->txq[qi];
	unsigned long flags;
	int prev = (q->xmit_idx + T800_CLDMA_TX_RING_LEN - 1) %
		   T800_CLDMA_TX_RING_LEN;
	bool pending;

	spin_lock_irqsave(&q->lock, flags);
	pending = q->slots[prev].skb &&
		  (READ_ONCE(q->gpd[prev].gpd_flags) & 0x1);
	spin_unlock_irqrestore(&q->lock, flags);
	if (!pending)
		return;
	spin_lock_irqsave(&d->hw_lock, flags);
	if (d->started && (d->txq_active & (1 << qi))) {
		u32 st = t800_cldma_read(d->pdn, CLDMA_UL_STATUS);

		if (!(st & (1 << qi))) {
			if (d->txq_started) {
				t800_cldma_write(d->pdn, CLDMA_UL_RESUME_CMD,
						 1 << qi);
				(void)t800_cldma_read(d->pdn,
						      CLDMA_UL_RESUME_CMD);
			} else {
				t800_cldma_write(d->pdn, CLDMA_UL_START_CMD,
						 T800_CLDMA_ALL_QUEUES);
				(void)t800_cldma_read(d->pdn,
						      CLDMA_UL_START_CMD);
				d->txq_started = true;
			}
		}
	}
	spin_unlock_irqrestore(&d->hw_lock, flags);
}

static int t800_cldma_rx_collect(struct t800_cldma *d)
{
	struct t800_cldma_rxq *rq = &d->rxq;
	struct t800_ccci *c = d->c;
	unsigned long flags;
	int count = 0;

	while (count < 256) {
		struct t800_cldma_rgpd *g = &rq->gpd[rq->done_idx];
		struct t800_cldma_rx_slot *s = &rq->slots[rq->done_idx];
		u16 len;

		dma_rmb();
		if (READ_ONCE(g->gpd_flags) & 0x1)
			break;
		len = le16_to_cpu(g->data_buff_len);
		if (len >= 4 && len <= T800_CLDMA_RX_BUF_SIZE) {
			u8 *data = s->buf;
			u8 netif = data[3] & 0x1f;

			if (netif < 2)
				t800_ccci_inject_net_rx(c, netif, data + 4,
							len - 4);
		}
		/* Re-arm the same coherent buffer. */
		g->data_buff_len = 0;
		dma_wmb();
		WRITE_ONCE(g->gpd_flags, 0x81);
		dma_wmb();
		rq->done_idx = (rq->done_idx + 1) % T800_CLDMA_RX_RING_LEN;
		count++;
	}

	spin_lock_irqsave(&d->hw_lock, flags);
	if (d->started && (d->rxq_active & 1)) {
		u32 st = t800_cldma_read(d->ao, CLDMA_SO_STATUS);

		if (!(st & 1)) {
			t800_cldma_write(d->pdn, CLDMA_SO_RESUME_CMD, 1);
			(void)t800_cldma_read(d->pdn, CLDMA_SO_RESUME_CMD);
		}
		/* Clear CLDMA IP busy (write back value) to let MD sleep. */
		t800_cldma_write(d->pdn, CLDMA_IP_BUSY,
				 t800_cldma_read(d->pdn, CLDMA_IP_BUSY));
	}
	spin_unlock_irqrestore(&d->hw_lock, flags);
	return count;
}

static void t800_cldma_work_fn(struct work_struct *work)
{
	struct t800_cldma *d = container_of(work, struct t800_cldma, work);
	unsigned long flags;
	int qi;

	for (qi = 0; qi < T800_CLDMA_TXQ_NUM; qi++) {
		t800_cldma_tx_collect(d, qi);
		t800_cldma_tx_resume_pending(d, qi);
	}
	t800_cldma_rx_collect(d);

	/* Re-enable RX L2 interrupt masks. */
	spin_lock_irqsave(&d->hw_lock, flags);
	if (d->started) {
		t800_cldma_rx_mask_write(d, CLDMA_L2RIMCR0,
					 CLDMA_RX_MASK_ALL);
		t800_cldma_write(d->pdn, CLDMA_L2TIMCR0,
				 CLDMA_TX_DONE_MASK);
	}
	spin_unlock_irqrestore(&d->hw_lock, flags);
}

static irqreturn_t t800_cldma_isr(int irq, void *data)
{
	struct t800_cldma *d = data;
	u32 tisa, risa, rimr, pending_rx;
	unsigned long flags;
	bool todo = false;

	tisa = t800_cldma_read(d->pdn, CLDMA_L2TISAR0);
	if (tisa) {
		t800_cldma_write(d->pdn, CLDMA_L2TISAR0, tisa);
		todo = true;
	}
	risa = t800_cldma_gather(t800_cldma_read(d->pdn, CLDMA_L2RISAR0));
	rimr = t800_cldma_read(d->ao, CLDMA_L2RIMR0);
	pending_rx = risa & ~rimr;
	if (pending_rx & CLDMA_RX_DONE_MASK) {
		spin_lock_irqsave(&d->hw_lock, flags);
		t800_cldma_write(d->pdn, CLDMA_L2RISAR0,
				 t800_cldma_scatter(pending_rx));
		t800_cldma_rx_mask_write(d, CLDMA_L2RIMSR0,
					 CLDMA_RX_MASK_ALL);
		t800_cldma_write(d->pdn, CLDMA_IP_BUSY,
				 t800_cldma_read(d->pdn, CLDMA_IP_BUSY));
		spin_unlock_irqrestore(&d->hw_lock, flags);
		todo = true;
	}
	if (todo)
		schedule_work(&d->work);
	return IRQ_HANDLED;
}

int t800_cldma_init(struct t800_ccci *c)
{
	struct t800_cldma *d;
	struct device *dev = c->dev;
	int ret;

	if (c->cldma)
		return 0;
	d = kzalloc(sizeof(*d), GFP_KERNEL);
	if (!d)
		return -ENOMEM;
	d->c = c;
	spin_lock_init(&d->hw_lock);
	INIT_WORK(&d->work, t800_cldma_work_fn);
	c->cldma = d;
	d->ao = c->cldma_ao;
	/* 0x1021b000 is the CLDMA AP power-domain register block. */
	d->pdn = devm_ioremap(dev, 0x1021b000, 0x1000);
	if (!d->ao || !d->pdn) {
		dev_err(dev, "cldma: register mapping failed\n");
		ret = -ENOMEM;
		goto err;
	}
	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		dev_warn(dev, "cldma: dma_set_mask 32-bit failed %d\n", ret);
	ret = t800_cldma_map_irq(dev, 0xad, &d->irq);
	if (ret)
		goto err;
	ret = request_irq(d->irq, t800_cldma_isr, 0, "t800-cldma", d);
	if (ret) {
		dev_err(dev, "cldma: request_irq %d failed %d\n", d->irq, ret);
		irq_dispose_mapping(d->irq);
		d->irq = 0;
		goto err;
	}
	d->irq_requested = true;
	/* Keep the CLDMA IRQ masked until cldma_start() is called. */
	disable_irq(d->irq);
	ret = t800_cldma_alloc_rings(c);
	if (ret)
		goto err_irq;
	return 0;

err_irq:
	if (d->irq_requested) {
		free_irq(d->irq, d);
		irq_dispose_mapping(d->irq);
		d->irq_requested = false;
		d->irq = 0;
	}
err:
	t800_cldma_free_rings(c);
	if (c->cldma == d)
		c->cldma = NULL;
	kfree(d);
	return ret;
}

void t800_cldma_exit(struct t800_ccci *c)
{
	struct t800_cldma *d = c->cldma;

	if (!d)
		return;
	t800_cldma_stop(c);
	if (d->irq_requested) {
		free_irq(d->irq, d);
		irq_dispose_mapping(d->irq);
		d->irq_requested = false;
		d->irq = 0;
	}
	t800_cldma_free_rings(c);
	c->cldma = NULL;
	kfree(d);
}

void t800_cldma_prepare(struct t800_ccci *c)
{
	struct t800_cldma *d = c->cldma;

	if (!d)
		return;
	t800_cldma_reset_rings(c);
}

int t800_cldma_start(struct t800_ccci *c)
{
	struct t800_cldma *d = c->cldma;
	unsigned long flags;
	int qi;
	u32 v;

	if (!d || !d->pdn)
		return -ENODEV;

	spin_lock_irqsave(&d->hw_lock, flags);
	/* Config from vendor cldma_reset(): MTU and SO DMA enable. */
	t800_cldma_write(d->ao, CLDMA_DL_MTU_SIZE, T800_CLDMA_RX_BUF_SIZE);
	v = t800_cldma_read(d->ao, CLDMA_SO_CFG);
	t800_cldma_write(d->ao, CLDMA_SO_CFG, v | 0x1);

	/* Program TX/RX ring start addresses. */
	for (qi = 0; qi < T800_CLDMA_TXQ_NUM; qi++) {
		dma_addr_t addr = d->txq[qi].gpd_dma;

		t800_cldma_write(d->pdn, qi * 4, (u32)addr);
		t800_cldma_write(d->pdn, CLDMA_UL_START_BK0 + qi * 4,
				 (u32)addr);
		v = t800_cldma_read(d->pdn, CLDMA_UL_START_4MSB);
		v &= ~(0xf << (qi * 4));
		v |= (u32)(((addr >> 32) & 0xf) << (qi * 4));
		t800_cldma_write(d->pdn, CLDMA_UL_START_4MSB, v);
		v = t800_cldma_read(d->ao, CLDMA_UL_START_BK_4MSB);
		v &= ~(0xf << (qi * 4));
		v |= (u32)(((addr >> 32) & 0xf) << (qi * 4));
		t800_cldma_write(d->ao, CLDMA_UL_START_BK_4MSB, v);
	}
	t800_cldma_write(d->ao, CLDMA_SO_START_ADDR0,
			 (u32)d->rxq.gpd_dma);
	v = t800_cldma_read(d->ao, CLDMA_SO_START_4MSB);
	v &= ~0xf;
	v |= (u32)((d->rxq.gpd_dma >> 32) & 0xf);
	t800_cldma_write(d->ao, CLDMA_SO_START_4MSB, v);
	wmb();

	/* Start RX DMA for all queues. */
	d->txq_active = T800_CLDMA_ALL_QUEUES;
	d->rxq_active = T800_CLDMA_ALL_QUEUES;
	d->txq_started = false;
	t800_cldma_write(d->pdn, CLDMA_SO_START_CMD, T800_CLDMA_ALL_QUEUES);
	(void)t800_cldma_read(d->pdn, CLDMA_SO_START_CMD);

	/* Clear any stale status and enable TX/RX interrupts. */
	t800_cldma_write(d->pdn, CLDMA_L2TISAR0, 0xffffffff);
	t800_cldma_write(d->pdn, CLDMA_L2RISAR0, 0xffffffff);
	t800_cldma_write(d->pdn, CLDMA_L2TIMCR0, CLDMA_TX_DONE_MASK);
	t800_cldma_rx_mask_write(d, CLDMA_L2RIMCR0, CLDMA_RX_MASK_ALL);
	d->started = true;
	spin_unlock_irqrestore(&d->hw_lock, flags);

	if (!d->irq_enabled) {
		enable_irq(d->irq);
		d->irq_enabled = true;
	}
	dev_info(c->dev, "cldma: started txq0=%pa rxq0=%pa\n",
		 &d->txq[0].gpd_dma, &d->rxq.gpd_dma);
	return 0;
}

void t800_cldma_stop(struct t800_ccci *c)
{
	struct t800_cldma *d = c->cldma;
	unsigned long flags;
	int qi, i;

	if (!d)
		return;
	if (d->irq_enabled) {
		disable_irq(d->irq);
		d->irq_enabled = false;
	}
	cancel_work_sync(&d->work);
	spin_lock_irqsave(&d->hw_lock, flags);
	if (d->started && d->pdn) {
		d->started = false;
		d->txq_active = 0;
		d->rxq_active = 0;
		t800_cldma_write(d->pdn, CLDMA_UL_STOP_CMD,
				 T800_CLDMA_ALL_QUEUES);
		(void)t800_cldma_read(d->pdn, CLDMA_UL_STOP_CMD);
		t800_cldma_write(d->pdn, CLDMA_SO_STOP_CMD,
				 T800_CLDMA_ALL_QUEUES);
		(void)t800_cldma_read(d->pdn, CLDMA_SO_STOP_CMD);
		t800_cldma_write(d->pdn, CLDMA_L2TIMSR0, 0xffffffff);
		t800_cldma_rx_mask_write(d, CLDMA_L2RIMSR0, 0xffffffff);
	}
	spin_unlock_irqrestore(&d->hw_lock, flags);
	for (qi = 0; qi < T800_CLDMA_TXQ_NUM; qi++) {
		struct t800_cldma_txq *q = &d->txq[qi];

		spin_lock_bh(&q->lock);
		for (i = 0; i < T800_CLDMA_TX_RING_LEN; i++)
			t800_cldma_free_tx_slot(d, q, i);
		spin_unlock_bh(&q->lock);
	}
}

bool t800_cldma_tx_ready(struct t800_ccci *c)
{
	struct t800_cldma *d = c->cldma;

	return d && READ_ONCE(d->started);
}
EXPORT_SYMBOL_GPL(t800_cldma_tx_ready);

int t800_cldma_send_skb(struct t800_ccci *c, int qno, struct sk_buff *skb)
{
	struct t800_cldma *d = c->cldma;
	struct t800_cldma_txq *q;
	struct t800_cldma_tx_slot *slot;
	struct t800_cldma_tgpd *gpd;
	struct skb_shared_info *shinfo;
	unsigned long flags;
	unsigned int nr_frags, bd_i = 0;
	int idx, i, ret = 0;
	u8 netif;

	if (!d || !READ_ONCE(d->started))
		return -ENODEV;
	if (qno < 0 || qno >= T800_CLDMA_TXQ_NUM)
		return -EINVAL;
	if (skb->len < sizeof(struct t800_ccci_header))
		return -EINVAL;
	q = &d->txq[qno];

	spin_lock_irqsave(&q->lock, flags);
	if (q->budget <= 0 || q->slots[q->xmit_idx].skb) {
		spin_unlock_irqrestore(&q->lock, flags);
		return -EBUSY;
	}
	idx = q->xmit_idx;
	slot = &q->slots[idx];
	gpd = &q->gpd[idx];
	netif = ((const struct t800_ccci_header *)skb->data)->data[0] & 0xff;
	skb_pull(skb, sizeof(struct t800_ccci_header));
	shinfo = skb_shinfo(skb);
	nr_frags = shinfo->nr_frags;
	memset(slot->bds, 0, sizeof(slot->bds));

	for (i = -1; i < (int)nr_frags; i++) {
		void *addr;
		unsigned int len;
		dma_addr_t dma;
		struct t800_cldma_tbd *bd;

		if (i == -1) {
			addr = skb->data;
			len = skb_headlen(skb);
		} else {
			skb_frag_t *frag = &shinfo->frags[i];

			addr = skb_frag_address(frag);
			len = skb_frag_size(frag);
		}
		if (!len)
			continue;
		if (bd_i >= T800_CLDMA_MAX_BD) {
			ret = -EMSGSIZE;
			goto err_map;
		}
		dma = dma_map_single(c->dev, addr, len, DMA_TO_DEVICE);
		if (dma_mapping_error(c->dev, dma)) {
			ret = -EIO;
			goto err_map;
		}
		slot->bds[bd_i].dma = dma;
		slot->bds[bd_i].len = len;
		slot->bds[bd_i].mapped = true;
		bd = &q->bd[idx * T800_CLDMA_MAX_BD + bd_i];
		t800_cldma_tbd_set_data(bd, dma);
		bd->data_buff_len = cpu_to_le16(len);
		bd->non_used = 1;
		WRITE_ONCE(bd->bd_flags, 0);
		bd_i++;
	}
	if (bd_i == 0) {
		ret = -EINVAL;
		goto err_map;
	}
	{
		struct t800_cldma_tbd *last_bd =
			&q->bd[idx * T800_CLDMA_MAX_BD + bd_i - 1];
		u8 fl = READ_ONCE(last_bd->bd_flags);

		WRITE_ONCE(last_bd->bd_flags, fl | 0x1);
	}
	gpd->data_buff_len = cpu_to_le16(skb->len);
	gpd->netif = netif;
	gpd->non_used = 1;
	WRITE_ONCE(gpd->gpd_flags, 0x83);
	slot->skb = skb;
	q->budget--;
	q->xmit_idx = (idx + 1) % T800_CLDMA_TX_RING_LEN;
	dma_wmb();
	spin_unlock_irqrestore(&q->lock, flags);

	spin_lock_irqsave(&d->hw_lock, flags);
	if (d->started && (d->txq_active & (1 << qno))) {
		if (d->txq_started) {
			u32 st = t800_cldma_read(d->pdn, CLDMA_UL_STATUS);

			if (!(st & (1 << qno))) {
				t800_cldma_write(d->pdn, CLDMA_UL_RESUME_CMD,
						 1 << qno);
				(void)t800_cldma_read(d->pdn,
						      CLDMA_UL_RESUME_CMD);
			}
		} else {
			t800_cldma_write(d->pdn, CLDMA_UL_START_CMD,
					 T800_CLDMA_ALL_QUEUES);
			(void)t800_cldma_read(d->pdn, CLDMA_UL_START_CMD);
			d->txq_started = true;
		}
	}
	spin_unlock_irqrestore(&d->hw_lock, flags);
	return 0;

err_map:
	for (i = 0; i < T800_CLDMA_MAX_BD; i++) {
		if (slot->bds[i].mapped) {
			dma_unmap_single(c->dev, slot->bds[i].dma,
					 slot->bds[i].len, DMA_TO_DEVICE);
			slot->bds[i].mapped = false;
		}
	}
	spin_unlock_irqrestore(&q->lock, flags);
	return ret;
}
EXPORT_SYMBOL_GPL(t800_cldma_send_skb);
