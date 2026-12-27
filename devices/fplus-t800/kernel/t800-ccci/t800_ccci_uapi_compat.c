// SPDX-License-Identifier: GPL-2.0-only
/*
 * Vendor-compatible character devices and ioctl ABI for the T800 CCCI port.
 *
 * Exposes /dev/ccci_ioctl0..4, /dev/ccci_fs and /dev/ccci_md{1,x}_sta.
 * The ioctl numbers are the values observed in the stock 4.14 kernel and
 * vendor ccci_mdinit/ccci_fsd/libccci_util binaries.
 */
#include <linux/cdev.h>
#include <linux/compat.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/poll.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/timekeeping.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <asm/pgtable.h>

#include "t800_ccci.h"

/* Additional vendor ioctls used by ccci_mdinit/ccci_fsd. */
#define T800_IOC_FORCE_MD_ASSERT	0x00004304u
#define T800_IOC_GET_EXT_MD_POST_FIX	0x80044322u
#define T800_IOC_GET_CFG_SETTING	0x40044327u
#define T800_IOC_GET_MD_PROTOCOL_TYPE	0x8010432au
#define T800_IOC_GET_MD_IMG_EXIST	0x8004431eu
#define T800_MD_PROTO_VERSION		"6293"
#define T800_IMG_POSTFIX_LEN		16
#define T800_MAX_IMG_NUM		26

/* /dev/ccci_md*_sta reset-lock broadcast ioctls (ccci_util_broadcast). */
#define T800_IOC_HOLD_RST_LOCK		0x00004200u
#define T800_IOC_FREE_RST_LOCK		0x00004201u
#define T800_IOC_GET_HOLD_RST_CNT	0x00004202u
#define T800_IOC_SHOW_LOCK_USER		0x00004203u

enum t800_mdev_kind {
	T800_MDEV_IOCTL = 0,
	T800_MDEV_FS,
	T800_MDEV_MDSTA,
	T800_MDEV_MONITOR,
	T800_MDEV_CCB_CTRL,
	T800_MDEV_CCB_USER,
	T800_MDEV_AUD,
};

struct t800_mdev {
	struct miscdevice misc;
	enum t800_mdev_kind kind;
	int index;
};

static struct t800_mdev t800_mdevs[] = {
	{ .misc = { .name = "ccci_ioctl0" }, .kind = T800_MDEV_IOCTL, .index = 0 },
	{ .misc = { .name = "ccci_ioctl1" }, .kind = T800_MDEV_IOCTL, .index = 1 },
	{ .misc = { .name = "ccci_ioctl2" }, .kind = T800_MDEV_IOCTL, .index = 2 },
	{ .misc = { .name = "ccci_ioctl3" }, .kind = T800_MDEV_IOCTL, .index = 3 },
	{ .misc = { .name = "ccci_ioctl4" }, .kind = T800_MDEV_IOCTL, .index = 4 },
	{ .misc = { .name = "ccci_fs" }, .kind = T800_MDEV_FS, .index = 0 },
	{ .misc = { .name = "ccci_md1_sta" }, .kind = T800_MDEV_MDSTA, .index = 1 },
	{ .misc = { .name = "ccci_mdx_sta" }, .kind = T800_MDEV_MDSTA, .index = -1 },
	{ .misc = { .name = "ccci_monitor" }, .kind = T800_MDEV_MONITOR, .index = 0 },
	{ .misc = { .name = "ccci_aud" }, .kind = T800_MDEV_AUD, .index = 0 },
	{ .misc = { .name = "ccci_ccb_ctrl" }, .kind = T800_MDEV_CCB_CTRL, .index = 0 },
	{ .misc = { .name = "ccci_ccb_dhl" }, .kind = T800_MDEV_CCB_USER, .index = 0 },
	{ .misc = { .name = "ccci_ccb_md_monitor" }, .kind = T800_MDEV_CCB_USER, .index = 1 },
	{ .misc = { .name = "ccci_ccb_meta" }, .kind = T800_MDEV_CCB_USER, .index = 2 },
};
#define T800_MDEV_COUNT ARRAY_SIZE(t800_mdevs)

static struct t800_ccci *t800_ccci_g;
static struct t800_port t800_mon_port;
static bool t800_mdevs_registered;

/* ------------------------------------------------------------------ */
/* Per-port receive queues (ccci_fs today, reusable for other ports). */
/* ------------------------------------------------------------------ */

int t800_ccci_port_init(struct t800_ccci *c, struct t800_port *p,
			const char *name, int rx_ch, int tx_ch, int rxq, int txq,
			bool user_header)
{
	memset(p, 0, sizeof(*p));
	p->c = c;
	p->name = name;
	p->rx_ch = rx_ch;
	p->tx_ch = tx_ch;
	p->rxq = rxq;
	p->txq = txq;
	p->user_header = user_header;
	spin_lock_init(&p->lock);
	init_waitqueue_head(&p->wq);
	INIT_LIST_HEAD(&p->rxq_list);
	return 0;
}

void t800_ccci_port_exit(struct t800_port *p)
{
	struct t800_pkt *pkt, *tmp;
	unsigned long flags;

	spin_lock_irqsave(&p->lock, flags);
	list_for_each_entry_safe(pkt, tmp, &p->rxq_list, list) {
		list_del(&pkt->list);
		kfree(pkt);
	}
	kfree(p->cur);
	p->cur = NULL;
	spin_unlock_irqrestore(&p->lock, flags);
}

