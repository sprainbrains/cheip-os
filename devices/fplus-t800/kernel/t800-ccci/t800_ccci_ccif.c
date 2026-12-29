// SPDX-License-Identifier: GPL-2.0-only
/*
 * CCIF transport, ring buffers, IRQ handling and boot handshake for the
 * T800 CCCI port (MT6771 generation 6293).
 */
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/irq.h>
#include <linux/irqdomain.h>
#include <linux/kernel.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/random.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/timekeeping.h>
#include <linux/timer.h>
#include <linux/uaccess.h>
#include <linux/module.h>
#include <linux/wait.h>
#include <linux/workqueue.h>
#include <asm/barrier.h>

#include "t800_ccci.h"
#include "t800_ccif_regs.h"


static unsigned long feat_lo = ~0UL;
static unsigned long feat_hi = ~0UL;
module_param(feat_lo, ulong, 0444);
module_param(feat_hi, ulong, 0444);

#define RBF_HEADER_MAGIC	0xEE0000EE
#define RBF_FOOTER_MAGIC	0xFF0000FF
#define CCIF_PKG_HEADER		0xAABBAABB
#define CCIF_PKG_FOOTER		0xCCDDEEFF

#define RBF_CTL_LEN		40	/* 8 hdr + 24 ctl + 8 ftr */
#define RBF_PKG_OVERHEAD	16	/* CCIF header + footer */

struct t800_ringbuf {
	void __iomem *mem;	/* start of allocation (CCIF ring header) */
	void __iomem *ctl;	/* struct ccci_ringbuf control (24 bytes) */
	void __iomem *buffer;	/* ctl + 8 footer bytes */
	u32 rx_len;
	u32 tx_len;
	u32 total_len;
};

/* ctl field offsets inside struct ccci_ringbuf */
#define RB_RX_READ	0
#define RB_RX_WRITE	4
#define RB_RX_LEN	8
#define RB_TX_READ	12
#define RB_TX_WRITE	16
#define RB_TX_LEN	20

/* CCIF SRAM offsets relative to AP CCIF base. */
#define CCIF_CHDATA_OFF		T800_CCIF_REG_CHDATA
#define CCIF_SRAM_SIZE		T800_CCIF_SRAM_SIZE

/* CCIF SRAM is a 32-bit register aperture; avoid byte/64-bit accesses. */
static void t800_sram_write32(void __iomem *sram, u32 off, const void *src,
			      size_t len)
{
	const u8 *p = src;
	size_t i;

	for (i = 0; i + 4 <= len; i += 4) {
		u32 v;

		memcpy(&v, p + i, 4);
		writel_relaxed(v, sram + off + i);
	}
	for (; i < len; i++)
		writeb(*(p + i), sram + off + i);
}

static void t800_sram_read32(void __iomem *sram, u32 off, void *dst,
			     size_t len)
{
	u8 *p = dst;
	size_t i;

	for (i = 0; i + 4 <= len; i += 4) {
		u32 v = readl_relaxed(sram + off + i);

		memcpy(p + i, &v, 4);
	}
	for (; i < len; i++)
		p[i] = readb(sram + off + i);
}

static inline u32 ring_rd(struct t800_ringbuf *rb, u32 off)
{
	return readl(rb->ctl + off);
}

static inline void ring_wr(struct t800_ringbuf *rb, u32 off, u32 val)
{
	writel(val, rb->ctl + off);
}

static void ring_copy_to(void __iomem *base, u32 pos, u32 buflen,
			 const void *src, u32 len)
{
	u32 first;

	if (!len)
		return;
	first = min(len, buflen - pos);
	memcpy_toio(base + pos, src, first);
	if (len > first)
		memcpy_toio(base, (const u8 *)src + first, len - first);
}

static void ring_copy_from(void __iomem *base, u32 pos, u32 buflen,
			   void *dst, u32 len)
{
	u32 first;

	if (!len)
		return;
	first = min(len, buflen - pos);
	memcpy_fromio(dst, base + pos, first);
	if (len > first)
		memcpy_fromio((u8 *)dst + first, base, len - first);
}

static u32 ring_next(u32 pos, u32 add, u32 len)
{
	pos += add;
	if (len && pos >= len)
		pos %= len;
	return pos;
}

static struct t800_ringbuf *t800_create_ring(void __iomem *buf, u32 buf_size,
					     u32 rx_size, u32 tx_size)
{
	struct t800_ringbuf *rb;
	u32 total = RBF_CTL_LEN + rx_size + tx_size;

	if (buf_size < total)
		return NULL;
	rb = kzalloc(sizeof(*rb), GFP_KERNEL);
	if (!rb)
		return NULL;
	memset_io(buf, 0, total);
	writel(RBF_HEADER_MAGIC, buf);
	writel(RBF_HEADER_MAGIC, buf + 4);
	writel(RBF_FOOTER_MAGIC, buf + total - 8);
	writel(RBF_FOOTER_MAGIC, buf + total - 4);
	rb->mem = buf;
	rb->ctl = buf + 8;
	rb->buffer = buf + 8 + 24;
	rb->rx_len = rx_size;
	rb->tx_len = tx_size;
	rb->total_len = total;
	ring_wr(rb, RB_RX_LEN, rx_size);
	ring_wr(rb, RB_TX_LEN, tx_size);
	ring_wr(rb, RB_RX_READ, 0);
	ring_wr(rb, RB_RX_WRITE, 0);
	ring_wr(rb, RB_TX_READ, 0);
	ring_wr(rb, RB_TX_WRITE, 0);
	return rb;
}

static int t800_ring_writeable(struct t800_ringbuf *rb, u32 data_len)
{
	u32 read, write, length, need, space;

	if (!rb || !rb->tx_len)
		return -ENODEV;
	length = ring_rd(rb, RB_TX_LEN);
	read = ring_rd(rb, RB_TX_READ);
	write = ring_rd(rb, RB_TX_WRITE);
	need = ALIGN(data_len + RBF_PKG_OVERHEAD, 8);
	if (need > length)
		return -EMSGSIZE;
	if (read == write)
		space = length - 1;
	else if (read < write)
		space = length - write - 1 + read;
	else
		space = read - write - 1;
	return (need < space) ? need : -(int)(need - space);
}

static int t800_ring_write(struct t800_ringbuf *rb, const void *data,
			   u32 data_len)
{
	u32 read, write, length, aligned;
	u8 hdr[8];
	u32 footer[2] = { CCIF_PKG_FOOTER, CCIF_PKG_FOOTER };
	void __iomem *buf;
	int ret;

	if (!rb || !data || !data_len)
		return -EINVAL;
	ret = t800_ring_writeable(rb, data_len);
	if (ret <= 0)
		return ret;
	read = ring_rd(rb, RB_TX_READ);
	write = ring_rd(rb, RB_TX_WRITE);
	length = ring_rd(rb, RB_TX_LEN);
	buf = rb->buffer + rb->rx_len;
	*(u32 *)(hdr + 0) = CCIF_PKG_HEADER;
	*(u32 *)(hdr + 4) = data_len;

	ring_copy_to(buf, write, length, hdr, 8);
	write = ring_next(write, 8, length);
	ring_copy_to(buf, write, length, data, data_len);
	aligned = ALIGN(data_len, 8);
	if (aligned > data_len) {
		u32 pad = aligned - data_len;
		u32 i;

		for (i = 0; i < pad; i++) {
			u32 p = ring_next(write, data_len + i, length);

			writeb(0, buf + p);
		}
	}
	write = ring_next(write, aligned, length);
	ring_copy_to(buf, write, length, footer, 8);
	write = ring_next(write, 8, length);
	smp_wmb();
	ring_wr(rb, RB_TX_WRITE, write);
	(void)read;
	return data_len;
}

static int t800_ring_readable(struct t800_ringbuf *rb)
{
	u32 read, write, length, hdr[2], footer[2], footer_pos;
	s32 diff;
	u32 pkg_len, aligned;

	if (!rb || !rb->rx_len)
		return -ENODEV;
	length = ring_rd(rb, RB_RX_LEN);
	read = ring_rd(rb, RB_RX_READ);
	write = ring_rd(rb, RB_RX_WRITE);
	diff = (s32)(write - read);
	if (diff < 0)
		diff += length;
	if (diff < 8 + 8 + (s32)sizeof(struct t800_ccci_header))
		return -EAGAIN;
	ring_copy_from(rb->buffer, read, length, hdr, 8);
	if (hdr[0] != CCIF_PKG_HEADER)
		return -EBADMSG;
	pkg_len = hdr[1];
	if (pkg_len < sizeof(struct t800_ccci_header) ||
	    pkg_len > length)
		return -EBADMSG;
	aligned = ALIGN((u32)(8 + pkg_len + 8), 8);
	if ((s32)aligned > diff)
		return -EAGAIN;
	footer_pos = ring_next(read, aligned - 8, length);
	ring_copy_from(rb->buffer, footer_pos, length, footer, 8);
	if (footer[0] != CCIF_PKG_FOOTER || footer[1] != CCIF_PKG_FOOTER)
		return -EBADMSG;
	return pkg_len;
}

static void t800_ring_read(struct t800_ringbuf *rb, void *dst, u32 pkg_len)
{
	u32 read, length;

	length = ring_rd(rb, RB_RX_LEN);
	read = ring_rd(rb, RB_RX_READ);
	read = ring_next(read, 8, length);
	ring_copy_from(rb->buffer, read, length, dst, pkg_len);
}

static void t800_ring_advance(struct t800_ringbuf *rb, u32 pkg_len)
{
	u32 read, length, aligned;

	length = ring_rd(rb, RB_RX_LEN);
	read = ring_rd(rb, RB_RX_READ);
	aligned = ALIGN((u32)(8 + pkg_len + 8), 8);
	read = ring_next(read, aligned, length);
	smp_wmb();
	ring_wr(rb, RB_RX_READ, read);
}

