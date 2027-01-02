// SPDX-License-Identifier: GPL-2.0
/*
 * t800_venc - MediaTek MT6771 VENC resource driver for the Fplus T800.
 *
 * The stock MT6771 H.264 encoder HAL (libvcodecdrv.so +
 * libvcodec_utility.so) programs the VENC block itself through a userspace
 * mapping of the 0x17020000 register window.  This driver provides only the
 * pieces that have to live in the kernel:
 *
 *   - /dev/Vcodec with the MTK ioctl ABI used by libvcodec_utility,
 *   - VENC power domain (MT8183_POWER_DOMAIN_VENC, index 11) and the
 *     vencsys gate clock, plus the SMI LARB4 via the IOMMU device links,
 *   - the VENC interrupt (SPI 247) and the WAITISR wait queue,
 *   - DMA/IOMMU backed buffers whose IOVA is handed to the HAL,
 *   - the 0x17020000 register mmap.
 *
 * The ioctl structures below are the 32-bit bionic layouts produced by the
 * stock vendor libraries.  The HAL is 32-bit, so the compat path is the
 * primary one.
 */

#include <linux/atomic.h>
#include <linux/clk.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/ioctl.h>
#include <linux/interrupt.h>
#include <linux/kernel.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#define VENC_REG_BASE		0x17020000UL
#define VENC_REG_SIZE		0x1000UL
#define VENC_IRQ_STATUS		0x05c
#define VENC_IRQ_ACK		0x060
#define VENC_IRQ_ALL		0xbf
#define VENC_MAX_BUFFER_SIZE	SZ_32M
#define VENC_MAX_TOTAL_BYTES	SZ_64M

/* MTK /dev/Vcodec ioctl numbers, see vendor videocodec_kernel_driver.h */
#define VCODEC_IOC_MAGIC	0x4d
#define VCODEC_WAITISR		_IOW(VCODEC_IOC_MAGIC, 0x0b, unsigned int)
#define VCODEC_LOCKHW		_IOW(VCODEC_IOC_MAGIC, 0x0d, unsigned int)
#define VCODEC_INC_ENC_EMI_USER	_IOW(VCODEC_IOC_MAGIC, 0x15, unsigned int)
#define VCODEC_DEC_ENC_EMI_USER	_IOW(VCODEC_IOC_MAGIC, 0x16, unsigned int)
#define VCODEC_INC_DEC_EMI_USER	_IOW(VCODEC_IOC_MAGIC, 0x17, unsigned int)
#define VCODEC_DEC_DEC_EMI_USER	_IOW(VCODEC_IOC_MAGIC, 0x18, unsigned int)
#define VCODEC_INITHWLOCK	_IOW(VCODEC_IOC_MAGIC, 0x20, unsigned int)
#define VCODEC_DEINITHWLOCK	_IOW(VCODEC_IOC_MAGIC, 0x21, unsigned int)
#define VCODEC_ALLOC_NON_CACHE_BUFFER \
				_IOW(VCODEC_IOC_MAGIC, 0x22, unsigned int)
#define VCODEC_FREE_NON_CACHE_BUFFER \
				_IOW(VCODEC_IOC_MAGIC, 0x23, unsigned int)
#define VCODEC_SET_THREAD_ID	_IOW(VCODEC_IOC_MAGIC, 0x24, unsigned int)
#define VCODEC_INC_PWR_USER	_IOW(VCODEC_IOC_MAGIC, 0x27, unsigned int)
#define VCODEC_DEC_PWR_USER	_IOW(VCODEC_IOC_MAGIC, 0x28, unsigned int)
#define VCODEC_GET_CPU_LOADING_INFO \
				_IOW(VCODEC_IOC_MAGIC, 0x29, unsigned int)
#define VCODEC_GET_CORE_LOADING	_IOW(VCODEC_IOC_MAGIC, 0x30, unsigned int)
#define VCODEC_GET_CORE_NUMBER	_IOW(VCODEC_IOC_MAGIC, 0x31, unsigned int)
#define VCODEC_SET_CPU_OPP_LIMIT \
				_IOW(VCODEC_IOC_MAGIC, 0x32, unsigned int)
#define VCODEC_UNLOCKHW		_IOW(VCODEC_IOC_MAGIC, 0x33, unsigned int)
#define VCODEC_MB		_IOW(VCODEC_IOC_MAGIC, 0x34, unsigned int)
#define VCODEC_SET_LOG_COUNT	_IOW(VCODEC_IOC_MAGIC, 0x35, unsigned int)
#define VCODEC_SET_FRAME_INFO	_IOW(VCODEC_IOC_MAGIC, 0x37, unsigned int)