void t800_ccci_port_rx(struct t800_port *p, const u8 *data, size_t len)
{
	struct t800_pkt *pkt;
	unsigned long flags;

	if (!len)
		return;
	pkt = kmalloc(sizeof(*pkt) + len, GFP_ATOMIC);
	if (!pkt)
		return;
	pkt->len = len;
	memcpy(pkt->data, data, len);
	spin_lock_irqsave(&p->lock, flags);
	list_add_tail(&pkt->list, &p->rxq_list);
	spin_unlock_irqrestore(&p->lock, flags);
	wake_up_interruptible(&p->wq);
}

static struct t800_pkt *port_take_pkt(struct t800_port *p, bool nonblock)
{
	struct t800_pkt *pkt = NULL;
	unsigned long flags;

	for (;;) {
		spin_lock_irqsave(&p->lock, flags);
		if (!p->cur && !list_empty(&p->rxq_list)) {
			pkt = list_first_entry(&p->rxq_list,
					       struct t800_pkt, list);
			list_del(&pkt->list);
			p->cur = pkt;
			p->cur_off = 0;
		}
		if (p->cur) {
			spin_unlock_irqrestore(&p->lock, flags);
			return p->cur;
		}
		spin_unlock_irqrestore(&p->lock, flags);
		if (nonblock)
			return NULL;
		if (wait_event_interruptible(p->wq,
					     !list_empty(&p->rxq_list)))
			return NULL;
	}
}

static ssize_t port_read(struct t800_port *p, char __user *buf, size_t count,
			 bool nonblock)
{
	struct t800_pkt *pkt;
	size_t avail, n;
	unsigned long flags;

	pkt = port_take_pkt(p, nonblock);
	if (!pkt)
		return nonblock ? -EAGAIN : -EINTR;
	spin_lock_irqsave(&p->lock, flags);
	avail = pkt->len - p->cur_off;
	n = min(count, avail);
	spin_unlock_irqrestore(&p->lock, flags);
	if (!n)
		return 0;
	if (copy_to_user(buf, pkt->data + p->cur_off, n))
		return -EFAULT;
	spin_lock_irqsave(&p->lock, flags);
	p->cur_off += n;
	if (p->cur_off >= p->cur->len) {
		kfree(p->cur);
		p->cur = NULL;
		p->cur_off = 0;
	}
	spin_unlock_irqrestore(&p->lock, flags);
	return n;
}

/* ------------------------------------------------------------------ */
/* md status broadcast devices (/dev/ccci_md1_sta, /dev/ccci_mdx_sta). */
/* ------------------------------------------------------------------ */

struct t800_sta_event {
	struct list_head list;
	s64 tv_sec;
	s64 tv_usec;
	s32 md_id;
	s32 event_type;
	char reason[32];
};

struct t800_sta_file {
	struct list_head node;
	struct list_head events;
	wait_queue_head_t wq;
	int exit;
};

static LIST_HEAD(t800_sta_clients);
static DEFINE_SPINLOCK(t800_sta_lock);
static struct t800_sta_event t800_last_sta[T800_CCCI_MAX_MD];
static bool t800_last_sta_valid[T800_CCCI_MAX_MD];

void t800_ccci_status_event(struct t800_ccci *c, int event_type,
			    const char *reason)
{
	struct t800_sta_file *f;
	struct timespec64 ts;
	struct t800_sta_event *e, *last;
	unsigned long flags;
	int md = 0;

	if (!c)
		return;
	ktime_get_real_ts64(&ts);
	spin_lock_irqsave(&t800_sta_lock, flags);
	last = &t800_last_sta[md];
	last->tv_sec = ts.tv_sec;
	last->tv_usec = ts.tv_nsec / 1000;
	last->md_id = md;
	last->event_type = event_type;
	strscpy(last->reason, reason ? reason : "----", sizeof(last->reason));
	t800_last_sta_valid[md] = true;
	list_for_each_entry(f, &t800_sta_clients, node) {
		e = kmalloc(sizeof(*e), GFP_ATOMIC);
		if (!e)
			continue;
		*e = *last;
		list_add_tail(&e->list, &f->events);
		wake_up_interruptible(&f->wq);
	}
	spin_unlock_irqrestore(&t800_sta_lock, flags);
}

static struct t800_sta_file *sta_open(struct t800_mdev *md)
{
	struct t800_sta_file *f;
	unsigned long flags;

	f = kzalloc(sizeof(*f), GFP_KERNEL);
	if (!f)
		return ERR_PTR(-ENOMEM);
	INIT_LIST_HEAD(&f->events);
	init_waitqueue_head(&f->wq);
	spin_lock_irqsave(&t800_sta_lock, flags);
	list_add_tail(&f->node, &t800_sta_clients);
	if (t800_last_sta_valid[0]) {
		struct t800_sta_event *e = kmalloc(sizeof(*e), GFP_ATOMIC);

		if (e) {
			*e = t800_last_sta[0];
			list_add_tail(&e->list, &f->events);
		}
		wake_up_interruptible(&f->wq);
	}
	spin_unlock_irqrestore(&t800_sta_lock, flags);
	return f;
}

static int sta_release(struct t800_sta_file *f)
{
	struct t800_sta_event *e, *tmp;
	unsigned long flags;

	if (!f)
		return 0;
	spin_lock_irqsave(&t800_sta_lock, flags);
	list_del(&f->node);
	spin_unlock_irqrestore(&t800_sta_lock, flags);
	list_for_each_entry_safe(e, tmp, &f->events, list) {
		list_del(&e->list);
		kfree(e);
	}
	kfree(f);
	return 0;
}