static void __maybe_unused t800_ring_reset(struct t800_ringbuf *rb)
{
	if (!rb)
		return;
	ring_wr(rb, RB_RX_READ, 0);
	ring_wr(rb, RB_RX_WRITE, 0);
	ring_wr(rb, RB_TX_READ, 0);
	ring_wr(rb, RB_TX_WRITE, 0);
}

static int t800_ring_fill(struct t800_ccci *c, struct t800_ringbuf **rings,
			  const unsigned int *rx_sizes,
			  const unsigned int *tx_sizes)
{
	void __iomem *base;
	u32 area_size, off = 0;
	int i;

	base = t800_ccci_smem(c, T800_SMEM_CCISM_MCU, &area_size);
	if (rings == c->rings_exp)
		base = t800_ccci_smem(c, T800_SMEM_CCISM_MCU_EXP,
				      &area_size);
	if (!base)
		return -ENODEV;
	for (i = 0; i < T800_QUEUE_NUM; i++) {
		u32 total = RBF_CTL_LEN + rx_sizes[i] + tx_sizes[i];
		struct t800_ringbuf *rb;

		if (off + total > area_size) {
			dev_err(c->dev, "ring queue %d exceeds smem\n", i);
			return -ENOSPC;
		}
		if (rings[i]) {
			kfree(rings[i]);
			rings[i] = NULL;
		}
		rb = t800_create_ring(base + off, total, rx_sizes[i],
				      tx_sizes[i]);
		if (!rb) {
			dev_err(c->dev, "cannot create ring queue %d\n", i);
			return -ENOMEM;
		}
		rings[i] = rb;
		off += total;
	}
	return 0;
}

static void t800_ring_free(struct t800_ringbuf **rings)
{
	int i;

	for (i = 0; i < T800_QUEUE_NUM; i++) {
		kfree(rings[i]);
		rings[i] = NULL;
	}
}

static void t800_clear_smem(struct t800_ccci *c, bool first_boot)
{
	int i;

	for (i = 0; i < c->mem.nr_nc; i++) {
		struct t800_region *r = &c->mem.nc[i];

		if (!r->size || !r->ap_vir)
			continue;
		if (first_boot) {
			if (r->flags & T800_SMF_NCLR_FIRST)
				continue;
			memset_io(r->ap_vir, 0, r->size);
		} else if ((r->flags & T800_SMF_CLR_RESET) && r->size) {
			memset_io(r->ap_vir, 0, r->size);
		}
	}
	for (i = 0; i < c->mem.nr_cache; i++) {
		struct t800_region *r = &c->mem.cache[i];

		if (!r->size || !r->ap_vir)
			continue;
		if (first_boot) {
			if (r->flags & T800_SMF_NCLR_FIRST)
				continue;
			memset_io(r->ap_vir, 0, r->size);
		} else if ((r->flags & T800_SMF_CLR_RESET) && r->size) {
			memset_io(r->ap_vir, 0, r->size);
		}
	}
}

static void t800_reset_ccif(struct t800_ccci *c)
{
	void __iomem *ap = c->ap_io[0];
	void __iomem *md = c->md_io[0];
	u32 v, mdss_md, mdss_size;
	int i;

	/* Reset AP<->MD1 CCIF block through INFRA_AO reset bits. */
	v = readl_relaxed(c->infracfg + 0x150);
	v |= BIT(8);
	writel_relaxed(v, c->infracfg + 0x150);
	v = readl_relaxed(c->infracfg + 0x154);
	v |= BIT(8);
	writel_relaxed(v, c->infracfg + 0x154);
	/* Arbitrate the CCIF SRAM between AP and MD. */
	writel_relaxed(0x1, ap + T800_CCIF_REG_CON);

	for (i = 0; i < CCIF_SRAM_SIZE / 4; i++) {
		writel_relaxed(0, ap + CCIF_CHDATA_OFF + i * 4);
		writel_relaxed(0, md + CCIF_CHDATA_OFF + i * 4);
	}
	mdss_md = t800_ccci_smem_md_phy(c, T800_SMEM_RAW_MDSS_DBG,
					&mdss_size);
	writel_relaxed(0x7274626E,
		       ap + CCIF_CHDATA_OFF + CCIF_SRAM_SIZE - 12);
	writel_relaxed((u32)mdss_md,
		       ap + CCIF_CHDATA_OFF + CCIF_SRAM_SIZE - 8);
	writel_relaxed(mdss_size,
		       ap + CCIF_CHDATA_OFF + CCIF_SRAM_SIZE - 4);
}

static void t800_set_state(struct t800_ccci *c, int state)
{
	unsigned long flags;
	int old;

	spin_lock_irqsave(&c->state_lock, flags);
	old = c->md_state;
	c->md_state = state;
	spin_unlock_irqrestore(&c->state_lock, flags);
	if (old != state) {
		int ev = 0;

		dev_info(c->dev, "md1 state %d -> %d\n", old, state);
		switch (state) {
		case T800_CCCI_MD_WAIT_HS2:
			ev = T800_MD_STA_EV_HS1;
			break;
		case T800_CCCI_MD_READY:
			ev = T800_MD_STA_EV_READY;
			break;
		case T800_CCCI_MD_EXCEPTION:
			ev = T800_MD_STA_EV_EXCEPTION;
			break;
		case T800_CCCI_MD_DISABLED:
			ev = T800_MD_STA_EV_STOP;
			break;
		default:
			break;
		}
		if (ev)
			t800_ccci_status_event(c, ev, "md1");
	}
	wake_up_all(&c->state_wq);
}

int t800_ccci_get_state(struct t800_ccci *c)
{
	unsigned long flags;
	int st;

	spin_lock_irqsave(&c->state_lock, flags);
	st = c->md_state;
	spin_unlock_irqrestore(&c->state_lock, flags);
	return st;
}

int t800_ccci_get_user_state(struct t800_ccci *c)
{
	int st = t800_ccci_get_state(c);

	switch (st) {
	case T800_CCCI_MD_READY:
		return 2;	/* MD_STATE_READY */
	case T800_CCCI_MD_WAIT_HS1:
	case T800_CCCI_MD_WAIT_HS2:
		return 1;	/* MD_STATE_BOOTING */
	case T800_CCCI_MD_EXCEPTION:
		return 3;	/* MD_STATE_EXCEPTION */
	default:
		return 0;	/* MD_STATE_INVALID */
	}
}

/* Tell MD that a queue/ring or the CCIF SRAM has new data. */
static int t800_ccif_notify_one(struct t800_ccci *c, int channel)
{
	void __iomem *ap = c->ap_io[0];
	u32 bit = BIT(channel);
	u32 busy;

	busy = readl_relaxed(ap + T800_CCIF_REG_BUSY);
	if (busy & bit)
		return -EBUSY;
	writel_relaxed(bit, ap + T800_CCIF_REG_BUSY);
	writel_relaxed(channel, ap + T800_CCIF_REG_TCHNUM);
	(void)readl_relaxed(ap + T800_CCIF_REG_START);
	return 0;
}

static void t800_tx_notify_work_fn(struct work_struct *work)
{
	struct t800_ccci *c = container_of(to_delayed_work(work),
					   struct t800_ccci, tx_notify_work);
	unsigned long flags;
	unsigned long pending;
	bool retry = false;
	int ch;

	spin_lock_irqsave(&c->tx_notify_lock, flags);
	pending = c->tx_notify_pending;
	c->tx_notify_pending = 0;
	for (ch = 0; ch < BITS_PER_LONG; ch++) {
		if (!(pending & BIT(ch)))
			continue;
		if (t800_ccif_notify_one(c, ch))
			c->tx_notify_pending |= BIT(ch);
	}
	if (c->tx_notify_pending)
		retry = true;
	spin_unlock_irqrestore(&c->tx_notify_lock, flags);
	if (retry)
		schedule_delayed_work(&c->tx_notify_work,
				      msecs_to_jiffies(1));
}

static void t800_ccif_notify(struct t800_ccci *c, int channel)
{
	unsigned long flags;
	bool retry = false;

	if (channel < 0 || channel >= BITS_PER_LONG)
		return;
	spin_lock_irqsave(&c->tx_notify_lock, flags);
	if (t800_ccif_notify_one(c, channel)) {
		c->tx_notify_pending |= BIT(channel);
		retry = true;
	}
	spin_unlock_irqrestore(&c->tx_notify_lock, flags);
	if (retry)
		schedule_delayed_work(&c->tx_notify_work,
				      msecs_to_jiffies(1));
}

/* In-kernel RX consumers (CCMNI netdev), keyed by CCCI logical channel. */
struct t800_rx_hook {
	u16 channel;
	t800_ccci_rx_cb_t cb;
	void *ctx;
};
#define T800_RX_HOOK_MAX 32
static struct t800_rx_hook t800_rx_hooks[T800_RX_HOOK_MAX];
static DEFINE_SPINLOCK(t800_rx_hook_lock);

int t800_ccci_register_rx(u16 channel, t800_ccci_rx_cb_t cb, void *ctx)
{
	unsigned long flags;
	int i, free_idx = -1;

	if (!cb)
		return -EINVAL;
	spin_lock_irqsave(&t800_rx_hook_lock, flags);
	for (i = 0; i < T800_RX_HOOK_MAX; i++) {
		if (t800_rx_hooks[i].cb && t800_rx_hooks[i].channel == channel) {
			spin_unlock_irqrestore(&t800_rx_hook_lock, flags);
			return -EBUSY;
		}
		if (!t800_rx_hooks[i].cb && free_idx < 0)
			free_idx = i;
	}
	if (free_idx < 0) {
		spin_unlock_irqrestore(&t800_rx_hook_lock, flags);
		return -ENOSPC;
	}
	t800_rx_hooks[free_idx].channel = channel;
	t800_rx_hooks[free_idx].cb = cb;
	t800_rx_hooks[free_idx].ctx = ctx;
	spin_unlock_irqrestore(&t800_rx_hook_lock, flags);
	return 0;
}
EXPORT_SYMBOL_GPL(t800_ccci_register_rx);