/*
 * 32-bit userspace structures.  The bionic ARM ABI aligns the 64-bit unions
 * in VAL_MEMORY_T to 8 bytes, which gives the layout below (0x60 bytes).
 */
struct t800_val_hw_lock32 {
	u32 pvHandle;
	u32 u4HandleSize;
	u32 pvLock;
	u32 u4TimeoutMs;
	u32 pvReserved;
	u32 u4ReservedSize;
	u32 eDriverType;
	u8 bSecureInst;
	u8 pad[3];
};

struct t800_val_isr32 {
	u32 pvHandle;
	u32 u4HandleSize;
	u32 eDriverType;
	u32 pvIsrFunction;
	u32 pvReserved;
	u32 u4ReservedSize;
	u32 u4TimeoutMs;
	u32 u4IrqStatusNum;
	u32 u4IrqStatus[16];
};

struct t800_val_power32 {
	u32 pvHandle;
	u32 u4HandleSize;
	u32 eDriverType;
	u8 fgEnable;
	u8 pad[3];
	u32 pvReserved;
	u32 u4ReservedSize;
};

struct t800_val_memory32 {
	u32 u4MemSign;
	u32 eMemType;
	u64 u4MemSize;
	u64 pvMemVa;
	u64 pvMemPa;
	u32 eAlignment;
	u32 pad0;
	u64 pvAlignMemVa;
	u64 pvAlignMemPa;
	u32 eMemCodec;
	u32 i4IonShareFd;
	u64 pIonBufhandle;
	u64 pvReserved;
	u64 u4ReservedSize;
	u32 i4IonDevFd;
	u32 pad1;
};

struct t800_val_thread_id32 {
	u32 u4tid1;
	u32 u4tid2;
	u32 u4ThreadNum;
	u32 u4ThreadID[16];
};

struct t800_val_cpu_loading32 {
	u64 cpu_idle_time;
	u64 thread_cpu_time;
	u64 sched_clock;
	u32 inst_count;
	u32 pad;
};

struct t800_val_cpu_opp_limit32 {
	s32 limited_freq;
	s32 limited_cpu;
	s32 enable;
};

struct t800_val_frame_info32 {
	u32 handle;
	u32 driver_type;
	u32 input_size;
	u32 frame_width;
	u32 frame_height;
	u32 frame_type;
	u32 is_compressed;
};

struct t800_venc_buf {
	struct list_head node;
	void *cpu;
	dma_addr_t dma;
	size_t size;
	atomic_t map_count;
};

struct t800_venc_file {
	struct t800_venc *v;
	struct list_head bufs;
	struct mutex bufs_lock;
	size_t total_bytes;
};

struct t800_venc {
	struct device *dev;
	void __iomem *base;
	phys_addr_t base_phys;
	resource_size_t base_size;
	struct clk *clk;
	int irq;
	struct miscdevice misc;

	struct mutex session_lock;
	int open_count;
	pid_t owner_tgid;

	spinlock_t irq_lock;
	wait_queue_head_t wq;
	bool irq_pending;
	u32 irq_status;

	atomic_t enc_emi_users;
	atomic_t dec_emi_users;
	atomic_t pwr_users;
};

static void t800_venc_buf_vma_open(struct vm_area_struct *vma)
{
	struct t800_venc_buf *buf = vma->vm_private_data;

	atomic_inc(&buf->map_count);
}

static void t800_venc_buf_vma_close(struct vm_area_struct *vma)
{
	struct t800_venc_buf *buf = vma->vm_private_data;

	atomic_dec(&buf->map_count);
}

static const struct vm_operations_struct t800_venc_buf_vm_ops = {
	.open = t800_venc_buf_vma_open,
	.close = t800_venc_buf_vma_close,
};

static void t800_venc_buf_free_mem(struct t800_venc *v,
				   struct t800_venc_buf *buf)
{
	dma_free_attrs(v->dev, buf->size, buf->cpu, buf->dma, 0);
	kfree(buf);
}