static ssize_t sta_read(struct t800_sta_file *f, struct file *file,
			char __user *buf, size_t count, loff_t *ppos)
{
	struct t800_sta_event *e;
	unsigned long flags;
	bool nonblock = file->f_flags & O_NONBLOCK;
	int ret;

	for (;;) {
		spin_lock_irqsave(&t800_sta_lock, flags);
		if (!list_empty(&f->events)) {
			e = list_first_entry(&f->events, struct t800_sta_event,
					     list);
			list_del(&e->list);
			spin_unlock_irqrestore(&t800_sta_lock, flags);
			break;
		}
		spin_unlock_irqrestore(&t800_sta_lock, flags);
		if (nonblock)
			return -EAGAIN;
		ret = wait_event_interruptible(f->wq,
					       !list_empty(&f->events) ||
					       f->exit);
		if (ret)
			return ret;
		if (f->exit)
			return 0;
	}
	if (in_compat_syscall()) {
		struct {
			s32 tv_sec;
			s32 tv_usec;
			s32 md_id;
			s32 event_type;
			char reason[32];
		} ev;

		memset(&ev, 0, sizeof(ev));
		ev.tv_sec = (s32)e->tv_sec;
		ev.tv_usec = (s32)e->tv_usec;
		ev.md_id = e->md_id;
		ev.event_type = e->event_type;
		memcpy(ev.reason, e->reason, sizeof(ev.reason));
		if (count < sizeof(ev)) {
			kfree(e);
			return -EINVAL;
		}
		if (copy_to_user(buf, &ev, sizeof(ev))) {
			kfree(e);
			return -EFAULT;
		}
		kfree(e);
		return sizeof(ev);
	} else {
		struct {
			s64 tv_sec;
			s64 tv_usec;
			s32 md_id;
			s32 event_type;
			char reason[32];
		} ev;

		memset(&ev, 0, sizeof(ev));
		ev.tv_sec = e->tv_sec;
		ev.tv_usec = e->tv_usec;
		ev.md_id = e->md_id;
		ev.event_type = e->event_type;
		memcpy(ev.reason, e->reason, sizeof(ev.reason));
		if (count < sizeof(ev)) {
			kfree(e);
			return -EINVAL;
		}
		if (copy_to_user(buf, &ev, sizeof(ev))) {
			kfree(e);
			return -EFAULT;
		}
		kfree(e);
		return sizeof(ev);
	}
}

/* ------------------------------------------------------------------ */
/* ioctl dispatch.                                                    */
/* ------------------------------------------------------------------ */

