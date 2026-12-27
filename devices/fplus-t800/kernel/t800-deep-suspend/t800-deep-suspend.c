// SPDX-License-Identifier: GPL-2.0
/*
 * Minimal MediaTek MT6771 SPM/SSPM glue for deep suspend on the T800.
 *
 * The mainline PSCI suspend path reaches the ATF deep state, but the MT6771
 * firmware expects the vendor SPM/SSPM handshake around CPU_SUSPEND:
 *   - VCOREFS boot state and SPM wake-source setup
 *   - SSPM mailbox IPC: suspend prepare/suspend/resume/post-resume
 *   - MCDI pause/unpause on SSPM mailbox 3
 *   - GIC distributor masking with SPM IRQ0 left enabled
 *   - PSCI CPU_SUSPEND with the vendor suspend state (0x1010005)
 *   - CPU hotplug power-off SMCs (POWER_DOWN_CORE/CLUSTER) for resume
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/io.h>
#include <linux/delay.h>
#include <linux/string.h>
#include <linux/pm.h>
#include <linux/suspend.h>
#include <linux/syscore_ops.h>
#include <linux/sched/clock.h>
#include <linux/arm-smccc.h>
#include <linux/timekeeping.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/irqdomain.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/cpuhotplug.h>
#include <linux/cpu.h>
#include <dt-bindings/interrupt-controller/irq.h>

#define SMC_SPM_SUSPEND_ARGS		0xC2000220UL
#define SMC_SPM_IRQ0_HANDLER		0xC2000222UL
#define SMC_SPM_PWR_CTRL_ARGS		0xC2000224UL
#define SMC_SPM_VCOREFS_ARGS		0xC2000226UL
#define SMC_SPM_ARGS			0xC200022AUL
#define SMC_SPM_GET_PWR_CTRL_ARGS	0xC200022BUL
#define SMC_SIP_POWER_DOWN_CLUSTER	0xC2000210UL
#define SMC_SIP_POWER_DOWN_CORE		0xC2000212UL

#define SPM_ARGS_PCM_WDT		8
#define SPM_FLAG_SUSPEND		0x00080098U
/*
 * Значение PCM-таймера для SMC_SPM_SUSPEND_ARGS. Вендорный spm_v3 кладёт
 * сюда timer_val = sec * 32768 для SPM PWAKE (периодическое пробуждение);
 * прежнее 0x0a8c8000 = 5400 * 32768 = 90 мин — SPM будил систему каждые
 * 5401 с (дефолт get_dynamic_period()). PCM_TIMER_MAX — то, что вендорное
 * ядро подставляет, когда таймер выключен (mtk_spm_internal.h).
 */
#define SPM_TIMER_VAL			(0xffffffffU - 30U * 32768U)
#define SPM_WAKE_SRC_CONN2AP		0x20U

#define SPM_PWR_CTRL_SUSPEND		17
#define PW_WAKE_SRC			12

#define MBOX1_BASE			0x10460000UL
#define MBOX1_CTRL			0x10461000UL
#define MBOX3_BASE			0x10480000UL
#define SPM_BASE			0x10006000UL
#define SPM_IRQ_STA			0x158
#define SPM_WAKEUP_STA			0x15C
#define SPM_WAKEUP_EXT_STA		0x160
#define SUBSYS_IDLE_STA			0x170
#define PCM_REG_DATA_INI		0x028
#define PCM_REG13_DATA			0x134
#define PCM_REG12_EXT_DATA		0x144
#define SPM_BSI_D0_SR			0x41C
#define SPM_BSI_D1_SR			0x420
#define SPM_BSI_D2_SR			0x424
#define SPM_SW_FLAG			0x600
#define SPM_SW_DEBUG			0x604
#define SPM_SW_RSV_0			0x608
/* EINT (mtk-eint): база из DT pinctrl@10005000 reg-names/eint, офсеты —
 * mtk_generic_eint_regs (mtk-eint.c), по 4 байта на порт (port 0..6) */
#define EINT_BASE			0x1000b000UL
#define EINT_STAT			0x000
#define EINT_MASK			0x080
#define EINT_MASK_SET			0x0c0
#define EINT_MASK_CLR			0x100
#define EINT_SENS			0x140
#define EINT_POL			0x300