static int t800_venc_alloc_buf(struct t800_venc_file *fctx, u64 size64,
			       u64 *iova)
{
	struct t800_venc *v = fctx->v;
	struct t800_venc_buf *buf;
	size_t size;

	if (!size64 || size64 > VENC_MAX_BUFFER_SIZE)
		return -EINVAL;

	size = PAGE_ALIGN((size_t)size64);
	mutex_lock(&fctx->bufs_lock);
	if (fctx->total_bytes + size > VENC_MAX_TOTAL_BYTES) {
		mutex_unlock(&fctx->bufs_lock);
		return -ENOSPC;
	}
	fctx->total_bytes += size;
	mutex_unlock(&fctx->bufs_lock);

	buf = kzalloc(sizeof(*buf), GFP_KERNEL);
	if (!buf) {
		mutex_lock(&fctx->bufs_lock);
		fctx->total_bytes -= size;
		mutex_unlock(&fctx->bufs_lock);
		return -ENOMEM;
	}

	buf->cpu = dma_alloc_attrs(v->dev, size, &buf->dma, GFP_KERNEL, 0);
	if (!buf->cpu) {
		kfree(buf);
		mutex_lock(&fctx->bufs_lock);
		fctx->total_bytes -= size;
		mutex_unlock(&fctx->bufs_lock);
		return -ENOMEM;
	}
	buf->size = size;
	atomic_set(&buf->map_count, 0);

	mutex_lock(&fctx->bufs_lock);
	list_add_tail(&buf->node, &fctx->bufs);
	mutex_unlock(&fctx->bufs_lock);

	*iova = buf->dma;
	return 0;
}

static int t800_venc_free_buf(struct t800_venc_file *fctx, u64 iova)
{
	struct t800_venc *v = fctx->v;
	struct t800_venc_buf *buf, *found = NULL;

	mutex_lock(&fctx->bufs_lock);
	list_for_each_entry(buf, &fctx->bufs, node) {
		if (buf->dma == (dma_addr_t)iova) {
			found = buf;
			if (atomic_read(&buf->map_count) > 0) {
				mutex_unlock(&fctx->bufs_lock);
				return -EBUSY;
			}
			list_del(&buf->node);
			fctx->total_bytes -= buf->size;
			break;
		}
	}
	mutex_unlock(&fctx->bufs_lock);

	if (!found)
		return -ENOENT;

	t800_venc_buf_free_mem(v, found);
	return 0;
}

static void t800_venc_free_all_bufs(struct t800_venc_file *fctx)
{
	struct t800_venc *v = fctx->v;
	struct t800_venc_buf *buf, *tmp;

	mutex_lock(&fctx->bufs_lock);
	list_for_each_entry_safe(buf, tmp, &fctx->bufs, node) {
		list_del(&buf->node);
		fctx->total_bytes -= buf->size;
		mutex_unlock(&fctx->bufs_lock);
		if (atomic_read(&buf->map_count) > 0)
			dev_warn(v->dev, "freeing mapped VENC buffer %pad\n",
				 &buf->dma);
		else
			t800_venc_buf_free_mem(v, buf);
		mutex_lock(&fctx->bufs_lock);
	}
	mutex_unlock(&fctx->bufs_lock);
}

static irqreturn_t t800_venc_irq(int irq, void *data)
{
	struct t800_venc *v = data;
	unsigned long flags;
	u32 status;

	status = readl(v->base + VENC_IRQ_STATUS);
	if (!status)
		return IRQ_NONE;

	writel(status, v->base + VENC_IRQ_ACK);

	spin_lock_irqsave(&v->irq_lock, flags);
	v->irq_status = status;
	v->irq_pending = true;
	spin_unlock_irqrestore(&v->irq_lock, flags);

	wake_up_interruptible(&v->wq);
	return IRQ_HANDLED;
}

static int t800_venc_runtime_resume(struct device *dev)
{
	struct t800_venc *v = dev_get_drvdata(dev);
	int ret;

	ret = clk_prepare_enable(v->clk);
	if (ret) {
		dev_err(dev, "failed to enable venc clock: %d\n", ret);
		return ret;
	}

	/* Clear any stale VENC interrupt state before enabling the IRQ. */
	writel(VENC_IRQ_ALL, v->base + VENC_IRQ_ACK);
	enable_irq(v->irq);
	return 0;
}

static int t800_venc_runtime_suspend(struct device *dev)
{
	struct t800_venc *v = dev_get_drvdata(dev);
	unsigned long flags;

	disable_irq(v->irq);
	spin_lock_irqsave(&v->irq_lock, flags);
	v->irq_pending = false;
	spin_unlock_irqrestore(&v->irq_lock, flags);
	clk_disable_unprepare(v->clk);
	return 0;
}