static long t800_ccci_fsm_ioctl(struct t800_ccci *c, unsigned int cmd,
				unsigned long arg)
{
	u32 val;
	long ret = 0;

	switch (cmd) {
	case T800_IOC_GET_MD_STATE:
		val = t800_ccci_get_user_state(c);
		if (put_user(val, (u32 __user *)arg))
			return -EFAULT;
		return 0;
	case T800_IOC_GET_OTHER_MD_STATE:
		if (put_user(0, (u32 __user *)arg))
			return -EFAULT;
		return 0;
	case T800_IOC_GET_MD_INFO:
	case T800_IOC_GET_MD_EX_TYPE:
	case T800_IOC_GET_MD_INFO_ALT:
		if (put_user(0, (u32 __user *)arg))
			return -EFAULT;
		return 0;
	case T800_IOC_GET_MD_TYPE:
	case T800_IOC_GET_MD_TYPE_SAVING:
		if (put_user(0, (u32 __user *)arg))
			return -EFAULT;
		return 0;
	case T800_IOC_GET_MD_BOOT_MODE:
		val = c->md_boot_mode ? c->md_boot_mode : 1;
		if (put_user(val, (u32 __user *)arg))
			return -EFAULT;
		return 0;
	case 0x4004433au: /* CCCI_IOC_SET_MD_BOOT_MODE */
		if (copy_from_user(&val, (void __user *)arg, sizeof(val)))
			return -EFAULT;
		c->md_boot_mode = val;
		return 0;
	case T800_IOC_DO_START_MD:
		dev_info(c->dev, "ioctl DO_START_MD from %s\n", current->comm);
		return t800_ccci_start(c);
	case T800_IOC_DO_STOP_MD:
		if (arg) {
			if (copy_from_user(&val, (void __user *)arg,
					   sizeof(val)))
				val = 0;
		}
		dev_info(c->dev, "ioctl DO_STOP_MD(%u) from %s\n", val,
			 current->comm);
		t800_ccci_stop(c);
		return 0;
	case T800_IOC_SET_BOOT_DATA: {
		u32 data[16] = { };
		int i;

		if (copy_from_user(data, (void __user *)arg, sizeof(data)))
			return -EFAULT;
		c->mdlg_mode = data[0];
		c->sbp_code = data[1];
		c->md_dump_flag = data[2];
		dev_info(c->dev,
			 "SET_BOOT_DATA from %s: mdlg=0x%08x sbp=0x%x dump=0x%x\n",
			 current->comm, c->mdlg_mode, c->sbp_code,
			 c->md_dump_flag);
		for (i = 3; i < 16; i++)
			dev_dbg(c->dev, "  boot_data[%d]=0x%x\n", i, data[i]);
		return 0;
	}
	case T800_IOC_SET_MD_IMG_EXIST:
	case T800_IOC_SIM_LOCK_RANDOM_PATTERN:
	case T800_IOC_SET_EFUN:
	case 0x40044332u: /* CCCI_IOC_SMEM_TX_NOTIFY */
	case 0x40044340u:
		if (arg && copy_from_user(&val, (void __user *)arg,
					  sizeof(val)))
			return -EFAULT;
		val = 0;
		(void)val;
		return 0;
	case T800_IOC_SEND_RUNTIME_DATA:
		dev_info(c->dev, "ioctl SEND_RUNTIME_DATA from %s\n",
			 current->comm);
		return 0;
	case T800_IOC_RELOAD_MD_TYPE:
	case T800_IOC_RESET_MD1_MD3_PCCIF:
	case T800_IOC_SEND_BATTERY_INFO:
		return 0;
	case T800_IOC_SMEM_BASE:
	case T800_IOC_SMEM_LEN:
	case T800_IOC_SMEM_GET_STATE:
	case T800_IOC_GET_CCB_CONFIG_LENGTH:
		/* Only meaningful for port_smem users; zero is a safe value. */
		if (put_user(0, (u32 __user *)arg))
			return -EFAULT;
		return 0;
	case T800_IOC_GET_CCB_CONFIG:
	case T800_IOC_CCB_CTRL_INFO:
		if (arg) {
			u8 tmp[24] = { };

			if (copy_to_user((void __user *)arg, tmp,
					 cmd == T800_IOC_GET_CCB_CONFIG ?
					 24 : 16))
				return -EFAULT;
		}
		return 0;
	case T800_IOC_SET_HEADER:
	case T800_IOC_CLR_HEADER:
		return 0;
	case 0x8004430cu:
	case 0x80044315u:
	case 0x80044319u:
		/* Alternate encodings seen in daemon disassembly. */
		if (put_user(0, (u32 __user *)arg))
			return -EFAULT;
		return 0;
	case T800_IOC_FORCE_MD_ASSERT:
		dev_info_ratelimited(c->dev,
				     "ioctl FORCE_MD_ASSERT from %s\n",
				     current->comm);
		t800_ccci_status_event(c, T800_MD_STA_EV_F_ASSERT_REQUEST,
				       current->comm);
		t800_ccci_stop(c);
		return 0;
	case T800_IOC_GET_EXT_MD_POST_FIX: {
		char postfix[T800_IMG_POSTFIX_LEN] = { };

		if (copy_to_user((void __user *)arg, postfix, sizeof(postfix)))
			return -EFAULT;
		return 0;
	}
	case T800_IOC_GET_CFG_SETTING: {
		/* struct ccci_sim_setting { int sim_mode, slot1_mode, slot2_mode; } */
		int cfg[3] = { 0, 0, 0 };

		if (copy_to_user((void __user *)arg, cfg, sizeof(cfg)))
			return -EFAULT;
		return 0;
	}
	case T800_IOC_GET_MD_PROTOCOL_TYPE:
		if (copy_to_user((void __user *)arg, T800_MD_PROTO_VERSION,
				 sizeof(T800_MD_PROTO_VERSION)))
			return -EFAULT;
		return 0;
	case T800_IOC_GET_MD_IMG_EXIST: {
		u32 imgs[T800_MAX_IMG_NUM] = { 0 };

		imgs[0] = 1; /* modem image type present */
		if (copy_to_user((void __user *)arg, imgs, sizeof(imgs)))
			return -EFAULT;
		return 0;
	}
	default:
		dev_info_ratelimited(c->dev,
				     "ioctl: unknown cmd 0x%08x arg=0x%lx from %s\n",
				     cmd, arg, current->comm);
		ret = -ENOTTY;
		break;
	}
	return ret;
}

struct t800_file {
	struct t800_mdev *md;
	struct t800_sta_file *sta;
	u32 smem_state;
	bool aud_speech_on;
};

/* ------------------------------------------------------------------ */
/* CCB shared-memory port ABI (vendor mt6771/ccci_platform.c table).  */
/* ------------------------------------------------------------------ */

#define T800_CCB_PAGE_MD_HW	512u
#define T800_CCB_DUMMY_PAGE	128u
#define T800_CCB_DUMMY_PAD	5u