#define GICD_BASE			0x0c000000UL
#define GICD_ISENABLER			0x100
#define GICD_ICENABLER			0x180

#define T800_CPUS_PER_CLUSTER		4
#define T800_NUM_CLUSTERS		2
#define T800_PSCI_SUSPEND_STATE		0x1010005U

#define RGU_BASE			0x10007000UL
#define RGU_WDT_MODE			0x00
#define RGU_WDT_LENGTH			0x04
#define RGU_WDT_RESTART			0x08
#define RGU_WDT_STATUS			0x0c
#define RGU_WDT_NONRST2			0x24
#define RGU_WDT_REQ_MODE		0x30
#define RGU_WDT_REQ_IRQ_EN		0x34
#define RGU_WDT_MODE_KEY		0x22000000U
#define RGU_WDT_MODE_EN			0x01U
#define RGU_WDT_MODE_EXT_POL		0x02U
#define RGU_WDT_MODE_EXTEN		0x04U
#define RGU_WDT_MODE_IRQ		0x08U
#define RGU_WDT_MODE_EXTRA_CNT		0x10U
#define RGU_WDT_MODE_DUAL		0x40U
#define RGU_WDT_LENGTH_KEY		0x08U
#define RGU_WDT_RESTART_KEY		0x1971U
#define RGU_WDT_NONRST2_BYPASS_PWR_KEY	0x2000U
#define RGU_WDT_NONRST2_SUSPEND_DIS	0x4000U
#define RGU_WDT_REQ_MODE_KEY		0x33000000U
#define RGU_WDT_REQ_MODE_SPM_SCPSYS	0x02U
#define RGU_WDT_REQ_IRQ_KEY		0x44000000U
#define RGU_WDT_REQ_IRQ_SPM_SCPSYS_EN	0x02U
#define RGU_WDT_STATUS_EINT_RST		0x04U
#define RGU_WDT_STATUS_SYSRST_RST	0x08U

struct gic_mask_save {
	u32 m[13];
};

static void __iomem *mbox1_base, *mbox1_ctrl;
static void __iomem *mbox3_base;
static void __iomem *spm_base, *gicd_base;
static void __iomem *eint_base;
static void __iomem *rgu_base;
static u32 rgu_mode_saved, rgu_length_saved, rgu_nonrst2_saved;
static bool wdt_suspended;
static int spm_virq = -1;
static unsigned int spm_hwirq;
static DEFINE_SPINLOCK(spm_lock);
static struct gic_mask_save gic_save;
static bool gic_masked;
static int cpuhp_state = -1;
static u64 t800_wall_before, t800_mono_before;

static unsigned long psci_addr;
module_param(psci_addr, ulong, 0444);
MODULE_PARM_DESC(psci_addr, "Address of psci_cpu_suspend_enter resolved from kallsyms");

static unsigned int wake_src_clr = SPM_WAKE_SRC_CONN2AP;
module_param(wake_src_clr, uint, 0444);
MODULE_PARM_DESC(wake_src_clr, "SPM wake source bits to clear (default CONN2AP 0x20)");

static int smc_call(unsigned long fn, unsigned long x1, unsigned long x2,
		    unsigned long x3)
{
	struct arm_smccc_res res = {0};

	arm_smccc_smc(fn, x1, x2, x3, 0, 0, 0, 0, &res);
	return (int)res.a0;
}

/* Send a command to SSPM IPI_ID_SPM_SUSPEND (mbox1 slot 2, irq bit 1). */
static int sspm_send_spm(unsigned int cmd, bool fill_ts)
{
	u32 data[8] = {0};
	u32 out;
	unsigned int i, bit = 1U << 1;
	int timeout = 2000000;

	data[0] = cmd;
	if (fill_ts) {
		u64 ts = sched_clock();
		u64 clk = ktime_get_mono_fast_ns();

		data[1] = lower_32_bits(ts);
		data[2] = upper_32_bits(ts);
		data[3] = lower_32_bits(clk);
		data[4] = upper_32_bits(clk);
	}

	if (!mbox1_base || !mbox1_ctrl)
		return -ENODEV;
	out = readl(mbox1_ctrl + 4);
	if (out & bit) {
		pr_err("t800_deep_suspend: mbox1 busy out=%08x\n", out);
		return -EBUSY;
	}
	for (i = 0; i < 8; i++)
		writel(data[i], mbox1_base + (2 + i) * 4);
	dsb(sy);
	writel(bit, mbox1_ctrl);
	dsb(sy);

	while (timeout-- > 0) {
		out = readl(mbox1_ctrl + 4);
		if (out & bit) {
			u32 ack;

			writel(bit, mbox1_ctrl + 4);
			dsb(sy);
			ack = readl(mbox1_base + 2 * 4);
			pr_debug("t800_deep_suspend: SSPM cmd=%u ack=%u\n",
				 cmd, ack);
			return (int)ack < 0 ? -EIO : 0;
		}
		udelay(1);
	}
	pr_err("t800_deep_suspend: SSPM cmd=%u timeout\n", cmd);
	return -ETIME;
}