void t800_ccci_unregister_rx(u16 channel, t800_ccci_rx_cb_t cb, void *ctx)
{
	unsigned long flags;
	int i;

	spin_lock_irqsave(&t800_rx_hook_lock, flags);
	for (i = 0; i < T800_RX_HOOK_MAX; i++) {
		if (t800_rx_hooks[i].cb == cb &&
		    t800_rx_hooks[i].channel == channel &&
		    t800_rx_hooks[i].ctx == ctx) {
			t800_rx_hooks[i].cb = NULL;
			t800_rx_hooks[i].ctx = NULL;
			break;
		}
	}
	spin_unlock_irqrestore(&t800_rx_hook_lock, flags);
}
EXPORT_SYMBOL_GPL(t800_ccci_unregister_rx);

static t800_ccci_rx_cb_t t800_ccci_find_rx(u16 channel, void **ctx)
{
	unsigned long flags;
	int i;

	spin_lock_irqsave(&t800_rx_hook_lock, flags);
	for (i = 0; i < T800_RX_HOOK_MAX; i++) {
		if (t800_rx_hooks[i].cb &&
		    t800_rx_hooks[i].channel == channel) {
			t800_ccci_rx_cb_t cb = t800_rx_hooks[i].cb;

			*ctx = t800_rx_hooks[i].ctx;
			spin_unlock_irqrestore(&t800_rx_hook_lock, flags);
			return cb;
		}
	}
	spin_unlock_irqrestore(&t800_rx_hook_lock, flags);
	return NULL;
}

static const u16 t800_netif_rx_ch[T800_CCMNI_MAX] = {
	20, 24, 28, 69, 74, 79, 84, 89
};

void t800_ccci_inject_net_rx(struct t800_ccci *c, u8 netif,
			     const u8 *payload, size_t len)
{
	u16 ch;
	void *ctx = NULL;
	t800_ccci_rx_cb_t cb;

	if (!c || netif >= T800_CCMNI_MAX || !payload)
		return;
	ch = t800_netif_rx_ch[netif];
	cb = t800_ccci_find_rx(ch, &ctx);
	if (cb)
		cb(ctx, NULL, payload, len);
}

static int t800_send_raw_no_notify(struct t800_ccci *c, int qno,
				   const void *pkt, size_t len)
{
	struct t800_ringbuf *rb;
	struct t800_ccci_header *h;
	unsigned long flags;
	u16 channel;
	int ret;
	u8 *tmp;

	if (qno < 0 || qno >= T800_QUEUE_NUM)
		return -EINVAL;
	if (!len || len > T800_CCCI_MTU + 16 + 64)
		return -EMSGSIZE;
	rb = c->rings[qno];
	if (!rb)
		return -ENODEV;
	tmp = kmalloc(len, GFP_ATOMIC);
	if (!tmp)
		return -ENOMEM;
	memcpy(tmp, pkt, len);
	h = (struct t800_ccci_header *)tmp;
	channel = le16_to_cpu(h->channel);
	if (channel < T800_CCCI_NUM_CH) {
		u32 seq = c->seq_tx[channel]++;
		bool hs2 = t800_ccci_get_state(c) == T800_CCCI_MD_WAIT_HS2;
		/* Vendor sets the assert bit for all channels except FS/RPC,
		 * which only need it during the HS2 handshake.
		 */
		bool assert_bit =
			(channel != T800_CH_FS_TX &&
			 channel != T800_CH_RPC_TX) || hs2;

		t800_hdr_set_seq(h, seq & 0x7fff, assert_bit);
	}
	if (channel != T800_CH_FS_TX && channel != 33 &&
	    channel != T800_CH_CONTROL_TX &&
	    t800_ccci_get_state(c) != T800_CCCI_MD_READY) {
		kfree(tmp);
		return -ENODEV;
	}
	spin_lock_irqsave(&c->ring_lock[qno], flags);
	ret = t800_ring_write(rb, tmp, len);
	spin_unlock_irqrestore(&c->ring_lock[qno], flags);
	kfree(tmp);
	if (ret < 0)
		return ret;
	t800_ccif_notify(c, qno);
	return 0;
}

int t800_ccci_send_raw(struct t800_ccci *c, int qno, const void *pkt,
		       size_t len)
{
	if (len < sizeof(struct t800_ccci_header))
		return -EINVAL;
	return t800_send_raw_no_notify(c, qno, pkt, len);
}

EXPORT_SYMBOL_GPL(t800_ccci_send_raw);

int t800_ccci_get_ccmni_txq(struct t800_ccci *c, int idx)
{
	int q;

	if (!c || idx < 0 || idx >= (int)ARRAY_SIZE(c->ccmni_txq))
		return T800_Q_CCMNI_TX;
	q = READ_ONCE(c->ccmni_txq[idx]);
	if (q < 0 || q >= T800_QUEUE_NUM)
		q = T800_Q_CCMNI_TX;
	return q;
}
EXPORT_SYMBOL_GPL(t800_ccci_get_ccmni_txq);

int t800_ccci_send_packet(struct t800_ccci *c, int qno, u16 channel,
			  const void *payload, size_t len)
{
	struct t800_ccci_header *h;
	u8 *buf;
	int ret;

	if (len > T800_CCCI_MTU)
		return -EMSGSIZE;
	buf = kmalloc(sizeof(*h) + len, GFP_ATOMIC);
	if (!buf)
		return -ENOMEM;
	h = (struct t800_ccci_header *)buf;
	memset(h, 0, sizeof(*h));
	h->data[1] = cpu_to_le32(len + sizeof(*h));
	h->channel = cpu_to_le16(channel);
	if (len)
		memcpy(buf + sizeof(*h), payload, len);
	ret = t800_send_raw_no_notify(c, qno, buf, sizeof(*h) + len);
	kfree(buf);
	return ret ? ret : (int)len;
}

/* Runtime feature table construction (vendor ccci_md_prepare_runtime_data). */
struct t800_rt_builder {
	void __iomem *base;
	u32 off;
	u32 limit;
	u32 mdlg_mode;
	u32 sbp_code;
	bool multi_md_mpu;
};

static int rt_append(struct t800_rt_builder *b, u8 id, u8 support,
		     const void *data, u32 len)
{
	struct t800_runtime_feature hdr;

	if (b->off + sizeof(hdr) + len > b->limit)
		return -ENOSPC;
	hdr.feature_id = id;
	hdr.support_info = support;
	hdr.reserved[0] = 0;
	hdr.reserved[1] = 0;
	hdr.data_len = cpu_to_le32(len);
	memcpy_toio(b->base + b->off, &hdr, sizeof(hdr));
	b->off += sizeof(hdr);
	if (len) {
		memcpy_toio(b->base + b->off, data, len);
		b->off += len;
	}
	return 0;
}

static unsigned int t800_booting_start_id(struct t800_ccci *c)
{
	u32 mdlog_flag = c->mdlg_mode & 0xffff;
	u32 boot_id = 0; /* NORMAL_BOOT_ID */

	if (c->md_boot_mode == 2)
		boot_id = 1; /* META_BOOT_ID */
	return (c->mdlg_mode & 0xffff0000) |
	       (((u32)(u8)mdlog_flag) << 8) | boot_id;
}

static void t800_ap_side_masks(u8 *ap_mask)
{
	memset(ap_mask, T800_FEAT_NOT_EXIST, T800_CH_FEATURE_COUNT);
	ap_mask[T800_FEAT_BOOT_INFO] = T800_FEAT_MUST_SUPPORT;
	ap_mask[T800_FEAT_EXCEPTION_SHARE_MEMORY] = T800_FEAT_MUST_SUPPORT;
	ap_mask[T800_FEAT_CCIF_SHARE_MEMORY] = T800_FEAT_MUST_SUPPORT;
	ap_mask[T800_FEAT_SMART_LOGGING_SHARE_MEMORY] = T800_FEAT_NOT_SUPPORT;
	ap_mask[T800_FEAT_MD1MD3_SHARE_MEMORY] = T800_FEAT_NOT_SUPPORT;
	ap_mask[T800_FEAT_MISC_INFO_HIF_DMA_REMAP] = T800_FEAT_MUST_SUPPORT;
	ap_mask[T800_FEAT_MISC_INFO_RTC_32K_LESS] = T800_FEAT_MUST_SUPPORT;
	ap_mask[T800_FEAT_MISC_INFO_RANDOM_SEED_NUM] = T800_FEAT_MUST_SUPPORT;
	ap_mask[T800_FEAT_MISC_INFO_GPS_COCLOCK] = T800_FEAT_MUST_SUPPORT;
	ap_mask[T800_FEAT_MISC_INFO_SBP_ID] = T800_FEAT_MUST_SUPPORT;
	ap_mask[T800_FEAT_MISC_INFO_CCCI] = T800_FEAT_MUST_SUPPORT;
	ap_mask[T800_FEAT_MISC_INFO_CLIB_TIME] = T800_FEAT_MUST_SUPPORT;
	ap_mask[T800_FEAT_MISC_INFO_C2K] = T800_FEAT_MUST_SUPPORT;
	ap_mask[T800_FEAT_MD_IMAGE_START_MEMORY] = T800_FEAT_OPTIONAL_SUPPORT;
	ap_mask[T800_FEAT_CCISM_SHARE_MEMORY] = T800_FEAT_MUST_SUPPORT;
	ap_mask[T800_FEAT_CCB_SHARE_MEMORY] = T800_FEAT_MUST_SUPPORT;
	ap_mask[T800_FEAT_DHL_RAW_SHARE_MEMORY] = T800_FEAT_MUST_SUPPORT;
	ap_mask[T800_FEAT_DT_NETD_SHARE_MEMORY] = T800_FEAT_MUST_SUPPORT;
	ap_mask[T800_FEAT_DT_USB_SHARE_MEMORY] = T800_FEAT_MUST_SUPPORT;
	ap_mask[T800_FEAT_EE_AFTER_EPOF] = T800_FEAT_MUST_SUPPORT;
	ap_mask[T800_FEAT_AP_CCMNI_MTU] = T800_FEAT_MUST_SUPPORT;
	ap_mask[T800_FEAT_MISC_INFO_CUSTOMER_VAL] = T800_FEAT_NOT_SUPPORT;
	ap_mask[T800_FEAT_MISC_INFO_C2K_MEID] = T800_FEAT_NOT_SUPPORT;
	ap_mask[T800_FEAT_LWA_SHARE_MEMORY] = T800_FEAT_MUST_SUPPORT;
	ap_mask[T800_FEAT_AUDIO_RAW_SHARE_MEMORY] = T800_FEAT_MUST_SUPPORT;
	ap_mask[T800_FEAT_MULTI_MD_MPU] = T800_FEAT_MUST_SUPPORT;
	ap_mask[T800_FEAT_CCISM_SHARE_MEMORY_EXP] = T800_FEAT_MUST_SUPPORT;
	ap_mask[T800_FEAT_MD_PHY_CAPTURE] = T800_FEAT_NOT_SUPPORT;
	ap_mask[T800_FEAT_MD_CONSYS_SHARE_MEMORY] = T800_FEAT_MUST_SUPPORT;
	ap_mask[T800_FEAT_MD_USIP_SHARE_MEMORY] = T800_FEAT_NOT_SUPPORT;
	ap_mask[T800_FEAT_MD_MTEE_SHARE_MEMORY_ENABLE] =
		T800_FEAT_OPTIONAL_SUPPORT;
	ap_mask[T800_FEAT_MD_POS_SHARE_MEMORY] = T800_FEAT_NOT_SUPPORT;
	ap_mask[T800_FEAT_UDC_RAW_SHARE_MEMORY] = T800_FEAT_NOT_SUPPORT;
	ap_mask[T800_FEAT_MD_WIFI_PROXY_SHARE_MEMORY] = T800_FEAT_NOT_SUPPORT;
	ap_mask[T800_FEAT_NVRAM_CACHE_SHARE_MEMORY] = T800_FEAT_NOT_SUPPORT;
	ap_mask[T800_FEAT_SECURITY_SHARE_MEMORY] = T800_FEAT_NOT_SUPPORT;
}