static const struct dev_pm_ops t800_venc_pm_ops = {
	SET_RUNTIME_PM_OPS(t800_venc_runtime_suspend,
			   t800_venc_runtime_resume, NULL)
	SET_SYSTEM_SLEEP_PM_OPS(pm_runtime_force_suspend,
				pm_runtime_force_resume)
};

static int t800_venc_open(struct inode *inode, struct file *file)
{
	struct t800_venc *v = container_of(file->private_data,
					    struct t800_venc, misc);
	struct t800_venc_file *fctx;
	int ret;

	fctx = kzalloc(sizeof(*fctx), GFP_KERNEL);
	if (!fctx)
		return -ENOMEM;
	fctx->v = v;
	INIT_LIST_HEAD(&fctx->bufs);
	mutex_init(&fctx->bufs_lock);

	mutex_lock(&v->session_lock);
	if (v->open_count && v->owner_tgid != current->tgid) {
		mutex_unlock(&v->session_lock);
		kfree(fctx);
		return -EBUSY;
	}
	if (!v->open_count)
		v->owner_tgid = current->tgid;
	v->open_count++;
	mutex_unlock(&v->session_lock);

	ret = pm_runtime_resume_and_get(v->dev);
	if (ret) {
		mutex_lock(&v->session_lock);
		if (--v->open_count == 0)
			v->owner_tgid = 0;
		mutex_unlock(&v->session_lock);
		kfree(fctx);
		return ret;
	}

	spin_lock_irq(&v->irq_lock);
	v->irq_pending = false;
	spin_unlock_irq(&v->irq_lock);

	file->private_data = fctx;
	return 0;
}

static int t800_venc_release(struct inode *inode, struct file *file)
{
	struct t800_venc_file *fctx = file->private_data;
	struct t800_venc *v = fctx->v;

	t800_venc_free_all_bufs(fctx);
	pm_runtime_put(v->dev);

	mutex_lock(&v->session_lock);
	if (v->open_count > 0)
		v->open_count--;
	if (!v->open_count)
		v->owner_tgid = 0;
	mutex_unlock(&v->session_lock);

	kfree(fctx);
	return 0;
}

static int t800_venc_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct t800_venc_file *fctx = file->private_data;
	struct t800_venc *v = fctx->v;
	unsigned long len = vma->vm_end - vma->vm_start;
	unsigned long off = vma->vm_pgoff << PAGE_SHIFT;
	struct t800_venc_buf *buf;
	unsigned long saved_pgoff;
	int ret = -EINVAL;

	if (!len)
		return -EINVAL;

	if (off == v->base_phys && len <= v->base_size) {
		vma->vm_page_prot = pgprot_noncached(vma->vm_page_prot);
		if (remap_pfn_range(vma, vma->vm_start,
				    v->base_phys >> PAGE_SHIFT, len,
				    vma->vm_page_prot))
			return -EAGAIN;
		return 0;
	}

	mutex_lock(&fctx->bufs_lock);
	list_for_each_entry(buf, &fctx->bufs, node) {
		if (buf->dma != (dma_addr_t)off)
			continue;
		if (len > buf->size)
			break;
		/*
		 * dma_mmap_attrs() treats vm_pgoff as an offset inside the
		 * buffer; the HAL passes the buffer IOVA as the mmap offset.
		 */
		saved_pgoff = vma->vm_pgoff;
		vma->vm_pgoff = 0;
		ret = dma_mmap_attrs(v->dev, vma, buf->cpu, buf->dma,
				     buf->size, 0);
		vma->vm_pgoff = saved_pgoff;
		if (!ret) {
			vma->vm_private_data = buf;
			vma->vm_ops = &t800_venc_buf_vm_ops;
			atomic_inc(&buf->map_count);
		}
		break;
	}
	mutex_unlock(&fctx->bufs_lock);

	return ret;
}