/* Pause/unpause the SSPM MCDI task through mailbox 3 (slots 6/13). */
static int t800_mcdi_pause(bool paused)
{
	unsigned int val = paused ? 1 : 0;
	unsigned int i;

	if (!mbox3_base)
		return -ENODEV;
	writel(val, mbox3_base + 6 * 4);
	dsb(sy);
	for (i = 0; i < 2000000; i++) {
		if (readl(mbox3_base + 13 * 4) == val)
			break;
		udelay(1);
	}
	if (i >= 2000000) {
		pr_err("t800_deep_suspend: MCDI pause=%u timeout ack=%u\n",
		       val, readl(mbox3_base + 13 * 4));
		return -ETIME;
	}
	pr_debug("t800_deep_suspend: MCDI pause=%u state=%u\n", val,
		 readl(mbox3_base + 9 * 4));
	return 0;
}

static int t800_pm_notify(struct notifier_block *nb, unsigned long event,
			  void *unused)
{
	int ret;

	switch (event) {
	case PM_SUSPEND_PREPARE:
		ret = sspm_send_spm(8, false);
		pr_notice("t800_deep_suspend: suspend prepare ret=%d\n", ret);
		if (ret)
			return NOTIFY_BAD;
		break;
	case PM_POST_SUSPEND:
		ret = sspm_send_spm(9, false);
		pr_notice("t800_deep_suspend: post-resume ret=%d\n", ret);
		break;
	}
	return NOTIFY_DONE;
}

static struct notifier_block t800_pm_nb = {
	.notifier_call = t800_pm_notify,
};

static irqreturn_t t800_spm_irq0_handler(int irq, void *dev_id)
{
	unsigned long flags;
	u32 isr;

	spin_lock_irqsave(&spm_lock, flags);
	isr = readl(spm_base + SPM_IRQ_STA);
	smc_call(SMC_SPM_IRQ0_HANDLER, isr, 0, 0);
	spin_unlock_irqrestore(&spm_lock, flags);
	return IRQ_HANDLED;
}

static void t800_gic_mask_all(void)
{
	void __iomem *b = gicd_base;
	int i;

	for (i = 1; i <= 12; i++)
		gic_save.m[i] = readl(b + GICD_ISENABLER + i * 4);
	for (i = 1; i <= 12; i++)
		writel(0xFFFFFFFF, b + GICD_ICENABLER + i * 4);
	mb();
}

static void t800_gic_unmask_spm(void)
{
	if (spm_hwirq < 16)
		return;
	writel(1U << (spm_hwirq % 32),
	       gicd_base + GICD_ISENABLER + (spm_hwirq / 32) * 4);
	mb();
}

static void t800_gic_restore(void)
{
	void __iomem *b = gicd_base;
	int i;

	for (i = 1; i <= 12; i++)
		writel(gic_save.m[i], b + GICD_ISENABLER + i * 4);
	mb();
}