static const struct t800_ccb_config t800_ccb_configs[] = {
	{ T800_SMEM_CCB_DHL, 0, {0}, 1024, 1024,
	  1024 * 32, 1024 * 32 },
	{ T800_SMEM_CCB_DHL, 0, {0}, 20 * 1024, 128,
	  20 * 1024 * 6, 128 },
	{ T800_SMEM_CCB_DHL, 0, {0}, T800_CCB_PAGE_MD_HW, 1024,
	  T800_CCB_PAGE_MD_HW * 72, 1024 * 32 },
	{ T800_SMEM_CCB_DHL, 0, {0}, T800_CCB_PAGE_MD_HW, 128,
	  T800_CCB_PAGE_MD_HW * 64, 128 },
	{ T800_SMEM_CCB_DHL, 0, {0}, T800_CCB_PAGE_MD_HW, 128,
	  T800_CCB_PAGE_MD_HW * 64, 128 },
	{ T800_SMEM_CCB_DHL, 0, {0}, T800_CCB_PAGE_MD_HW, 128,
	  T800_CCB_PAGE_MD_HW * 256, 128 },
	{ T800_SMEM_CCB_DHL, 0, {0}, T800_CCB_DUMMY_PAGE, T800_CCB_DUMMY_PAGE,
	  T800_CCB_DUMMY_PAGE, T800_CCB_DUMMY_PAGE },
	{ T800_SMEM_CCB_DHL, 0, {0}, T800_CCB_DUMMY_PAGE, T800_CCB_DUMMY_PAGE,
	  T800_CCB_DUMMY_PAGE, T800_CCB_DUMMY_PAGE },
	{ T800_SMEM_CCB_DHL, 0, {0}, T800_CCB_DUMMY_PAGE, T800_CCB_DUMMY_PAGE,
	  T800_CCB_DUMMY_PAGE, T800_CCB_DUMMY_PAGE },
	{ T800_SMEM_CCB_DHL, 0, {0}, T800_CCB_DUMMY_PAGE, T800_CCB_DUMMY_PAGE,
	  T800_CCB_DUMMY_PAGE, T800_CCB_DUMMY_PAGE },
	{ T800_SMEM_CCB_DHL, 0, {0}, T800_CCB_DUMMY_PAGE, T800_CCB_DUMMY_PAGE,
	  T800_CCB_DUMMY_PAGE, T800_CCB_DUMMY_PAGE },
	{ T800_SMEM_CCB_DHL, 0, {0}, T800_CCB_DUMMY_PAGE, T800_CCB_DUMMY_PAGE,
	  T800_CCB_DUMMY_PAGE, T800_CCB_DUMMY_PAGE },
	{ T800_SMEM_CCB_DHL, 0, {0}, T800_CCB_DUMMY_PAGE, T800_CCB_DUMMY_PAGE,
	  T800_CCB_DUMMY_PAGE, T800_CCB_DUMMY_PAGE },
	{ T800_SMEM_CCB_DHL, 0, {0}, T800_CCB_DUMMY_PAGE, T800_CCB_DUMMY_PAGE,
	  T800_CCB_DUMMY_PAGE, T800_CCB_DUMMY_PAGE },
	{ T800_SMEM_CCB_DHL, 0, {0}, T800_CCB_DUMMY_PAGE, T800_CCB_DUMMY_PAGE,
	  T800_CCB_DUMMY_PAGE, T800_CCB_DUMMY_PAGE },
	{ T800_SMEM_CCB_DHL, 0, {0}, T800_CCB_DUMMY_PAGE, T800_CCB_DUMMY_PAGE,
	  T800_CCB_DUMMY_PAGE, T800_CCB_DUMMY_PAGE },
	{ T800_SMEM_CCB_DHL, 0, {0}, T800_CCB_DUMMY_PAGE, T800_CCB_DUMMY_PAGE,
	  T800_CCB_DUMMY_PAGE, T800_CCB_DUMMY_PAGE },
	{ T800_SMEM_CCB_DHL, 0, {0}, T800_CCB_DUMMY_PAGE, T800_CCB_DUMMY_PAGE,
	  T800_CCB_DUMMY_PAGE, T800_CCB_DUMMY_PAGE * T800_CCB_DUMMY_PAD },
	{ T800_SMEM_CCB_MD_MONITOR, 0, {0}, T800_CCB_PAGE_MD_HW, 1024,
	  T800_CCB_PAGE_MD_HW * 32, 1024 * 16 },
	{ T800_SMEM_CCB_META, 0, {0}, 65 * 1024, 63 * 1024,
	  65 * 1024 * 8, 63 * 1024 * 8 },
};