static int rt_append_share(struct t800_rt_builder *b, u8 id, u8 support,
			   struct t800_ccci *c, u32 smem_id)
{
	struct t800_runtime_share_memory shm;
	u32 size;

	shm.addr = cpu_to_le32((u32)t800_ccci_smem_md_phy(c, smem_id,
							   &size));
	shm.size = cpu_to_le32(size);
	return rt_append(b, id, support, &shm, sizeof(shm));
}

static int rt_append_misc(struct t800_rt_builder *b, u8 id, u8 support,
			  u32 v0, u32 v1, u32 v2, u32 v3)
{
	struct t800_misc_info_element e = {
		.feature = {
			cpu_to_le32(v0), cpu_to_le32(v1),
			cpu_to_le32(v2), cpu_to_le32(v3),
		},
	};

	return rt_append(b, id, support, &e, sizeof(e));
}

static int t800_prepare_runtime_data(struct t800_ccci *c,
				     const struct t800_md_query_ap_feature *q)
{
	struct t800_rt_builder b;
	u8 ap_mask[T800_CH_FEATURE_COUNT];
	u32 rt_size;
	u32 i;
	int ret;

	b.base = t800_ccci_smem(c, T800_SMEM_RAW_RUNTIME_DATA, &rt_size);
	if (!b.base || rt_size < T800_CCCI_RUNTIME_AP_SIZE)
		return -ENODEV;
	b.off = 0;
	b.limit = T800_CCCI_RUNTIME_AP_SIZE;
	b.mdlg_mode = c->mdlg_mode;
	b.sbp_code = c->sbp_code;
	b.multi_md_mpu = false;
	memset_io(b.base, 0, T800_CCCI_RUNTIME_AP_SIZE);
	t800_ap_side_masks(ap_mask);

	if (le32_to_cpu(q->head_pattern) != T800_MD_FEATURE_QUERY_PATTERN ||
	    le32_to_cpu(q->tail_pattern) != T800_MD_FEATURE_QUERY_PATTERN) {
		dev_err(c->dev, "runtime: bad MD query pattern 0x%08x/0x%08x\n",
			le32_to_cpu(q->head_pattern),
			le32_to_cpu(q->tail_pattern));
		return -EINVAL;
	}

	for (i = 0; i < T800_CH_FEATURE_COUNT; i++) {
		u8 mraw = q->feature_set[i];
		if (i != T800_FEAT_BOOT_INFO &&
		    i != T800_FEAT_MULTI_MD_MPU) {
			unsigned long mask = (i < 32) ? feat_lo : feat_hi;
			if (!(mask & (1UL << (i & 31)))) {
				ret = rt_append(&b, i,
					t800_fs_make(T800_FEAT_NOT_SUPPORT, 0),
					NULL, 0);
				if (ret)
					return ret;
				continue;
			}
		}
		u8 mmask = t800_fs_mask(mraw);
		u8 mver = t800_fs_ver(mraw);
		u8 rmask = T800_FEAT_NOT_EXIST;
		u8 rver = 0;
		u8 support;

		if (mmask == T800_FEAT_NOT_EXIST) {
			rmask = T800_FEAT_NOT_EXIST;
		} else if (mmask == T800_FEAT_MUST_SUPPORT) {
			if (ap_mask[i] < T800_FEAT_MUST_SUPPORT) {
				dev_err(c->dev,
					"runtime: MD requires feature %u but AP mask %u\n",
					i, ap_mask[i]);
				return -EOPNOTSUPP;
			}
			rmask = T800_FEAT_MUST_SUPPORT;
			rver = mver;
		} else if (mmask == T800_FEAT_OPTIONAL_SUPPORT) {
			if (mver == 0 && ap_mask[i] >= T800_FEAT_MUST_SUPPORT) {
				rmask = T800_FEAT_MUST_SUPPORT;
				rver = 0;
			} else {
				rmask = T800_FEAT_NOT_SUPPORT;
				rver = 0;
			}
		} else if (mmask == T800_FEAT_BACKWARD_COMPAT) {
			if (mver >= 0) {
				rmask = T800_FEAT_MUST_SUPPORT;
				rver = 0;
			} else {
				rmask = T800_FEAT_NOT_SUPPORT;
				rver = 0;
			}
		} else {
			rmask = T800_FEAT_NOT_SUPPORT;
			rver = mver;
		}
		if (mmask == T800_FEAT_MUST_SUPPORT)
			support = mraw;
		else
			support = t800_fs_make(rmask, rver);

		if (rmask != T800_FEAT_MUST_SUPPORT) {
			ret = rt_append(&b, i, support, NULL, 0);
			if (ret)
				return ret;
			continue;
		}

		switch (i) {
		case T800_FEAT_BOOT_INFO: {
			struct t800_runtime_boot_info bi = {
				.boot_channel = cpu_to_le32(T800_CH_CONTROL_RX),
				.booting_start_id =
					cpu_to_le32(t800_booting_start_id(c)),
				.boot_attributes = 0,
				.boot_ready_id = 0,
			};
			ret = rt_append(&b, i, support, &bi, sizeof(bi));
			break;
		}
		case T800_FEAT_EXCEPTION_SHARE_MEMORY: {
			struct t800_runtime_share_memory shm = {
				.addr = cpu_to_le32((u32)t800_ccci_smem_md_phy(
					c, T800_SMEM_RAW_MDCCCI_DBG, NULL)),
				.size = cpu_to_le32(T800_CCCI_EE_SMEM_SIZE),
			};
			ret = rt_append(&b, i, support, &shm, sizeof(shm));
			break;
		}
		case T800_FEAT_CCIF_SHARE_MEMORY:
			ret = rt_append_share(&b, i, support, c,
					      T800_SMEM_CCISM_MCU);
			break;
		case T800_FEAT_CCISM_SHARE_MEMORY:
			ret = rt_append_share(&b, i, support, c,
					      T800_SMEM_CCISM_SCP);
			break;
		case T800_FEAT_CCB_SHARE_MEMORY: {
			struct t800_misc_info_element e = { };
			u32 ccb_total = 0;
			u32 v;
			int j;

			v = (u32)t800_ccci_smem_md_phy(c,
					T800_SMEM_RAW_CCB_CTRL, NULL);
			e.feature[0] = cpu_to_le32(v);
			v = 0;
			for (j = T800_SMEM_CCB_DHL; j <= T800_SMEM_CCB_META; j++)
				(void)t800_ccci_smem_md_phy(c, j, &v);
			e.feature[1] = cpu_to_le32(0x1000);
			v = (u32)t800_ccci_smem_md_phy(c,
					T800_SMEM_CCB_DHL, NULL);
			e.feature[2] = cpu_to_le32(v);
			for (j = T800_SMEM_CCB_DHL; j <= T800_SMEM_CCB_META; j++) {
				u32 s = 0;

				(void)t800_ccci_smem_md_phy(c, j, &s);
				ccb_total += s;
			}
			e.feature[3] = cpu_to_le32(ccb_total);
			ret = rt_append(&b, i, support, &e, sizeof(e));
			break;
		}
		case T800_FEAT_DHL_RAW_SHARE_MEMORY:
			ret = rt_append_share(&b, i, support, c,
					      T800_SMEM_RAW_DHL);
			break;
		case T800_FEAT_LWA_SHARE_MEMORY:
			ret = rt_append_share(&b, i, support, c,
					      T800_SMEM_RAW_LWA);
			break;
		case T800_FEAT_MULTI_MD_MPU:
			c->multi_md_mpu = true;
			b.multi_md_mpu = true;
			ret = rt_append(&b, i, support, NULL, 0);
			break;
		case T800_FEAT_DT_NETD_SHARE_MEMORY:
			ret = rt_append_share(&b, i, support, c,
					      T800_SMEM_RAW_NETD);
			break;
		case T800_FEAT_DT_USB_SHARE_MEMORY:
			ret = rt_append_share(&b, i, support, c,
					      T800_SMEM_RAW_USB);
			break;
		case T800_FEAT_MISC_INFO_HIF_DMA_REMAP:
			ret = rt_append_misc(&b, i, support, 0, 0, 0, 0);
			break;
		case T800_FEAT_MISC_INFO_RTC_32K_LESS:
			ret = rt_append_misc(&b, i, support, 0, 0, 0, 0);
			break;
		case T800_FEAT_MISC_INFO_RANDOM_SEED_NUM:
			ret = rt_append_misc(&b, i, support,
					     get_random_u32(), 0, 0, 0);
			break;
		case T800_FEAT_MISC_INFO_GPS_COCLOCK:
			ret = rt_append_misc(&b, i, support, 0, 0, 0, 0);
			break;
		case T800_FEAT_MISC_INFO_SBP_ID:
			ret = rt_append_misc(&b, i, support, c->sbp_code,
					     0x3b, 0, 0);
			break;
		case T800_FEAT_MISC_INFO_CCCI:
			ret = rt_append_misc(&b, i, support, 3, 0, 0, 0);
			break;
		case T800_FEAT_MISC_INFO_CLIB_TIME: {
			struct timespec64 ts;

			ktime_get_real_ts64(&ts);
			ret = rt_append_misc(&b, i, support,
					     (u32)ts.tv_sec,
					     (u32)((u64)ts.tv_sec >> 32),
					     (u32)sys_tz.tz_minuteswest,
					     (u32)sys_tz.tz_dsttime);
			break;
		}
		case T800_FEAT_MISC_INFO_C2K:
			ret = rt_append_misc(&b, i, support, 0, 0, 0, 0);
			break;
		case T800_FEAT_MD_IMAGE_START_MEMORY: {
			struct t800_runtime_share_memory shm = {
				.addr = cpu_to_le32((u32)c->mem.md_img_base),
				.size = cpu_to_le32(c->mem.md_img_size),
			};
			ret = rt_append(&b, i, support, &shm, sizeof(shm));
			break;
		}
		case T800_FEAT_EE_AFTER_EPOF:
			ret = rt_append_misc(&b, i, support, 0, 0, 0, 0);
			break;
		case T800_FEAT_AP_CCMNI_MTU: {
			__le32 mtu = cpu_to_le32(T800_CCCI_NET_RX_BUF -
					sizeof(struct t800_ccci_header));
			ret = rt_append(&b, i, support, &mtu, sizeof(mtu));
			break;
		}
		case T800_FEAT_AUDIO_RAW_SHARE_MEMORY:
			ret = rt_append_share(&b, i, support, c,
					      T800_SMEM_RAW_AUDIO);
			break;
		case T800_FEAT_CCISM_SHARE_MEMORY_EXP:
			ret = rt_append_share(&b, i, support, c,
					      T800_SMEM_CCISM_MCU_EXP);
			break;
		case T800_FEAT_MD_CONSYS_SHARE_MEMORY:
			ret = rt_append_share(&b, i, support, c,
					      T800_SMEM_RAW_MD_CONSYS);
			break;
		case T800_FEAT_MD_USIP_SHARE_MEMORY:
			ret = rt_append_share(&b, i, support, c,
					      T800_SMEM_RAW_USIP);
			break;
		case T800_FEAT_MD_MTEE_SHARE_MEMORY_ENABLE: {
			__le32 v = 0;
			ret = rt_append(&b, i, support, &v, sizeof(v));
			break;
		}
		case T800_FEAT_MD_POS_SHARE_MEMORY:
			ret = rt_append_share(&b, i, support, c,
					      T800_SMEM_RAW_AMMS_POS);
			break;
		default:
			ret = rt_append(&b, i, support, NULL, 0);
			break;
		}
		if (ret) {
			dev_err(c->dev, "runtime: append feature %u failed %d\n",
				i, ret);
			return ret;
		}
	}
	dev_info(c->dev, "runtime: built AP table %u bytes (multi_md_mpu=%d)\n",
		 b.off, c->multi_md_mpu);
	return 0;
}