static void t800_wdt_mode_config(bool dual_mode_en, bool irq, bool ext_en,
				 bool ext_pol, bool wdt_en)
{
	u32 mode = readl(rgu_base + RGU_WDT_MODE);
	u32 nonrst2 = readl(rgu_base + RGU_WDT_NONRST2);

	mode |= RGU_WDT_MODE_KEY | RGU_WDT_MODE_EXTRA_CNT;
	if (wdt_en)
		mode |= RGU_WDT_MODE_EN;
	else
		mode &= ~RGU_WDT_MODE_EN;
	if (ext_pol)
		mode |= RGU_WDT_MODE_EXT_POL;
	else
		mode &= ~RGU_WDT_MODE_EXT_POL;
	if (ext_en)
		mode |= RGU_WDT_MODE_EXTEN;
	else
		mode &= ~RGU_WDT_MODE_EXTEN;
	if (irq)
		mode |= RGU_WDT_MODE_IRQ;
	else
		mode &= ~RGU_WDT_MODE_IRQ;
	if (dual_mode_en)
		mode |= RGU_WDT_MODE_DUAL;
	else
		mode &= ~RGU_WDT_MODE_DUAL;
	writel(nonrst2 | RGU_WDT_NONRST2_BYPASS_PWR_KEY,
	       rgu_base + RGU_WDT_NONRST2);
	writel(mode, rgu_base + RGU_WDT_MODE);
	wmb();
}

static void t800_wdt_restart(void)
{
	writel(RGU_WDT_RESTART_KEY, rgu_base + RGU_WDT_RESTART);
	wmb();
}

static void t800_wdt_spm_request(bool enable)
{
	u32 val = readl(rgu_base + RGU_WDT_REQ_MODE) | RGU_WDT_REQ_MODE_KEY;

	if (enable)
		val |= RGU_WDT_REQ_MODE_SPM_SCPSYS;
	else
		val &= ~RGU_WDT_REQ_MODE_SPM_SCPSYS;
	writel(val, rgu_base + RGU_WDT_REQ_MODE);

	val = readl(rgu_base + RGU_WDT_REQ_IRQ_EN) | RGU_WDT_REQ_IRQ_KEY;
	val &= ~RGU_WDT_REQ_IRQ_SPM_SCPSYS_EN;
	writel(val, rgu_base + RGU_WDT_REQ_IRQ_EN);
	wmb();
}

static int t800_wdt_suspend(void)
{
	u32 status;

	if (!rgu_base)
		return -ENODEV;
	rgu_mode_saved = readl(rgu_base + RGU_WDT_MODE);
	rgu_length_saved = readl(rgu_base + RGU_WDT_LENGTH);
	rgu_nonrst2_saved = readl(rgu_base + RGU_WDT_NONRST2);
	status = readl(rgu_base + RGU_WDT_STATUS);

	t800_wdt_spm_request(true);
	if (!(status & (RGU_WDT_STATUS_SYSRST_RST | RGU_WDT_STATUS_EINT_RST))) {
		t800_wdt_mode_config(true, true, true, false, false);
		writel(rgu_nonrst2_saved | RGU_WDT_NONRST2_BYPASS_PWR_KEY |
		       RGU_WDT_NONRST2_SUSPEND_DIS,
		       rgu_base + RGU_WDT_NONRST2);
		wmb();
	} else {
		pr_warn("t800_deep_suspend: WDT reset status=%08x\n", status);
	}
	t800_wdt_restart();
	wdt_suspended = true;
	return 0;
}

static void t800_wdt_resume(void)
{
	u32 status;

	if (!rgu_base || !wdt_suspended)
		return;
	status = readl(rgu_base + RGU_WDT_STATUS);
	if (!(status & (RGU_WDT_STATUS_SYSRST_RST | RGU_WDT_STATUS_EINT_RST))) {
		writel(rgu_length_saved | RGU_WDT_LENGTH_KEY,
		       rgu_base + RGU_WDT_LENGTH);
		writel(rgu_mode_saved | RGU_WDT_MODE_KEY,
		       rgu_base + RGU_WDT_MODE);
		writel(rgu_nonrst2_saved, rgu_base + RGU_WDT_NONRST2);
		wmb();
		t800_wdt_restart();
	} else {
		pr_warn("t800_deep_suspend: WDT reset status=%08x on resume\n",
			status);
	}
	t800_wdt_spm_request(false);
	wdt_suspended = false;
}