static long t800_venc_ioctl(struct file *file, unsigned int cmd,
			    unsigned long arg)
{
	struct t800_venc_file *fctx = file->private_data;
	struct t800_venc *v = fctx->v;
	void __user *uarg = (void __user *)arg;
	long ret = 0;

	switch (cmd) {
	case VCODEC_LOCKHW:
	case VCODEC_UNLOCKHW:
	case VCODEC_INITHWLOCK:
	case VCODEC_DEINITHWLOCK:
	case VCODEC_MB:
		return 0;

	case VCODEC_INC_PWR_USER:
	case VCODEC_DEC_PWR_USER: {
		struct t800_val_power32 p;

		if (copy_from_user(&p, uarg, sizeof(p)))
			return -EFAULT;
		if (cmd == VCODEC_INC_PWR_USER)
			atomic_inc(&v->pwr_users);
		else
			atomic_dec_if_positive(&v->pwr_users);
		return 0;
	}

	case VCODEC_INC_ENC_EMI_USER:
	case VCODEC_DEC_ENC_EMI_USER:
	case VCODEC_INC_DEC_EMI_USER:
	case VCODEC_DEC_DEC_EMI_USER: {
		atomic_t *cnt;
		int val;

		if (cmd == VCODEC_INC_ENC_EMI_USER ||
		    cmd == VCODEC_DEC_ENC_EMI_USER)
			cnt = &v->enc_emi_users;
		else
			cnt = &v->dec_emi_users;

		if (cmd == VCODEC_INC_ENC_EMI_USER ||
		    cmd == VCODEC_INC_DEC_EMI_USER)
			val = atomic_inc_return(cnt);
		else
			val = atomic_dec_if_positive(cnt);

		if (put_user(val, (int __user *)uarg))
			return -EFAULT;
		return 0;
	}

	case VCODEC_ALLOC_NON_CACHE_BUFFER: {
		struct t800_val_memory32 mem;
		u64 iova;

		if (copy_from_user(&mem, uarg, sizeof(mem)))
			return -EFAULT;
		ret = t800_venc_alloc_buf(fctx, mem.u4MemSize, &iova);
		if (ret)
			return ret;
		mem.pvMemPa = iova;
		mem.pvMemVa = 0;
		mem.pvAlignMemVa = 0;
		mem.pvAlignMemPa = 0;
		mem.i4IonDevFd = 0;
		if (copy_to_user(uarg, &mem, sizeof(mem))) {
			t800_venc_free_buf(fctx, iova);
			return -EFAULT;
		}
		return 0;
	}

	case VCODEC_FREE_NON_CACHE_BUFFER: {
		struct t800_val_memory32 mem;

		if (copy_from_user(&mem, uarg, sizeof(mem)))
			return -EFAULT;
		return t800_venc_free_buf(fctx, mem.pvMemPa);
	}

	case VCODEC_WAITISR: {
		struct t800_val_isr32 isr;
		unsigned long flags, timeout;
		u32 status;
		long left;

		if (copy_from_user(&isr, uarg, sizeof(isr)))
			return -EFAULT;

		timeout = isr.u4TimeoutMs ? isr.u4TimeoutMs : 1000;
		if (timeout > 5000)
			timeout = 5000;

		left = wait_event_interruptible_timeout(v->wq,
					READ_ONCE(v->irq_pending),
					msecs_to_jiffies(timeout));
		if (left <= 0) {
			spin_lock_irqsave(&v->irq_lock, flags);
			v->irq_pending = false;
			v->irq_status = 0;
			spin_unlock_irqrestore(&v->irq_lock, flags);
			return left == 0 ? -2 : -ERESTARTSYS;
		}

		spin_lock_irqsave(&v->irq_lock, flags);
		v->irq_pending = false;
		status = v->irq_status;
		spin_unlock_irqrestore(&v->irq_lock, flags);

		if (isr.u4IrqStatusNum) {
			if (isr.u4IrqStatusNum > ARRAY_SIZE(isr.u4IrqStatus))
				isr.u4IrqStatusNum =
					ARRAY_SIZE(isr.u4IrqStatus);
			isr.u4IrqStatus[0] = status;
			if (copy_to_user(uarg, &isr, sizeof(isr)))
				return -EFAULT;
		}
		return 0;
	}

	case VCODEC_SET_THREAD_ID: {
		struct t800_val_thread_id32 tid;

		if (copy_from_user(&tid, uarg, sizeof(tid)))
			return -EFAULT;
		if (copy_to_user(uarg, &tid, sizeof(tid)))
			return -EFAULT;
		return 0;
	}

	case VCODEC_SET_FRAME_INFO: {
		struct t800_val_frame_info32 fi;

		if (copy_from_user(&fi, uarg, sizeof(fi)))
			return -EFAULT;
		return 0;
	}

	case VCODEC_SET_LOG_COUNT: {
		char val;

		if (get_user(val, (char __user *)uarg))
			return -EFAULT;
		return 0;
	}

	case VCODEC_GET_CPU_LOADING_INFO: {
		struct t800_val_cpu_loading32 info = {};

		if (copy_to_user(uarg, &info, sizeof(info)))
			return -EFAULT;
		return 0;
	}

	case VCODEC_GET_CORE_NUMBER: {
		int n = num_possible_cpus();

		if (put_user(n, (int __user *)uarg))
			return -EFAULT;
		return 0;
	}

	case VCODEC_GET_CORE_LOADING:
	case VCODEC_SET_CPU_OPP_LIMIT:
		return 0;

	default:
		return -ENOTTY;
	}
}