static void t800_dbm_region_init(struct t800_ccci *c)
{
	void __iomem *dbm = t800_ccci_smem(c, T800_SMEM_RAW_DBM, NULL);
	u32 i;

	if (!dbm)
		return;
	writel(0x44444444, dbm + 0);
	writel(0x44444444, dbm + 4);
	for (i = 2; i < (T800_CCCI_DBM_SIZE / 4 + 2); i++)
		writel(0x00000000, dbm + i * 4);
	writel(0x44444444, dbm + i * 4);
	i++;
	writel(0x44444444, dbm + i * 4);
}

static int t800_send_runtime_sram(struct t800_ccci *c)
{
	void __iomem *sram = c->ap_io[0] + CCIF_CHDATA_OFF;
	struct t800_ccci_header up;
	u32 rt_addr_md, rt_size_md;
	u32 pkt_len;

	/* MD view logical address of the non-cacheable runtime region. */
	rt_addr_md = (u32)t800_ccci_smem_md_phy(c, T800_SMEM_RAW_RUNTIME_DATA,
						NULL);
	rt_size_md = T800_CCCI_RUNTIME_AP_SIZE;

	memset(&up, 0, sizeof(up));
	up.channel = cpu_to_le16(T800_CH_CONTROL_TX);
	up.reserved = cpu_to_le32(T800_MD_INIT_CHK_ID);

	if (c->multi_md_mpu) {
		struct t800_ap_query_md_feature_v2_1 q;

		memset(&q, 0, sizeof(q));
		pkt_len = sizeof(q) + sizeof(up);
		q.head_pattern = cpu_to_le32(T800_AP_FEATURE_QUERY_PATTERN);
		q.share_memory_support =
			cpu_to_le32(T800_SHARE_MEMORY_SUPPORT_MULTI_MD_MPU);
		q.ap_runtime_data_addr = cpu_to_le32(rt_addr_md);
		q.ap_runtime_data_size = cpu_to_le32(rt_size_md);
		q.md_runtime_data_addr = cpu_to_le32(rt_addr_md + rt_size_md);
		q.md_runtime_data_size = cpu_to_le32(T800_CCCI_RUNTIME_MD_SIZE);
		q.noncached_mpu_start_addr =
			cpu_to_le32((u32)c->mem.nc_md_base);
		q.noncached_mpu_total_size = cpu_to_le32(c->mem.nc_size);
		q.cached_mpu_start_addr =
			cpu_to_le32((u32)c->mem.c_md_base);
		q.cached_mpu_total_size = cpu_to_le32(c->mem.c_size);
		q.feature_set[1] = t800_fs_make(0, 1);
		q.tail_pattern = cpu_to_le32(T800_AP_FEATURE_QUERY_PATTERN);
		up.data[0] = 0;
		up.data[1] = cpu_to_le32(pkt_len);
		t800_sram_write32(sram, T800_SRAM_UP_HEADER, &up, sizeof(up));
		t800_sram_write32(sram, T800_SRAM_AP_RT_DATA, &q, sizeof(q));
	} else {
		struct t800_ap_query_md_feature q;

		memset(&q, 0, sizeof(q));
		pkt_len = sizeof(q) + sizeof(up);
		q.head_pattern = cpu_to_le32(T800_AP_FEATURE_QUERY_PATTERN);
		q.share_memory_support =
			cpu_to_le32(T800_SHARE_MEMORY_SUPPORT_INTERNAL_MODEM);
		q.ap_runtime_data_addr = cpu_to_le32(rt_addr_md);
		q.ap_runtime_data_size = cpu_to_le32(rt_size_md);
		q.md_runtime_data_addr = cpu_to_le32(rt_addr_md + rt_size_md);
		q.md_runtime_data_size = cpu_to_le32(T800_CCCI_RUNTIME_MD_SIZE);
		q.set_md_mpu_start_addr =
			cpu_to_le32((u32)c->mem.nc_md_base);
		q.set_md_mpu_total_size = cpu_to_le32(c->mem.nc_size);
		q.feature_set[1] = t800_fs_make(0, 1);
		q.tail_pattern = cpu_to_le32(T800_AP_FEATURE_QUERY_PATTERN);
		up.data[0] = 0;
		up.data[1] = cpu_to_le32(pkt_len);
		t800_sram_write32(sram, T800_SRAM_UP_HEADER, &up, sizeof(up));
		t800_sram_write32(sram, T800_SRAM_AP_RT_DATA, &q, sizeof(q));
	}
	t800_dbm_region_init(c);
	wmb();
	dsb(sy);
	udelay(200);
	dev_info(c->dev, "runtime: SRAM reply len=%u\n", pkt_len);
	t800_ccif_notify(c, T800_CCIF_H2D_SRAM);
	return 0;
}

static void t800_handle_hs2(struct t800_ccci *c, u32 reserved)
{
	int st = t800_ccci_get_state(c);

	if (st == T800_CCCI_MD_READY)
		return;
	if (st != T800_CCCI_MD_WAIT_HS2) {
		dev_warn(c->dev, "HS2 received in state %d (reserved=0x%x)\n",
			 st, reserved);
	}
	t800_set_state(c, T800_CCCI_MD_READY);
	dev_info(c->dev, "md1 ready: HS2 reserved=0x%08x booting_start_id=0x%08x\n",
		 reserved, t800_booting_start_id(c));
}