static int t800_syscore_suspend(void *data)
{
	int ret;

	ret = t800_mcdi_pause(true);
	if (ret)
		return ret;

	t800_wall_before = ktime_get_real_seconds();
	t800_mono_before = ktime_get_mono_fast_ns();

	ret = smc_call(SMC_SPM_ARGS, SPM_ARGS_PCM_WDT, 1, 30);
	if (ret) {
		pr_err("t800_deep_suspend: SPM_ARGS PCM_WDT on ret=%d\n", ret);
		ret = -EIO;
		goto err_unpause;
	}

	ret = t800_wdt_suspend();
	if (ret) {
		pr_err("t800_deep_suspend: WDT suspend ret=%d\n", ret);
		smc_call(SMC_SPM_ARGS, SPM_ARGS_PCM_WDT, 0, 0);
		ret = -EIO;
		goto err_unpause;
	}

	t800_gic_mask_all();
	t800_gic_unmask_spm();
	gic_masked = true;

	ret = sspm_send_spm(0, true);
	if (ret) {
		pr_err("t800_deep_suspend: SSPM SPM_SUSPEND ret=%d\n", ret);
		ret = -EIO;
		goto err_cleanup;
	}

	ret = smc_call(SMC_SPM_SUSPEND_ARGS, SPM_FLAG_SUSPEND, 0,
		       SPM_TIMER_VAL);
	if (ret) {
		pr_err("t800_deep_suspend: SUSPEND_ARGS ret=%d\n", ret);
		ret = -EIO;
		goto err_cleanup;
	}
	return 0;

err_cleanup:
	if (gic_masked) {
		t800_gic_restore();
		gic_masked = false;
	}
	t800_wdt_resume();
	smc_call(SMC_SPM_ARGS, SPM_ARGS_PCM_WDT, 0, 0);
err_unpause:
	t800_mcdi_pause(false);
	return ret;
}

static const char * const t800_r12_names[32] = {
	"PCMTIMER", "SSPM_WDT_EVENT", "KP_IRQ", "APWDT_EVENT",
	"APXGPT1_EVENT", "SYS_TIMER_EVENT", "EINT_EVENT", "C2K_WDT_IRQ",
	"CCIF0_EVENT", "LOWBATTERY_IRQ", "SSPM_SPM_IRQ", "SCP_IPC_MD2SPM",
	"SCP_WDT_EVENT", "PCM_WDT_WAKEUP", "USBX_CDSC", "USBX_POWERDWN",
	"MCSODI_SRC1", "EINT_EVENT_SECURE", "CCIF1_EVENT", "UART0_IRQ",
	"AFE_IRQ_MCU", "THERMAL_CTRL_EVENT", "SCP_CIRQ_IRQ", "MCSODI_SRC2",
	"CSYSPWRUPREQ", "MD1_WDT", "MD2AP_PEER_WAKEUP", "SEJ_EVENT",
	"SSPM_WAKEUP_SSPM", "CPU_IRQ", "SCP_WAKEUP_SCP", "BIT31",
};

/*
 * Диагностика: прочитать регистры SPM с причиной пробуждения (как
 * __spm_get_wakeup_status в вендорном spm_v3) и напечатать их в journal.
 * Вызывается в самом начале resume — до SMC/SPM_RESUME, пока регистры живы.
 */