static long t800_ccb_ioctl(struct t800_file *tf, struct t800_mdev *md,
			   unsigned int cmd, unsigned long arg)
{
	struct t800_ccci *c = t800_ccci_g;
	struct t800_region *r;
	u32 id = 0;

	if (!c)
		return -ENODEV;
	if (md->kind == T800_MDEV_CCB_USER) {
		static const u32 ids[] = {
			T800_SMEM_CCB_DHL, T800_SMEM_CCB_MD_MONITOR,
			T800_SMEM_CCB_META,
		};

		if (md->index < 0 || md->index >= (int)ARRAY_SIZE(ids))
			return -ENODEV;
		id = ids[md->index];
	} else if (md->kind == T800_MDEV_CCB_CTRL) {
		id = T800_SMEM_RAW_CCB_CTRL;
	} else {
		return -ENOIOCTLCMD;
	}
	r = t800_ccci_smem_region(c, id);
	if (!r)
		return -ENODEV;

	switch (cmd) {
	case T800_IOC_CCB_CTRL_BASE:
		if (put_user((u32)r->ap_phy, (u32 __user *)arg))
			return -EFAULT;
		return 0;
	case T800_IOC_CCB_CTRL_LEN:
		if (put_user(r->size, (u32 __user *)arg))
			return -EFAULT;
		return 0;
	case T800_IOC_SMEM_BASE:
		if (put_user((u32)r->ap_phy, (u32 __user *)arg))
			return -EFAULT;
		return 0;
	case T800_IOC_SMEM_LEN:
		if (put_user(r->size, (u32 __user *)arg))
			return -EFAULT;
		return 0;
	case T800_IOC_SMEM_SET_STATE: {
		u32 v;

		if (copy_from_user(&v, (void __user *)arg, sizeof(v)))
			return -EFAULT;
		tf->smem_state = v;
		return 0;
	}
	case T800_IOC_SMEM_GET_STATE:
		if (put_user(tf->smem_state, (u32 __user *)arg))
			return -EFAULT;
		return 0;
	case T800_IOC_SMEM_TX_NOTIFY:
	case T800_IOC_SMEM_RX_POLL:
		return 0;
	case T800_IOC_GET_CCB_CONFIG_LENGTH:
		if (put_user((u32)ARRAY_SIZE(t800_ccb_configs),
			     (u32 __user *)arg))
			return -EFAULT;
		return 0;
	case T800_IOC_GET_CCB_CONFIG: {
		struct t800_ccb_config cfg;

		if (copy_from_user(&cfg, (void __user *)arg, sizeof(cfg)))
			return -EFAULT;
		if (cfg.user_id >= ARRAY_SIZE(t800_ccb_configs))
			return -EINVAL;
		cfg = t800_ccb_configs[cfg.user_id];
		cfg.user_id -= T800_SMEM_CCB_DHL;
		if (copy_to_user((void __user *)arg, &cfg, sizeof(cfg)))
			return -EFAULT;
		return 0;
	}
	case T800_IOC_CCB_CTRL_INFO: {
		struct t800_ccb_ctrl_info info;
		u32 want;
		int i;

		if (copy_from_user(&info, (void __user *)arg, sizeof(info)))
			return -EFAULT;
		want = info.user_id + T800_SMEM_CCB_DHL;
		if (want > T800_SMEM_CCB_META)
			return -EINVAL;
		info.ctrl_offset = 0;
		for (i = 0; i < (int)ARRAY_SIZE(t800_ccb_configs); i++) {
			if (t800_ccb_configs[i].user_id == want) {
				info.ctrl_offset = i;
				break;
			}
		}
		if (info.ctrl_offset == 0 && want != T800_SMEM_CCB_DHL)
			return -EINVAL;
		info.ctrl_addr = (u32)r->ap_phy;
		info.ctrl_length = r->size;
		if (copy_to_user((void __user *)arg, &info, sizeof(info)))
			return -EFAULT;
		return 0;
	}
	case T800_IOC_CCB_CTRL_OFFSET: {
		u32 want;
		int i;

		if (md->kind != T800_MDEV_CCB_USER)
			return -EINVAL;
		want = id;
		for (i = 0; i < (int)ARRAY_SIZE(t800_ccb_configs); i++) {
			if (t800_ccb_configs[i].user_id == want) {
				if (put_user((u32)i, (u32 __user *)arg))
					return -EFAULT;
				return 0;
			}
		}
		return -EINVAL;
	}
	case T800_IOC_GET_CCB_DEBUG_VAL: {
		struct t800_ccb_debug dbg = { };

		if (copy_to_user((void __user *)arg, &dbg, sizeof(dbg)))
			return -EFAULT;
		return 0;
	}
	default:
		return -ENOIOCTLCMD;
	}
}

/* ------------------------------------------------------------------ */
/* File operations.                                                   */
/* ------------------------------------------------------------------ */

static int t800_mdev_open(struct inode *inode, struct file *file)
{
	struct t800_mdev *md = container_of(file->private_data,
					    struct t800_mdev, misc);
	struct t800_ccci *c = t800_ccci_g;
	struct t800_file *tf;

	if (!c)
		return -ENODEV;
	tf = kzalloc(sizeof(*tf), GFP_KERNEL);
	if (!tf)
		return -ENOMEM;
	tf->md = md;
	if (md->kind == T800_MDEV_MDSTA) {
		tf->sta = sta_open(md);
		if (IS_ERR(tf->sta)) {
			kfree(tf);
			return PTR_ERR(tf->sta);
		}
	}
	file->private_data = tf;
	nonseekable_open(inode, file);
	return 0;
}

static int t800_mdev_release(struct inode *inode, struct file *file)
{
	struct t800_file *tf = file->private_data;

	if (!tf)
		return 0;
	if (tf->md && tf->md->kind == T800_MDEV_MDSTA)
		sta_release(tf->sta);
	if (tf->md && tf->md->kind == T800_MDEV_AUD && tf->aud_speech_on) {
		struct t800_ccci *c = t800_ccci_g;
		u8 off[sizeof(struct t800_ccci_header)] = { };
		struct t800_ccci_header *h = (void *)off;

		/* The holder may be killed before it can send SPH_MSG_SPEECH_OFF
		 * (0x2f21); close the modem speech session when the speech-on
		 * file goes away.
		 */
		h->data[0] = cpu_to_le32(T800_CCCI_MAGIC_NUM);
		h->data[1] = cpu_to_le32(0x2f210000u);
		h->channel = cpu_to_le16(T800_CH_PCM_TX);
		if (c)
			t800_ccci_send_raw(c, T800_Q_CCMNI_TX, off, sizeof(off));
	}
	kfree(tf);
	return 0;
}

static ssize_t t800_mdev_read(struct file *file, char __user *buf,
			      size_t count, loff_t *ppos)
{
	struct t800_file *tf = file->private_data;
	struct t800_mdev *md = tf->md;
	struct t800_ccci *c = t800_ccci_g;

	if (!c)
		return -ENODEV;
	if (md->kind == T800_MDEV_FS) {
		ssize_t n = port_read(&c->fs_port, buf, count,
				      file->f_flags & O_NONBLOCK);

		dev_dbg_ratelimited(c->dev, "ccci_fs read count=%zu ret=%zd\n",
				    count, n);
		return n;
	}
	if (md->kind == T800_MDEV_MONITOR)
		return port_read(&t800_mon_port, buf, count,
				 file->f_flags & O_NONBLOCK);
	if (md->kind == T800_MDEV_AUD)
		return port_read(&c->aud_port, buf, count,
				 file->f_flags & O_NONBLOCK);
	if (md->kind == T800_MDEV_MDSTA)
		return sta_read(tf->sta, file, buf, count, ppos);
	return -EINVAL;
}