static void t800_handle_sram(struct t800_ccci *c)
{
	void __iomem *sram = c->ap_io[0] + CCIF_CHDATA_OFF;
	struct t800_ccci_header hdr;
	struct t800_md_query_ap_feature *q;
	u32 data1, reserved;
	int ret;

	t800_sram_read32(sram, T800_SRAM_DL_HEADER, &hdr, sizeof(hdr));
	data1 = le32_to_cpu(hdr.data[1]);
	reserved = le32_to_cpu(hdr.reserved);
	dev_dbg(c->dev, "sram msg: data1=0x%x ch=%u reserved=0x%08x\n",
		data1, le16_to_cpu(hdr.channel), reserved);
	if (data1 != T800_MD_INIT_START_BOOT) {
		dev_info(c->dev, "sram: unknown MD msg 0x%x reserved 0x%x\n",
			 data1, reserved);
		return;
	}
	if (reserved == T800_MD_INIT_CHK_ID) {
		int st = t800_ccci_get_state(c);

		if (st != T800_CCCI_MD_WAIT_HS1)
			dev_warn(c->dev, "HS1 in state %d\n", st);
		q = kzalloc(sizeof(*q), GFP_KERNEL);
		if (!q)
			return;
		t800_sram_read32(sram, T800_SRAM_MD_RT_DATA, q, sizeof(*q));
		t800_set_state(c, T800_CCCI_MD_WAIT_HS2);
		ret = t800_prepare_runtime_data(c, q);
		kfree(q);
		if (ret) {
			dev_err(c->dev, "HS1 runtime data failed: %d\n", ret);
			t800_set_state(c, T800_CCCI_MD_EXCEPTION);
			return;
		}
		dev_info(c->dev, "HS1 received, sending runtime reply\n");
		if (t800_send_runtime_sram(c))
			t800_set_state(c, T800_CCCI_MD_EXCEPTION);
	} else {
		t800_handle_hs2(c, reserved);
	}
}

struct t800_rpc_arg {
	u32 len;
	u32 off;
};

static u32 t800_rd32(const u8 *p)
{
	__le32 v;

	memcpy(&v, p, sizeof(v));
	return le32_to_cpu(v);
}

static int t800_rpc_reply_simple(struct t800_ccci *c, u32 op, s32 ret)
{
	__le32 body[4];
	int rc;

	body[0] = cpu_to_le32(op | T800_RPC_API_RESP_ID);
	body[1] = cpu_to_le32(1);
	body[2] = cpu_to_le32(4);
	body[3] = cpu_to_le32(ret);
	rc = t800_ccci_send_packet(c, 1, T800_CH_RPC_TX, body, sizeof(body));
	dev_info_ratelimited(c->dev, "rpc: reply op=0x%x err=%d rc=%d\n",
			     op, ret, rc);
	return rc;
}

/* Vendor ccci_util RPC reads MD SIM hot-plug EINT attributes from DT. */
static int t800_eint_attr_lookup(const char *name, u32 type, s32 *out)
{
	struct device_node *np = NULL;
	u32 ints[2], deb, sock, ded, src;
	int rc = 0;

	if (type >= 7)
		return -14; /* ERR_SIM_HOT_PLUG_QUERY_TYPE */
	if (!strncasecmp(name, "MD1_SIM1_HOT_PLUG_EINT", 22)) {
		np = of_find_compatible_node(NULL, NULL,
			"mediatek,md1_sim1_hot_plug_eint-eint");
		if (!np)
			np = of_find_node_by_name(NULL, "md1-sim1-hot-plug-eint");
	} else if (!strncasecmp(name, "MD1_SIM2_HOT_PLUG_EINT", 22)) {
		np = of_find_compatible_node(NULL, NULL,
			"mediatek,md1_sim2_hot_plug_eint-eint");
		if (!np)
			np = of_find_node_by_name(NULL, "md1-sim2-hot-plug-eint");
	} else {
		return -15; /* ERR_SIM_HOT_PLUG_QUERY_STRING */
	}
	if (!np)
		return -15;
	if (of_property_read_u32_index(np, "interrupts", 0, &ints[0]) ||
	    of_property_read_u32_index(np, "interrupts", 1, &ints[1]) ||
	    of_property_read_u32_index(np, "debounce", 1, &deb) ||
	    of_property_read_u32_index(np, "sockettype", 1, &sock) ||
	    of_property_read_u32_index(np, "dedicated", 1, &ded) ||
	    of_property_read_u32_index(np, "src_pin", 1, &src)) {
		rc = -15;
		goto out;
	}
	switch (type) {
	case 0:
		*out = ints[0];
		break;
	case 1:
		*out = deb / 1000;
		break;
	case 2:
		*out = (ints[1] & 0x5) ? 1 : 0;
		break;
	case 3:
		*out = (ints[1] & 0x3) ? 1 : 0;
		break;
	case 4:
		*out = sock;
		break;
	case 5:
		*out = ded;
		break;
	case 6:
		*out = src;
		break;
	default:
		rc = -14;
		break;
	}
out:
	of_node_put(np);
	return rc;
}

/* Minimal kernel-side RPC service so MD1 can finish boot without the
 * Android ccci_rpcd daemon.  Only GET_EINT_ATTR is needed by MD1 init.
 */
static void t800_rpc_rx(struct t800_ccci *c, const u8 *buf, u32 len)
{
	const struct t800_ccci_header *h = (const void *)buf;
	struct t800_rpc_arg args[6] = { };
	u32 op, para, off = sizeof(*h) + 8;
	u32 i, type = 0;

	if (len < sizeof(*h) + 8)
		return;
	op = t800_rd32(buf + sizeof(*h));
	para = t800_rd32(buf + sizeof(*h) + 4);
	if (para > ARRAY_SIZE(args)) {
		t800_rpc_reply_simple(c, op, -2);
		return;
	}
	for (i = 0; i < para; i++) {
		u32 alen;

		if (off + 4 > len)
			break;
		alen = t800_rd32(buf + off);
		off += 4;
		args[i].len = alen;
		args[i].off = off;
		if (off + alen > len)
			break;
		off += ALIGN(alen, 4);
	}
	if (op == T800_RPC_OP_GET_GPIO_ADC) {
		u32 in_len = (para == 1 && i >= 1) ? args[0].len : 0;
		u32 out_len = 0;
		u8 body[108];
		const u8 *in = (para == 1 && i >= 1) ?
			buf + args[0].off : NULL;

		if (para != 1 || i < 1)
			goto rpc_gpio_adc_err;
		if (in_len == 271) {
			/* struct ccci_rpc_gpio_adc_intput (3 GPIOs) */
			out_len = 56;
		} else if (in_len == 425) {
			/* struct ccci_rpc_gpio_adc_intput_v2 (10 GPIOs) */
			out_len = 88;
		} else {
			dev_info_ratelimited(c->dev,
				"rpc: GET_GPIO_ADC bad size %u\n", in_len);
rpc_gpio_adc_err:
			{
				__le32 errbody[6];

				errbody[0] = cpu_to_le32(op |
							 T800_RPC_API_RESP_ID);
				errbody[1] = cpu_to_le32(2);
				errbody[2] = cpu_to_le32(4);
				errbody[3] = cpu_to_le32(-2);
				errbody[4] = cpu_to_le32(4);
				errbody[5] = cpu_to_le32(-2);
				t800_ccci_send_packet(c, 1, T800_CH_RPC_TX,
						      errbody, sizeof(errbody));
			}
			return;
		}
		memset(body, 0, sizeof(body));
		*(__le32 *)(body + 0) = cpu_to_le32(op |
						    T800_RPC_API_RESP_ID);
		*(__le32 *)(body + 4) = cpu_to_le32(2);
		*(__le32 *)(body + 8) = cpu_to_le32(4);
		*(__le32 *)(body + 12) = cpu_to_le32(0);
		*(__le32 *)(body + 16) = cpu_to_le32(out_len);
		/* Provide success with zeroed ids/values; MD mostly checks
		 * validity markers for optional board ADC probes.
		 */
		memset(body + 20, 0, out_len);
		if (in_len == 425 && in) {
			char adc[34] = { };
			u16 mask = (u16)in[0] | ((u16)in[1] << 8);

			memcpy(adc, in + 384, 33);
			adc[33] = 0;
			dev_info_ratelimited(c->dev,
				"rpc: GET_GPIO_ADC v2 req=0x%x gpioMask=0x%x adc='%s' ct=%u\n",
				mask, (u16)in[2] | ((u16)in[3] << 8), adc,
				le32_to_cpu(*(__le32 *)(in + 421)));
		} else if (in) {
			char adc[34] = { };

			memcpy(adc, in + 230, 33);
			adc[33] = 0;
			dev_info_ratelimited(c->dev,
				"rpc: GET_GPIO_ADC v1 req=0x%x adc='%s'\n",
				in[0], adc);
		}
		t800_ccci_send_packet(c, 1, T800_CH_RPC_TX, body,
				      20 + out_len);
		return;
	}
	if (op == T800_RPC_OP_CCMNI_DATA_PATH) {
		__le32 body[6];
		u32 idx = 0, val = 0;
		bool valid = false;
		int rc;

		if (para == 1 && i >= 1 && args[0].len >= 8 &&
		    args[0].off + 8 <= len) {
			idx = t800_rd32(buf + args[0].off);
			val = t800_rd32(buf + args[0].off + 4);
			valid = true;
			if (idx < ARRAY_SIZE(c->ccmni_txq)) {
				int q = (val == 3) ? 3 : T800_Q_CCMNI_TX;

				WRITE_ONCE(c->ccmni_txq[idx], q);
			}
		}
		body[0] = cpu_to_le32(op | T800_RPC_API_RESP_ID);
		body[1] = cpu_to_le32(2);
		body[2] = cpu_to_le32(4);
		body[3] = cpu_to_le32(valid ? 0 : -2);
		body[4] = cpu_to_le32(4);
		body[5] = cpu_to_le32(valid ? 0 : -2);
		rc = t800_ccci_send_packet(c, 1, T800_CH_RPC_TX, body,
					   sizeof(body));
		dev_info_ratelimited(c->dev,
			"rpc: CCMNI_DATA_PATH para=%u len=%u idx=%u val=%u rc=%d\n",
			para, i ? args[0].len : 0, idx, val, rc);
		return;
	}
	if (op == T800_RPC_OP_DTSI_QUERY) {
		u8 body[88];
		u8 name[65] = { };
		u32 req, val = 0, found = 0;

		if (para != 1 || i < 1 || args[0].len < 2) {
			__le32 errbody[6];

			errbody[0] = cpu_to_le32(op | T800_RPC_API_RESP_ID);
			errbody[1] = cpu_to_le32(2);
			errbody[2] = cpu_to_le32(4);
			errbody[3] = cpu_to_le32(-2);
			errbody[4] = cpu_to_le32(4);
			errbody[5] = cpu_to_le32(-2);
			t800_ccci_send_packet(c, 1, T800_CH_RPC_TX, errbody,
					      sizeof(errbody));
			return;
		}
		/* struct ccci_rpc_md_dtsi_input: req, index, name[64] */
		req = buf[args[0].off];
		{
			u32 nl = args[0].len - 2;
			struct device_node *np;

			if (nl > 64)
				nl = 64;
			memcpy(name, buf + args[0].off + 2, nl);
			name[nl] = '\0';
			np = of_find_compatible_node(NULL, NULL,
						     "mediatek,md_attr_node");
			if (np) {
				if (req == T800_RPC_REQ_PROP_VALUE &&
				    !of_property_read_u32(np, (const char *)name,
							  &val))
					found = 1;
				of_node_put(np);
			}
		}
		memset(body, 0, sizeof(body));
		/* op resp, 2 params: [ret=0][struct ccci_rpc_md_dtsi_output] */
		*(__le32 *)(body + 0) = cpu_to_le32(op | T800_RPC_API_RESP_ID);
		*(__le32 *)(body + 4) = cpu_to_le32(2);
		*(__le32 *)(body + 8) = cpu_to_le32(4);
		*(__le32 *)(body + 12) = cpu_to_le32(0);
		*(__le32 *)(body + 16) = cpu_to_le32(68);
		/* failure marker 0x0F, matching vendor get_md_dtsi_val */
		memset(body + 20, 0x0f, 68);
		if (found)
			*(__le32 *)(body + 20) = cpu_to_le32(val);
		{
			int rc = t800_ccci_send_packet(c, 1, T800_CH_RPC_TX,
						       body, sizeof(body));

			dev_info_ratelimited(c->dev,
				"rpc: DTSI_QUERY req=%u %s found=%u rc=%d\n",
				req, name, found, rc);
		}
		return;
	}
	if (op == T800_RPC_OP_GET_EINT_ATTR && i >= 3) {
		char name[32] = { };
		__le32 body[6];
		u32 nl = min_t(u32, args[0].len, sizeof(name) - 1);
		s32 val = 0;
		int err, rc;

		if (args[2].len >= 4)
			type = t800_rd32(buf + args[2].off);
		if (nl)
			memcpy(name, buf + args[0].off, nl);
		err = t800_eint_attr_lookup(name, type, &val);
		if (err)
			val = err;
		body[0] = cpu_to_le32(op | T800_RPC_API_RESP_ID);
		body[1] = cpu_to_le32(2);
		body[2] = cpu_to_le32(4);
		body[3] = cpu_to_le32(err ? err : 0);
		body[4] = cpu_to_le32(4);
		body[5] = cpu_to_le32(val);
		rc = t800_ccci_send_packet(c, 1, T800_CH_RPC_TX, body,
					   sizeof(body));
		dev_info_ratelimited(c->dev,
			"rpc: GET_EINT_ATTR %s type=%u err=%d val=%d rc=%d\n",
			name, type, err, val, rc);
		return;
	}
	dev_info_ratelimited(c->dev, "rpc: op 0x%08x para=%u unsupported\n",
			     op, para);
	t800_rpc_reply_simple(c, op, -1);
}