static void t800_dump_wakeup_state(void)
{
	u32 r12, r12_ext, irq_sta, raw_sta, raw_ext;
	u32 d0, d1, d2, dbg, r13, ini, idle, swflag;
	char buf[512];
	int i, n = 0;

	if (!spm_base)
		return;

	r12 = readl(spm_base + SPM_SW_RSV_0);
	r12_ext = readl(spm_base + PCM_REG12_EXT_DATA);
	irq_sta = readl(spm_base + SPM_IRQ_STA);
	raw_sta = readl(spm_base + SPM_WAKEUP_STA);
	raw_ext = readl(spm_base + SPM_WAKEUP_EXT_STA);
	d0 = readl(spm_base + SPM_BSI_D0_SR);
	d1 = readl(spm_base + SPM_BSI_D1_SR);
	d2 = readl(spm_base + SPM_BSI_D2_SR);
	dbg = readl(spm_base + SPM_SW_DEBUG);
	r13 = readl(spm_base + PCM_REG13_DATA);
	ini = readl(spm_base + PCM_REG_DATA_INI);
	idle = readl(spm_base + SUBSYS_IDLE_STA);
	swflag = readl(spm_base + SPM_SW_FLAG);

	pr_notice("t800_deep_suspend: wake r12=0x%08x r12_ext=0x%08x irq_sta=0x%08x raw_sta=0x%08x raw_ext=0x%08x\n",
		r12, r12_ext, irq_sta, raw_sta, raw_ext);
	pr_notice("t800_deep_suspend: wake misc=0x%08x timer_out=0x%08x event=0x%08x dbg=0x%08x r13=0x%08x ini=0x%08x idle=0x%08x flag=0x%08x\n",
		d0, d1, d2, dbg, r13, ini, idle, swflag);

	buf[0] = '\0';
	for (i = 0; i < 32; i++) {
		if ((r12 & (1U << i)) && t800_r12_names[i])
			n += scnprintf(buf + n, sizeof(buf) - n, " %s",
				       t800_r12_names[i]);
	}
	if (n)
		pr_notice("t800_deep_suspend: wake bits:%s\n", buf);

	if (eint_base) {
		u32 st[7], mk[7], ms[7], mc[7], sn[7], pl[7];
		int p;

		for (p = 0; p < 7; p++) {
			st[p] = readl(eint_base + EINT_STAT + p * 4);
			mk[p] = readl(eint_base + EINT_MASK + p * 4);
			ms[p] = readl(eint_base + EINT_MASK_SET + p * 4);
			mc[p] = readl(eint_base + EINT_MASK_CLR + p * 4);
			sn[p] = readl(eint_base + EINT_SENS + p * 4);
			pl[p] = readl(eint_base + EINT_POL + p * 4);
		}
		pr_notice("t800_deep_suspend: eint stat=%08x %08x %08x %08x %08x %08x %08x\n",
			st[0], st[1], st[2], st[3], st[4], st[5], st[6]);
		pr_notice("t800_deep_suspend: eint mask=%08x %08x %08x %08x %08x %08x %08x\n",
			mk[0], mk[1], mk[2], mk[3], mk[4], mk[5], mk[6]);
		pr_notice("t800_deep_suspend: eint mask_set=%08x %08x %08x %08x %08x %08x %08x\n",
			ms[0], ms[1], ms[2], ms[3], ms[4], ms[5], ms[6]);
		pr_notice("t800_deep_suspend: eint mask_clr=%08x %08x %08x %08x %08x %08x %08x\n",
			mc[0], mc[1], mc[2], mc[3], mc[4], mc[5], mc[6]);
		pr_notice("t800_deep_suspend: eint sens=%08x %08x %08x %08x %08x %08x %08x\n",
			sn[0], sn[1], sn[2], sn[3], sn[4], sn[5], sn[6]);
		pr_notice("t800_deep_suspend: eint pol=%08x %08x %08x %08x %08x %08x %08x\n",
			pl[0], pl[1], pl[2], pl[3], pl[4], pl[5], pl[6]);
	}
}

static void t800_syscore_resume(void *data)
{
	int ret;
	u64 wall_after, mono_after;

	t800_dump_wakeup_state();

	ret = sspm_send_spm(1, true);
	if (ret)
		pr_err("t800_deep_suspend: SSPM SPM_RESUME ret=%d\n", ret);

	if (gic_masked) {
		t800_gic_restore();
		gic_masked = false;
	}

	t800_wdt_resume();

	ret = smc_call(SMC_SPM_ARGS, SPM_ARGS_PCM_WDT, 0, 0);
	if (ret)
		pr_err("t800_deep_suspend: SPM_ARGS PCM_WDT off ret=%d\n", ret);

	ret = t800_mcdi_pause(false);
	if (ret)
		pr_err("t800_deep_suspend: MCDI unpause ret=%d\n", ret);

	wall_after = ktime_get_real_seconds();
	mono_after = ktime_get_mono_fast_ns();
	pr_notice("t800_deep_suspend: resumed after %lld s (%lld ms)\n",
		(long long)(wall_after - t800_wall_before),
		(long long)(mono_after - t800_mono_before) / 1000000);
}

static const struct syscore_ops t800_syscore = {
	.suspend = t800_syscore_suspend,
	.resume = t800_syscore_resume,
};

static struct syscore t800_syscore_node = {
	.ops = &t800_syscore,
};

typedef int (*psci_cpu_suspend_enter_t)(u32 state);

static int t800_suspend_enter(suspend_state_t state)
{
	psci_cpu_suspend_enter_t fn = (void *)psci_addr;
	int ret;

	if (!fn)
		return -EINVAL;
	ret = fn(T800_PSCI_SUSPEND_STATE);
	if (ret)
		pr_err("t800_deep_suspend: CPU_SUSPEND ret=%d\n", ret);
	return ret;
}