static ssize_t t800_mdev_write(struct file *file, const char __user *buf,
			       size_t count, loff_t *ppos)
{
	struct t800_file *tf = file->private_data;
	struct t800_mdev *md = tf->md;
	struct t800_ccci *c = t800_ccci_g;
	struct t800_ccci_header *h;
	u8 *kbuf;
	size_t max_len = T800_CCCI_MTU + 20;
	int ret;

	if (!c)
		return -ENODEV;
	if (md->kind == T800_MDEV_MONITOR)
		return -EACCES;
	if (md->kind == T800_MDEV_AUD) {
		size_t max_len = T800_CCCI_MTU + sizeof(*h);

		if (!count || count < sizeof(*h) || count > max_len) {
			dev_warn(c->dev, "ccci_aud write reject count=%zu\n",
				 count);
			return -EINVAL;
		}
		kbuf = kmalloc(count, GFP_KERNEL);
		if (!kbuf)
			return -ENOMEM;
		if (copy_from_user(kbuf, buf, count)) {
			kfree(kbuf);
			return -EFAULT;
		}
		h = (struct t800_ccci_header *)kbuf;
		if (count == sizeof(*h))
			h->data[0] = cpu_to_le32(T800_CCCI_MAGIC_NUM);
		else
			h->data[1] = cpu_to_le32((u32)count);
		h->channel = cpu_to_le16(T800_CH_PCM_TX);
		ret = t800_ccci_send_raw(c, T800_Q_CCMNI_TX, kbuf, count);
		if (!ret) {
			u16 msg_id = count == sizeof(*h) ?
				le16_to_cpu(*(__le16 *)(kbuf + 6)) :
				le16_to_cpu(*(__le16 *)(kbuf + 14));

			if (msg_id == 0x2f20)
				tf->aud_speech_on = true;
			else if (msg_id == 0x2f21)
				tf->aud_speech_on = false;
		}
		dev_dbg_ratelimited(c->dev,
				    "ccci_aud write count=%zu ret=%d\n",
				    count, ret);
		kfree(kbuf);
		return ret ? ret : (ssize_t)count;
	}
	if (md->kind != T800_MDEV_FS)
		return -EINVAL;
	dev_dbg_ratelimited(c->dev, "ccci_fs write enter count=%zu\n", count);
	if (!count || count < sizeof(*h) || count > max_len) {
		dev_warn(c->dev, "ccci_fs write reject count=%zu max=%zu\n",
			 count, max_len);
		return -EINVAL;
	}
	kbuf = kmalloc(count, GFP_KERNEL);
	if (!kbuf)
		return -ENOMEM;
	if (copy_from_user(kbuf, buf, count)) {
		kfree(kbuf);
		return -EFAULT;
	}
	h = (struct t800_ccci_header *)kbuf;
	if (count == sizeof(*h))
		h->data[0] = cpu_to_le32(T800_CCCI_MAGIC_NUM);
	else
		h->data[1] = cpu_to_le32((u32)count);
	h->channel = cpu_to_le16(T800_CH_FS_TX);
	{
		u32 op = 0, np = 0, arg0 = 0;

		if (count >= 24) {
			op = le32_to_cpu(*(__le32 *)(kbuf + 16));
			np = le32_to_cpu(*(__le32 *)(kbuf + 20));
		}
		if (count >= 32)
			arg0 = le32_to_cpu(*(__le32 *)(kbuf + 28));
		ret = t800_ccci_send_raw(c, T800_Q_FSD, kbuf, count);
		dev_dbg_ratelimited(c->dev,
			"ccci_fs write count=%zu op=0x%x np=%u arg0=0x%x ret=%d\n",
			count, op, np, arg0, ret);
	}
	kfree(kbuf);
	return ret ? ret : (ssize_t)count;
}

static atomic_t t800_rst_lock_users = ATOMIC_INIT(0);

static long t800_mdev_ioctl(struct file *file, unsigned int cmd,
			    unsigned long arg)
{
	struct t800_file *tf = file->private_data;
	struct t800_mdev *md = tf->md;
	struct t800_ccci *c = t800_ccci_g;

	if (!c)
		return -ENODEV;
	dev_dbg(c->dev, "ioctl %s cmd=0x%08x arg=0x%lx comm=%s\n",
		md->misc.name, cmd, arg, current->comm);
	switch (cmd) {
	case T800_IOC_HOLD_RST_LOCK:
		if (md->kind == T800_MDEV_MDSTA)
			atomic_inc(&t800_rst_lock_users);
		return 0;
	case T800_IOC_FREE_RST_LOCK:
		if (md->kind == T800_MDEV_MDSTA &&
		    atomic_read(&t800_rst_lock_users) > 0)
			atomic_dec(&t800_rst_lock_users);
		return 0;
	case T800_IOC_GET_HOLD_RST_CNT:
		if (put_user((u32)atomic_read(&t800_rst_lock_users),
			     (u32 __user *)arg))
			return -EFAULT;
		return 0;
	case T800_IOC_SHOW_LOCK_USER:
		return 0;
	default: {
		long r = t800_ccb_ioctl(tf, md, cmd, arg);

		if (r != -ENOIOCTLCMD)
			return r;
		return t800_ccci_fsm_ioctl(c, cmd, arg);
	}
	}
}