static void t800_dispatch_rx(struct t800_ccci *c, u8 *buf, u32 pkg_len)
{
	struct t800_ccci_header *h = (struct t800_ccci_header *)buf;
	u16 ch, seq, assert_bit;

	if (pkg_len < sizeof(*h)) {
		dev_warn(c->dev, "rx short packet %u\n", pkg_len);
		return;
	}
	ch = le16_to_cpu(h->channel);
	seq = t800_hdr_seq(h);
	assert_bit = t800_hdr_assert(h);
	if (ch < T800_CCCI_NUM_CH) {
		if (assert_bit && c->seq_rx[ch] != -1 &&
		    (((s32)seq - c->seq_rx[ch]) & 0x7fff) != 1) {
			dev_warn_ratelimited(c->dev,
					     "rx seq out-of-order ch %u %d->%u\n",
					     ch, c->seq_rx[ch], seq);
		}
		c->seq_rx[ch] = seq;
	}
	dev_dbg_ratelimited(c->dev,
		"ccif rx ch=%u len=%u data0=0x%x data1=0x%x res=0x%x\n",
		ch, pkg_len, le32_to_cpu(h->data[0]),
		le32_to_cpu(h->data[1]), le32_to_cpu(h->reserved));
	switch (ch) {
	case T800_CH_CONTROL_RX:
		if (le32_to_cpu(h->data[1]) == T800_MD_INIT_START_BOOT) {
			if (le32_to_cpu(h->reserved) == T800_MD_INIT_CHK_ID)
				dev_warn(c->dev,
					 "HS1 arrived on control ring\n");
			else
				t800_handle_hs2(c, le32_to_cpu(h->reserved));
		} else if (le32_to_cpu(h->data[1]) == T800_MD_EX) {
			struct t800_ccci_header reply;

			dev_info(c->dev,
				"ctrl MD_EX data0=0x%x res=0x%x len=%u\n",
				le32_to_cpu(h->data[0]),
				le32_to_cpu(h->reserved), pkg_len);
			if (le32_to_cpu(h->reserved) == T800_MD_EX_CHK_ID) {
				memset(&reply, 0, sizeof(reply));
				reply.data[0] =
					cpu_to_le32(T800_CCCI_MAGIC_NUM);
				reply.data[1] = cpu_to_le32(T800_MD_EX);
				reply.channel =
					cpu_to_le16(T800_CH_CONTROL_TX);
				reply.reserved =
					cpu_to_le32(T800_MD_EX_CHK_ID);
				t800_ccci_send_raw(c, 0, &reply,
						   sizeof(reply));
			}
			/* Expose the failed modem to userspace (md1:5) so the
			 * modem supervisor restarts it without a reboot.
			 */
			t800_set_state(c, T800_CCCI_MD_EXCEPTION);
		} else {
			dev_info(c->dev,
				"ctrl msg data0=0x%x data1=0x%x res=0x%x len=%u\n",
				le32_to_cpu(h->data[0]),
				le32_to_cpu(h->data[1]),
				le32_to_cpu(h->reserved), pkg_len);
		}
		break;
	case T800_CH_UART2_RX:
		t800_ccci_tty_rx(c, buf + sizeof(*h), pkg_len - sizeof(*h));
		break;
	case T800_CH_FS_RX:
		if (c->ports_inited) {
			u32 len = pkg_len;

			if (le32_to_cpu(h->data[0]) == T800_CCCI_MAGIC_NUM &&
			    len > sizeof(*h))
				len = sizeof(*h);
			dev_dbg_ratelimited(c->dev,
				"ccif: fs rx len=%u op=0x%x np=%u\n", len,
				len >= 24 ? t800_rd32(buf + 16) : 0,
				len >= 24 ? t800_rd32(buf + 20) : 0);
			t800_ccci_port_rx(&c->fs_port, buf, len);
		}
		break;
	case T800_CH_PCM_RX:
		if (c->ports_inited)
			t800_ccci_port_rx(&c->aud_port, buf, pkg_len);
		break;
	case T800_CH_RPC_RX:
		t800_rpc_rx(c, buf, pkg_len);
		break;
	case T800_CH_SYSTEM_RX:
		dev_dbg(c->dev, "system msg 0x%x reserved 0x%x\n",
			le32_to_cpu(h->data[1]), le32_to_cpu(h->reserved));
		break;
	default: {
		void *ctx = NULL;
		t800_ccci_rx_cb_t cb = t800_ccci_find_rx(ch, &ctx);

		if (cb)
			cb(ctx, h, buf + sizeof(*h), pkg_len - sizeof(*h));
		else
			dev_dbg(c->dev, "drop rx ch %u len %u\n", ch, pkg_len);
		break;
	}
	}
}

static void t800_drain_rings(struct t800_ccci *c,
			     struct t800_ringbuf **rings)
{
	int q;

	for (q = 0; q < T800_QUEUE_NUM; q++) {
		struct t800_ringbuf *rb = rings[q];
		int budget = 32;

		if (!rb || !rb->rx_len)
			continue;
		while (budget-- > 0) {
			unsigned long flags;
			int pkg_len;
			u8 *buf;

			spin_lock_irqsave(&c->ring_lock[q], flags);
			pkg_len = t800_ring_readable(rb);
			if (pkg_len <= 0) {
				spin_unlock_irqrestore(&c->ring_lock[q], flags);
				if (pkg_len != -EAGAIN && pkg_len != -ENODEV)
					dev_warn_ratelimited(c->dev,
						"ccif: ring q%d err %d\n",
						q, pkg_len);
				break;
			}
			buf = kmalloc(pkg_len, GFP_ATOMIC);
			if (!buf) {
				spin_unlock_irqrestore(&c->ring_lock[q], flags);
				break;
			}
			t800_ring_read(rb, buf, pkg_len);
			t800_ring_advance(rb, pkg_len);
			spin_unlock_irqrestore(&c->ring_lock[q], flags);
			t800_dispatch_rx(c, buf, pkg_len);
			kfree(buf);
		}
	}
}

static void t800_rx_drain(struct t800_ccci *c)
{
	t800_drain_rings(c, c->rings);
	t800_drain_rings(c, c->rings_exp);
}