static const struct platform_suspend_ops t800_suspend_ops = {
	.valid = suspend_valid_only_mem,
	.enter = t800_suspend_enter,
};

static int t800_setup_spm_irq(void)
{
	struct device_node *np;
	struct irq_fwspec fwspec;
	struct irq_data *d;
	int ret;

	np = of_find_compatible_node(NULL, NULL, "mediatek,mt8183-sysirq");
	if (!np)
		np = of_find_compatible_node(NULL, NULL, "mediatek,mt6577-sysirq");
	if (!np) {
		pr_err("t800_deep_suspend: sysirq node not found\n");
		return -ENODEV;
	}
	fwspec.fwnode = of_fwnode_handle(np);
	fwspec.param_count = 3;
	fwspec.param[0] = 0;
	fwspec.param[1] = 187;
	fwspec.param[2] = IRQ_TYPE_LEVEL_LOW;
	spm_virq = irq_create_fwspec_mapping(&fwspec);
	of_node_put(np);
	if (spm_virq <= 0) {
		pr_err("t800_deep_suspend: irq mapping failed virq=%d\n",
		       spm_virq);
		spm_virq = -1;
		return -ENXIO;
	}
	d = irq_get_irq_data(spm_virq);
	while (d && d->parent_data)
		d = d->parent_data;
	if (!d) {
		pr_err("t800_deep_suspend: no irq data\n");
		irq_dispose_mapping(spm_virq);
		spm_virq = -1;
		return -EINVAL;
	}
	spm_hwirq = d->hwirq;
	ret = request_irq(spm_virq, t800_spm_irq0_handler,
			  IRQF_TRIGGER_LOW | IRQF_NO_SUSPEND | IRQF_PERCPU,
			  "SPM", NULL);
	if (ret) {
		pr_err("t800_deep_suspend: request_irq %d ret=%d\n",
		       spm_virq, ret);
		irq_dispose_mapping(spm_virq);
		spm_virq = -1;
		return ret;
	}
	return 0;
}

static void t800_free_spm_irq(void)
{
	if (spm_virq > 0) {
		free_irq(spm_virq, NULL);
		irq_dispose_mapping(spm_virq);
		spm_virq = -1;
	}
}

static int t800_init_vcorefs(void)
{
	unsigned int before, after;
	int r0, r3a, r3b, r1, wr;

	r0 = smc_call(SMC_SPM_VCOREFS_ARGS, 0, 3, 0);
	r3a = smc_call(SMC_SPM_VCOREFS_ARGS, 3, 0, 36);
	r3b = smc_call(SMC_SPM_VCOREFS_ARGS, 3, 1, 48);
	r1 = smc_call(SMC_SPM_VCOREFS_ARGS, 1, 0x8400, 0);
	if (r0 || r3a || r3b || r1) {
		pr_err("t800_deep_suspend: VCOREFS init %d/%d/%d/%d\n",
		       r0, r3a, r3b, r1);
		return -EIO;
	}

	if (!wake_src_clr)
		return 0;
	before = (unsigned int)smc_call(SMC_SPM_GET_PWR_CTRL_ARGS,
					SPM_PWR_CTRL_SUSPEND, PW_WAKE_SRC, 0);
	wr = smc_call(SMC_SPM_PWR_CTRL_ARGS, SPM_PWR_CTRL_SUSPEND, PW_WAKE_SRC,
		      before & ~wake_src_clr);
	after = (unsigned int)smc_call(SMC_SPM_GET_PWR_CTRL_ARGS,
				       SPM_PWR_CTRL_SUSPEND, PW_WAKE_SRC, 0);
	if (wr) {
		pr_err("t800_deep_suspend: wake_src write ret=%d\n", wr);
		return -EIO;
	}
	pr_notice("t800_deep_suspend: wake_src %08x -> %08x\n", before, after);
	return 0;
}

static int t800_cpuhp_bp(unsigned int cpu)
{
	pr_debug("t800_deep_suspend: cpuhp bringup cpu=%u\n", cpu);
	return 0;
}