static __poll_t t800_mdev_poll(struct file *file, poll_table *wait)
{
	struct t800_file *tf = file->private_data;
	struct t800_mdev *md = tf->md;
	struct t800_ccci *c = t800_ccci_g;
	__poll_t mask = 0;

	if (!c)
		return 0;
	if (md->kind == T800_MDEV_FS || md->kind == T800_MDEV_MONITOR ||
	    md->kind == T800_MDEV_AUD) {
		struct t800_port *p = md->kind == T800_MDEV_FS ?
			&c->fs_port : (md->kind == T800_MDEV_MONITOR ?
			&t800_mon_port : &c->aud_port);
		unsigned long flags;

		poll_wait(file, &p->wq, wait);
		spin_lock_irqsave(&p->lock, flags);
		if (p->cur || !list_empty(&p->rxq_list))
			mask |= EPOLLIN | EPOLLRDNORM;
		spin_unlock_irqrestore(&p->lock, flags);
	} else if (md->kind == T800_MDEV_MDSTA) {
		struct t800_sta_file *f = tf->sta;

		poll_wait(file, &f->wq, wait);
		if (!list_empty(&f->events))
			mask |= EPOLLIN | EPOLLRDNORM;
	}
	return mask;
}

static int t800_mdev_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct t800_file *tf = file->private_data;
	struct t800_mdev *md = tf->md;
	struct t800_ccci *c = t800_ccci_g;
	struct t800_region *r;
	unsigned long len, pfn;
	u32 id;

	if (!c)
		return -ENODEV;
	if (md->kind == T800_MDEV_CCB_CTRL) {
		id = T800_SMEM_RAW_CCB_CTRL;
	} else if (md->kind == T800_MDEV_CCB_USER) {
		static const u32 ids[] = {
			T800_SMEM_CCB_DHL, T800_SMEM_CCB_MD_MONITOR,
			T800_SMEM_CCB_META,
		};

		if (md->index < 0 || md->index >= (int)ARRAY_SIZE(ids))
			return -ENODEV;
		id = ids[md->index];
	} else {
		return -ENODEV;
	}
	r = t800_ccci_smem_region(c, id);
	if (!r || !r->ap_phy || !r->size)
		return -ENODEV;
	len = vma->vm_end - vma->vm_start;
	if (len > r->size)
		return -EINVAL;
	pfn = (r->ap_phy >> PAGE_SHIFT) + vma->vm_pgoff;
	if ((pfn << PAGE_SHIFT) + len > r->ap_phy + r->size)
		return -EINVAL;
	vm_flags_set(vma, VM_IO | VM_DONTEXPAND | VM_DONTDUMP);
	vma->vm_page_prot = pgprot_noncached(vma->vm_page_prot);
	if (remap_pfn_range(vma, vma->vm_start, pfn, len,
			    vma->vm_page_prot))
		return -EAGAIN;
	return 0;
}

static const struct file_operations t800_mdev_fops = {
	.owner = THIS_MODULE,
	.open = t800_mdev_open,
	.release = t800_mdev_release,
	.read = t800_mdev_read,
	.write = t800_mdev_write,
	.unlocked_ioctl = t800_mdev_ioctl,
	.compat_ioctl = t800_mdev_ioctl,
	.poll = t800_mdev_poll,
	.mmap = t800_mdev_mmap,
	.llseek = noop_llseek,
};

int t800_ccci_uapi_init(struct t800_ccci *c)
{
	int i, ret;

	t800_ccci_g = c;
	t800_ccci_port_init(c, &c->fs_port, "ccci_fs", T800_CH_FS_RX,
			    T800_CH_FS_TX, T800_Q_FSD, T800_Q_FSD, true);
	t800_ccci_port_init(c, &c->aud_port, "ccci_aud", T800_CH_PCM_RX,
			    T800_CH_PCM_TX, T800_Q_CCMNI_TX, T800_Q_CCMNI_TX,
			    true);
	t800_ccci_port_init(c, &t800_mon_port, "ccci_monitor", 0, 0, 0, 0,
			    true);
	c->ports_inited = true;
	for (i = 0; i < T800_MDEV_COUNT; i++) {
		struct t800_mdev *md = &t800_mdevs[i];

		md->misc.minor = MISC_DYNAMIC_MINOR;
		md->misc.fops = &t800_mdev_fops;
		md->misc.mode = (md->kind == T800_MDEV_AUD) ? 0666 : 0660;
		ret = misc_register(&md->misc);
		if (ret) {
			dev_err(c->dev, "misc_register(%s) failed %d\n",
				md->misc.name, ret);
			while (--i >= 0)
				misc_deregister(&t800_mdevs[i].misc);
			t800_ccci_port_exit(&c->fs_port);
			t800_ccci_port_exit(&c->aud_port);
			c->ports_inited = false;
			t800_ccci_g = NULL;
			return ret;
		}
	}
	t800_mdevs_registered = true;
	dev_info(c->dev, "registered %zu ccci char devices\n",
		 T800_MDEV_COUNT);
	return 0;
}

void t800_ccci_uapi_exit(struct t800_ccci *c)
{
	int i;

	if (t800_mdevs_registered) {
		for (i = T800_MDEV_COUNT - 1; i >= 0; i--)
			misc_deregister(&t800_mdevs[i].misc);
		t800_mdevs_registered = false;
	}
	if (c) {
		t800_ccci_port_exit(&c->fs_port);
		t800_ccci_port_exit(&c->aud_port);
		c->ports_inited = false;
	}
	t800_ccci_g = NULL;
}