static void t800_irq_work_fn(struct work_struct *work)
{
	struct t800_ccci *c = container_of(work, struct t800_ccci, irq_work);
	u32 exc;

	exc = atomic_xchg(&c->pending_exc, 0);
	/*
	 * CCIF high-priority channels (MT6771 / MD generation >= 6293):
	 *   16 D2H_EXCEPTION_INIT (MD fatal exception, needs EE ACK)
	 *   17 D2H_EXCEPTION_INIT_DONE
	 *   18 D2H_EXCEPTION_CLEARQ_DONE
	 *   19 D2H_EXCEPTION_ALLQ_RESET
	 *   20 AP_MD_PEER_WAKEUP (ordinary MD wake request, not an error)
	 *   21 AP_MD_SEQ_ERROR
	 */
	if (exc & BIT(20))
		dev_dbg_ratelimited(c->dev, "MD peer wakeup\n");
	if (exc & BIT(16)) {
		dev_info(c->dev, "MD exception (EE init), sending ACK\n");
		t800_ccif_notify(c, 16);
		t800_set_state(c, T800_CCCI_MD_EXCEPTION);
	}
	if (exc & BIT(17))
		dev_dbg(c->dev, "EE init done\n");
	if (exc & BIT(18)) {
		dev_dbg(c->dev, "EE clearq -> H2D_EXCEPTION_CLEARQ_ACK\n");
		t800_ccif_notify(c, 17);
	}
	if (exc & BIT(19))
		dev_dbg(c->dev, "EE all queues reset\n");
	if (exc & BIT(21))
		dev_warn_ratelimited(c->dev, "MD CCIF sequence error\n");
	if (exc & ~(BIT(16) | BIT(17) | BIT(18) | BIT(19) | BIT(20) | BIT(21)))
		dev_warn_ratelimited(c->dev, "CCIF reserved exception status 0x%x\n",
				     exc);
	if (atomic_xchg(&c->pending_sram, 0))
		t800_handle_sram(c);
	if (atomic_xchg(&c->pending_rings, 0))
		t800_rx_drain(c);
}

static irqreturn_t t800_ccif_isr(int irq, void *data)
{
	struct t800_ccci *c = data;
	void __iomem *ap = c->ap_io[0];
	u32 ch;

	if (!ap)
		return IRQ_NONE;
	ch = readl_relaxed(ap + T800_CCIF_REG_RCHNUM);
	if (!ch) {
		dev_dbg_ratelimited(c->dev, "ccif: irq with RCHNUM 0\n");
		return IRQ_NONE;
	}
	dev_dbg_ratelimited(c->dev, "ccif: isr RCHNUM=0x%08x state=%d\n",
			    ch, t800_ccci_get_state(c));
	/* Ack the low channel group handled by this line. */
	writel_relaxed(ch & 0xffff, ap + T800_CCIF_REG_ACK);
	if (ch & BIT(15))
		atomic_set(&c->pending_sram, 1);
	if (ch & 0xff)
		atomic_or(ch & 0xff, &c->pending_rings);
	if (ch & ~0xffffu)
		dev_dbg_ratelimited(c->dev, "ccif: high irq status 0x%08x\n",
				    ch);
	schedule_work(&c->irq_work);
	return IRQ_HANDLED;
}

static irqreturn_t t800_ccif_isr1(int irq, void *data)
{
	struct t800_ccci *c = data;
	void __iomem *ap = c->ap_io[0];
	u32 ch;

	if (!ap)
		return IRQ_NONE;
	ch = readl_relaxed(ap + T800_CCIF_REG_RCHNUM);
	if (!ch)
		return IRQ_NONE;
	dev_dbg(c->dev, "ccif: isr1 RCHNUM=0x%08x\n", ch);
	writel_relaxed(ch & (0xffffu << 15), ap + T800_CCIF_REG_ACK);
	if (ch & 0xffff0000u) {
		atomic_or(ch & 0xffff0000u, &c->pending_exc);
		schedule_work(&c->irq_work);
	}
	return IRQ_HANDLED;
}

static int t800_map_one_irq(struct t800_ccci *c, u32 spi, int *out)
{
	struct irq_fwspec fwspec = { };
	struct device_node *intc;
	unsigned int type = IRQ_TYPE_LEVEL_LOW;
	int virq;

	intc = of_find_compatible_node(NULL, NULL, "mediatek,mt8183-sysirq");
	if (!intc)
		intc = of_find_compatible_node(NULL, NULL,
					       "mediatek,mt6577-sysirq");
	if (!intc) {
		intc = of_find_compatible_node(NULL, NULL, "arm,gic-v3");
		type = IRQ_TYPE_LEVEL_HIGH;
	}
	if (!intc) {
		dev_err(c->dev, "ccif: no sysirq/gic interrupt controller\n");
		return -ENODEV;
	}
	fwspec.fwnode = of_fwnode_handle(intc);
	fwspec.param_count = 3;
	fwspec.param[0] = 0; /* SPI */
	fwspec.param[1] = spi;
	fwspec.param[2] = type;
	virq = irq_create_fwspec_mapping(&fwspec);
	of_node_put(intc);
	if (!virq) {
		dev_err(c->dev, "ccif: fwspec mapping failed hwirq=0x%x\n", spi);
		return -EINVAL;
	}
	if (type == IRQ_TYPE_LEVEL_LOW) {
		int ret = irq_set_irq_type(virq, IRQ_TYPE_LEVEL_LOW);

		if (ret)
			dev_warn(c->dev,
				 "ccif: irq_set_irq_type(low) failed %d\n", ret);
	}
	*out = virq;
	dev_info(c->dev, "ccif irq mapped: virq=%d spi=0x%x polarity=%s\n",
		 virq, spi, type == IRQ_TYPE_LEVEL_LOW ? "low" : "high");
	return 0;
}

static int t800_map_irq(struct t800_ccci *c)
{
	int ret;

	if (c->irq <= 0) {
		ret = t800_map_one_irq(c, T800_CCIF_IRQ(0), &c->irq);
		if (ret)
			return ret;
	}
	if (c->irq1 <= 0) {
		ret = t800_map_one_irq(c, T800_CCIF_IRQ(0) + 1, &c->irq1);
		if (ret)
			return ret;
	}
	return 0;
}

int t800_ccci_ccif_init(struct t800_ccci *c)
{
	int i, ret;

	c->md_state = T800_CCCI_MD_DISABLED;
	spin_lock_init(&c->state_lock);
	init_waitqueue_head(&c->state_wq);
	atomic_set(&c->pending_rings, 0);
	atomic_set(&c->pending_sram, 0);
	atomic_set(&c->pending_exc, 0);
	INIT_WORK(&c->irq_work, t800_irq_work_fn);
	spin_lock_init(&c->tx_notify_lock);
	INIT_DELAYED_WORK(&c->tx_notify_work, t800_tx_notify_work_fn);
	c->tx_notify_pending = 0;
	for (i = 0; i < T800_QUEUE_NUM; i++)
		spin_lock_init(&c->ring_lock[i]);
	for (i = 0; i < T800_CCCI_NUM_CH; i++)
		c->seq_rx[i] = -1;
	ret = t800_map_irq(c);
	if (ret)
		return ret;
	return 0;
}

void t800_ccci_ccif_exit(struct t800_ccci *c)
{
	if (c->irq_requested) {
		disable_irq(c->irq);
		free_irq(c->irq, c);
		c->irq_requested = false;
	}
	if (c->irq1_requested) {
		disable_irq(c->irq1);
		free_irq(c->irq1, c);
		c->irq1_requested = false;
	}
	cancel_work_sync(&c->irq_work);
	cancel_delayed_work_sync(&c->tx_notify_work);
	t800_ring_free(c->rings);
	t800_ring_free(c->rings_exp);
	if (c->irq > 0) {
		irq_dispose_mapping(c->irq);
		c->irq = 0;
	}
	if (c->irq1 > 0) {
		irq_dispose_mapping(c->irq1);
		c->irq1 = 0;
	}
}

int t800_ccci_start(struct t800_ccci *c)
{
	int ret, i;

	if (t800_ccci_get_state(c) == T800_CCCI_MD_READY)
		return 0;
	if (c->started)
		return -EBUSY;

	dev_info(c->dev, "starting MD1 boot sequence\n");
	t800_set_state(c, T800_CCCI_MD_WAIT_HS1);
	t800_clear_smem(c, true);
	for (i = 0; i < T800_CCCI_NUM_CH; i++) {
		c->seq_tx[i] = 0;
		c->seq_rx[i] = -1;
	}
	c->multi_md_mpu = false;
	ret = t800_ring_fill(c, c->rings, t800_rx_queue_size,
			     t800_tx_queue_size);
	if (ret)
		return ret;
	ret = t800_ring_fill(c, c->rings_exp, t800_rx_exp_queue_size,
			     t800_tx_exp_queue_size);
	if (ret)
		return ret;
	t800_ccci_cldma_prepare(c);
	t800_cldma_prepare(c);
	ret = t800_ccci_power_on(c);
	if (ret)
		return ret;
	t800_reset_ccif(c);
	/* Drop any stale CCIF interrupt status left by the bootloader. */
	writel(0xffff, c->ap_io[0] + T800_CCIF_REG_ACK);
	(void)readl(c->ap_io[0] + T800_CCIF_REG_RCHNUM);
	if (!c->irq_requested) {
		ret = request_irq(c->irq, t800_ccif_isr, IRQF_SHARED,
				  "t800-ccci", c);
		if (ret) {
			dev_err(c->dev, "ccif: request_irq %d failed %d\n",
				c->irq, ret);
			return ret;
		}
		c->irq_requested = true;
	}
	if (!c->irq1_requested) {
		ret = request_irq(c->irq1, t800_ccif_isr1, IRQF_SHARED,
				  "t800-ccci1", c);
		if (ret) {
			dev_err(c->dev, "ccif: request_irq1 %d failed %d\n",
				c->irq1, ret);
			return ret;
		}
		c->irq1_requested = true;
	}
	c->started = true;
	t800_ccci_let_md_go(c);
	t800_cldma_start(c);
	dev_info(c->dev, "MD1 released, waiting for HS1\n");
	return 0;
}

void t800_ccci_stop(struct t800_ccci *c)
{
	if (!c->started)
		return;
	t800_set_state(c, T800_CCCI_MD_DISABLED);
	if (c->irq_requested) {
		disable_irq(c->irq);
		free_irq(c->irq, c);
		c->irq_requested = false;
	}
	if (c->irq1_requested) {
		disable_irq(c->irq1);
		free_irq(c->irq1, c);
		c->irq1_requested = false;
	}
	t800_cldma_stop(c);
	t800_ccci_power_off(c);
	c->started = false;
}