static int t800_cpuhp_dead(unsigned int cpu)
{
	int cluster = cpu / T800_CPUS_PER_CLUSTER;
	int first = cluster * T800_CPUS_PER_CLUSTER;
	int end = first + T800_CPUS_PER_CLUSTER;
	bool alone = true;
	int i, ret;

	for (i = first; i < end; i++) {
		if (i != cpu && cpu_online(i)) {
			alone = false;
			break;
		}
	}
	pr_debug("t800_deep_suspend: cpuhp dead cpu=%u cluster=%d alone=%d\n",
		 cpu, cluster, alone);
	ret = smc_call(SMC_SIP_POWER_DOWN_CORE, cpu, 0, 0);
	if (ret)
		pr_err("t800_deep_suspend: POWER_DOWN_CORE cpu=%u ret=%d\n",
		       cpu, ret);
	if (alone) {
		ret = smc_call(SMC_SIP_POWER_DOWN_CLUSTER, cluster, 0, 0);
		if (ret)
			pr_err("t800_deep_suspend: POWER_DOWN_CLUSTER cluster=%d ret=%d\n",
			       cluster, ret);
	}
	return 0;
}

static int __init t800_deep_suspend_init(void)
{
	int ret;

	if (!psci_addr) {
		pr_err("t800_deep_suspend: psci_addr is required\n");
		return -EINVAL;
	}

	mbox1_base = ioremap(MBOX1_BASE, 0x100);
	mbox1_ctrl = ioremap(MBOX1_CTRL, 8);
	mbox3_base = ioremap(MBOX3_BASE, 0x100);
	spm_base = ioremap(SPM_BASE, 0x1000);
	eint_base = ioremap(EINT_BASE, 0x1000);
	gicd_base = ioremap(GICD_BASE, 0x10000);
	rgu_base = ioremap(RGU_BASE, 0x100);
	if (!mbox1_base || !mbox1_ctrl || !mbox3_base || !spm_base ||
	    !eint_base || !gicd_base || !rgu_base) {
		pr_err("t800_deep_suspend: ioremap failed\n");
		ret = -ENOMEM;
		goto err_unmap;
	}
	pr_notice("t800_deep_suspend: WDT mode=%08x len=%08x status=%08x\n",
		readl(rgu_base + RGU_WDT_MODE),
		readl(rgu_base + RGU_WDT_LENGTH),
		readl(rgu_base + RGU_WDT_STATUS));

	ret = t800_setup_spm_irq();
	if (ret)
		goto err_unmap;

	ret = smc_call(SMC_SPM_ARGS, 0, 1, 0);
	if (ret) {
		pr_err("t800_deep_suspend: SPMFW_IDX ret=%d\n", ret);
		goto err_irq;
	}
	ret = t800_init_vcorefs();
	if (ret)
		goto err_irq;

	ret = register_pm_notifier(&t800_pm_nb);
	if (ret) {
		pr_err("t800_deep_suspend: register_pm_notifier ret=%d\n", ret);
		goto err_irq;
	}
	register_syscore(&t800_syscore_node);

	cpuhp_state = cpuhp_setup_state(CPUHP_BP_PREPARE_DYN,
					"t800-deep-suspend:bp",
					t800_cpuhp_bp, t800_cpuhp_dead);
	if (cpuhp_state < 0) {
		pr_err("t800_deep_suspend: cpuhp_setup_state ret=%d\n",
		       cpuhp_state);
		ret = cpuhp_state;
		cpuhp_state = -1;
		goto err_syscore;
	}

	suspend_set_ops(&t800_suspend_ops);
	pr_notice("t800_deep_suspend: ready\n");
	return 0;

err_syscore:
	unregister_syscore(&t800_syscore_node);
	unregister_pm_notifier(&t800_pm_nb);
err_irq:
	t800_free_spm_irq();
err_unmap:
	if (mbox1_base)
		iounmap(mbox1_base);
	if (mbox1_ctrl)
		iounmap(mbox1_ctrl);
	if (mbox3_base)
		iounmap(mbox3_base);
	if (spm_base)
		iounmap(spm_base);
	if (eint_base)
		iounmap(eint_base);
	if (gicd_base)
		iounmap(gicd_base);
	if (rgu_base)
		iounmap(rgu_base);
	return ret;
}

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("T800 minimal MT6771 SPM/SSPM deep suspend support");
module_init(t800_deep_suspend_init);