static const struct file_operations t800_venc_fops = {
	.owner		= THIS_MODULE,
	.open		= t800_venc_open,
	.release	= t800_venc_release,
	.unlocked_ioctl	= t800_venc_ioctl,
	.compat_ioctl	= t800_venc_ioctl,
	.mmap		= t800_venc_mmap,
	.llseek		= noop_llseek,
};

static int t800_venc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct t800_venc *v;
	struct resource *res;
	int ret;

	BUILD_BUG_ON(sizeof(struct t800_val_hw_lock32) != 0x20);
	BUILD_BUG_ON(sizeof(struct t800_val_isr32) != 0x60);
	BUILD_BUG_ON(sizeof(struct t800_val_memory32) != 0x60);
	BUILD_BUG_ON(sizeof(struct t800_val_frame_info32) != 0x1c);

	v = devm_kzalloc(dev, sizeof(*v), GFP_KERNEL);
	if (!v)
		return -ENOMEM;
	v->dev = dev;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res)
		return -ENODEV;
	v->base_phys = res->start;
	v->base_size = resource_size(res);
	v->base = devm_ioremap_resource(dev, res);
	if (IS_ERR(v->base))
		return PTR_ERR(v->base);

	v->clk = devm_clk_get(dev, "venc_sel");
	if (IS_ERR(v->clk)) {
		dev_err(dev, "failed to get venc clock: %ld\n",
			PTR_ERR(v->clk));
		return PTR_ERR(v->clk);
	}

	v->irq = platform_get_irq(pdev, 0);
	if (v->irq < 0)
		return v->irq;

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret) {
		dev_err(dev, "failed to set 32-bit DMA mask: %d\n", ret);
		return ret;
	}

	mutex_init(&v->session_lock);
	v->open_count = 0;
	v->owner_tgid = 0;
	spin_lock_init(&v->irq_lock);
	init_waitqueue_head(&v->wq);
	atomic_set(&v->enc_emi_users, 0);
	atomic_set(&v->dec_emi_users, 0);
	atomic_set(&v->pwr_users, 0);
	platform_set_drvdata(pdev, v);

	v->misc.minor = MISC_DYNAMIC_MINOR;
	v->misc.name = "Vcodec";
	v->misc.fops = &t800_venc_fops;
	v->misc.mode = 0660;
	v->misc.parent = dev;

	/* Keep the IRQ masked while the VENC block is runtime suspended. */
	ret = devm_request_irq(dev, v->irq, t800_venc_irq, IRQF_NO_AUTOEN,
			       dev_name(dev), v);
	if (ret) {
		dev_err(dev, "failed to request irq %d: %d\n", v->irq, ret);
		return ret;
	}

	pm_runtime_enable(dev);

	ret = misc_register(&v->misc);
	if (ret) {
		dev_err(dev, "failed to register /dev/Vcodec: %d\n", ret);
		pm_runtime_disable(dev);
		return ret;
	}

	dev_info(dev, "registered /dev/Vcodec (irq %d)\n", v->irq);
	return 0;
}

static void t800_venc_remove(struct platform_device *pdev)
{
	struct t800_venc *v = platform_get_drvdata(pdev);

	pm_runtime_disable(&pdev->dev);
	if (!pm_runtime_status_suspended(&pdev->dev)) {
		disable_irq(v->irq);
		clk_disable_unprepare(v->clk);
	}
	misc_deregister(&v->misc);
}

static const struct of_device_id t800_venc_of_match[] = {
	{ .compatible = "fplus,t800-venc" },
	{ }
};
MODULE_DEVICE_TABLE(of, t800_venc_of_match);

static struct platform_driver t800_venc_driver = {
	.probe = t800_venc_probe,
	.remove = t800_venc_remove,
	.driver = {
		.name = "t800-venc",
		.of_match_table = t800_venc_of_match,
		.pm = &t800_venc_pm_ops,
		.suppress_bind_attrs = true,
	},
};
module_platform_driver(t800_venc_driver);

MODULE_DESCRIPTION("Fplus T800 MT6771 VENC resource driver");
MODULE_LICENSE("GPL");
