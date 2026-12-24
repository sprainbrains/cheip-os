// SPDX-License-Identifier: GPL-2.0-only
/*
 * MT6771 modem power/clock bring-up for the T800 CCCI port.
 *
 * Sequences follow vendor mt6771/md_sys1_platform.c and the MD1 MTCMOS
 * enable path from clk-mt6771-pg.c.  vmodem is already marked always-on
 * by the mainline mt6358 regulator driver, so no PMIC register poking is
 * needed here.
 */
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/device.h>

#include "t800_ccci.h"

#define T800_TOPCLKGEN_BASE	0x10000000
#define T800_INFRACFG_BASE	0x10001000
#define T800_SPM_BASE		0x10006000
#define T800_APMIXED_BASE	0x1000c000
#define T800_MD_PLL_BASE	0x20140000
#define T800_MD_CLKSW_BASE	0x20150000
#define T800_MD_RGU_BASE	0x200f0100
#define T800_MD_BOOT_SLAVE_EN	0x20000024

#define INFRA_CG_CLR1		0x008c
#define INFRA_CG_CLR2		0x00a8
#define INFRA_CG_CLR3		0x00c4
#define INFRA_AO_MD_SRCCLKENA	0x0f0c
#define INFRA_AP2MD_DUMMY_REG	0x0370
#define INFRA_MD2PERI_PROT_SET	0x02a8
#define INFRA_MD2PERI_PROT_CLR	0x02ac
#define INFRA_MD2PERI_PROT_RDY	0x0258
#define INFRA_PERI2MD_PROT_SET	0x02a0
#define INFRA_PERI2MD_PROT_RDY	0x0228
#define INFRA_MD2PERI_PROT_BIT	6
#define INFRA_PERI2MD_PROT_BIT	7
#define INFRA_AP2MD_DUMMY_BIT	0

#define INFRA_TOPAXI_PROTECTEN_SET	0x02a0
#define INFRA_TOPAXI_PROTECTEN_CLR	0x02a4
#define INFRA_TOPAXI_PROTECTEN_1_CLR	0x02ac

#define SPM_MD_SRAM_ISO_CON	0x0394
#define SPM_MD_EXTRA_PWR_CON	0x0398
#define SPM_MD1_PWR_CON		0x0320
#define SPM_PWR_STATUS		0x0180
#define SPM_PWR_STATUS_2ND	0x0184
#define SPM_PWR_RST_B		BIT(0)
#define SPM_PWR_ISO		BIT(1)
#define SPM_PWR_ON		BIT(2)
#define SPM_PWR_ON_2ND		BIT(3)
#define SPM_PWR_CLK_DIS		BIT(4)
#define SPM_MD1_SRAM_PDN	BIT(8)

#define MD1_PROT_STEP1_0	BIT(7)
#define MD1_PROT_STEP2_0	(BIT(3) | BIT(4))
#define MD1_PROT_STEP2_1	BIT(6)

#define WDT_MD_MODE_KEY		0x55000030

static int t800_wait_reg(struct t800_ccci *c, void __iomem *addr, u32 mask,
			 u32 want, int tries, bool set)
{
	int i;

	for (i = 0; i < tries; i++) {
		u32 v = readl_relaxed(addr) & mask;

		if (set ? (v == want) : (v == 0))
			return 0;
		usleep_range(100, 200);
	}
	dev_warn(c->dev, "power: wait 0x%px mask 0x%x want 0x%x timeout, now 0x%08x\n",
		 addr, mask, want, readl_relaxed(addr));
	return -ETIMEDOUT;
}

int t800_ccci_power_init(struct t800_ccci *c)
{
	c->topckgen = devm_ioremap(c->dev, T800_TOPCLKGEN_BASE, 0x1000);
	c->infracfg = devm_ioremap(c->dev, T800_INFRACFG_BASE, 0x1000);
	c->spm = devm_ioremap(c->dev, T800_SPM_BASE, 0x1000);
	c->apmixed = devm_ioremap(c->dev, T800_APMIXED_BASE, 0x1000);
	c->md_pll = devm_ioremap(c->dev, T800_MD_PLL_BASE, 0x1000);
	c->md_clksw = devm_ioremap(c->dev, T800_MD_CLKSW_BASE, 0x1000);
	c->md_rgu = devm_ioremap(c->dev, T800_MD_RGU_BASE, 0x300);
	c->md_boot_slave = devm_ioremap(c->dev, T800_MD_BOOT_SLAVE_EN, 4);
	c->cldma_ao = devm_ioremap(c->dev, 0x10014000, 0x1000);
	c->md1_cfg = devm_ioremap(c->dev, 0x1020e000, 0x1000);
	if (!c->topckgen || !c->infracfg || !c->spm || !c->apmixed ||
	    !c->md_pll || !c->md_clksw || !c->md_rgu || !c->md_boot_slave ||
	    !c->cldma_ao || !c->md1_cfg) {
		dev_err(c->dev, "power: register mapping failed\n");
		return -ENOMEM;
	}
	return 0;
}

void t800_ccci_power_exit(struct t800_ccci *c)
{
	/* devm_ioremap mappings are released by the driver core. */
}

static void t800_enable_md_clocks(struct t800_ccci *c)
{
	u32 v;

	/*
	 * Un-gate the infra CCIF/CLDMA clocks (MT6771 INFRA_AO gate layout)
	 * plus the DVFSRC clock (INFRA1 bit 7).  The mainline MT8183 clock
	 * driver also binds to the T800 INFRA_AO and clk_disable_unused
	 * gates infra_dvfsrc at boot; the MT6771 vendor clock driver keeps
	 * it enabled (its INFRA_CG1 PDN mask excludes bit 7).  Without it
	 * the modem wedges the AP right after HS1 when it makes its first
	 * DVFSRC/bandwidth request.
	 */
	writel_relaxed(BIT(7) | BIT(12) | BIT(13) | BIT(23) | BIT(26),
		       c->infracfg + INFRA_CG_CLR1);
	writel_relaxed(BIT(3), c->infracfg + INFRA_CG_CLR2);
	writel_relaxed(BIT(16) | BIT(17) | BIT(18) | BIT(19),
		       c->infracfg + INFRA_CG_CLR3);
	readl_relaxed(c->infracfg + INFRA_CG_CLR1);

	/* MD1 clock mux: clear gate bits in TOPCKGEN CLK_MODE. */
	v = readl_relaxed(c->topckgen);
	v &= ~(BIT(8) | BIT(9));
	writel_relaxed(v, c->topckgen);
}

void t800_ccci_cldma_prepare(struct t800_ccci *c)
{
	u32 v;

	t800_enable_md_clocks(c);

	/* Reset CLDMA AO/PD domains (vendor md_cldma_hw_reset). */
	v = readl_relaxed(c->infracfg + 0x140);
	writel_relaxed(v | BIT(6), c->infracfg + 0x140);
	v = readl_relaxed(c->infracfg + 0x144);
	writel_relaxed(v | BIT(6), c->infracfg + 0x144);
	v = readl_relaxed(c->infracfg + 0x150);
	writel_relaxed(v | BIT(2), c->infracfg + 0x150);
	v = readl_relaxed(c->infracfg + 0x154);
	writel_relaxed(v | BIT(2), c->infracfg + 0x154);
	v = readl_relaxed(c->infracfg + 0xc00);
	writel_relaxed(v | BIT(1), c->infracfg + 0xc00);

	/* Minimal CLDMA reset config (vendor cldma_reset gen6293). */
	writel_relaxed(3584, c->cldma_ao + 0x418);
	v = readl_relaxed(c->cldma_ao + 0x400);
	writel_relaxed(v | 0x1, c->cldma_ao + 0x400);
	dev_info(c->dev, "cldma: reset done SO_CFG=0x%08x MTU=%u\n",
		 readl_relaxed(c->cldma_ao + 0x400),
		 readl_relaxed(c->cldma_ao + 0x418));
}

static int t800_md1_mtcmos_on(struct t800_ccci *c)
{
	u32 v;

	/* Match spm_mtcmos_ctrl_md1(STA_POWER_ON) from clk-mt6771-pg.c. */
	v = readl_relaxed(c->spm + SPM_MD1_PWR_CON);
	v &= ~SPM_PWR_RST_B;
	writel_relaxed(v, c->spm + SPM_MD1_PWR_CON);

	v = readl_relaxed(c->spm + SPM_MD1_PWR_CON);
	v |= SPM_PWR_ON;
	writel_relaxed(v, c->spm + SPM_MD1_PWR_CON);

	v = readl_relaxed(c->spm + SPM_MD1_PWR_CON);
	v |= SPM_PWR_ON_2ND;
	writel_relaxed(v, c->spm + SPM_MD1_PWR_CON);

	if (t800_wait_reg(c, c->spm + SPM_PWR_STATUS, BIT(0), BIT(0), 500, true))
		return -ETIMEDOUT;
	if (t800_wait_reg(c, c->spm + SPM_PWR_STATUS_2ND, BIT(0), BIT(0), 500, true))
		return -ETIMEDOUT;

	v = readl_relaxed(c->spm + SPM_MD1_PWR_CON);
	v &= ~SPM_MD1_SRAM_PDN;
	writel_relaxed(v, c->spm + SPM_MD1_PWR_CON);

	v = readl_relaxed(c->spm + SPM_MD_SRAM_ISO_CON);
	v |= BIT(0);
	writel_relaxed(v, c->spm + SPM_MD_SRAM_ISO_CON);

	v = readl_relaxed(c->spm + SPM_MD1_PWR_CON);
	v &= ~SPM_PWR_ISO;
	writel_relaxed(v, c->spm + SPM_MD1_PWR_CON);

	v = readl_relaxed(c->spm + SPM_MD1_PWR_CON);
	v &= ~SPM_PWR_CLK_DIS;
	writel_relaxed(v, c->spm + SPM_MD1_PWR_CON);

	v = readl_relaxed(c->spm + SPM_MD1_PWR_CON);
	v |= SPM_PWR_RST_B;
	writel_relaxed(v, c->spm + SPM_MD1_PWR_CON);

	v = readl_relaxed(c->spm + SPM_MD_EXTRA_PWR_CON);
	v &= ~BIT(0);
	writel_relaxed(v, c->spm + SPM_MD_EXTRA_PWR_CON);

	writel_relaxed(MD1_PROT_STEP2_0,
		       c->infracfg + INFRA_TOPAXI_PROTECTEN_CLR);
	writel_relaxed(MD1_PROT_STEP2_1,
		       c->infracfg + INFRA_TOPAXI_PROTECTEN_1_CLR);
	writel_relaxed(MD1_PROT_STEP1_0,
		       c->infracfg + INFRA_TOPAXI_PROTECTEN_CLR);
	dev_info(c->dev, "power: MD1 PWR_CON=0x%08x PWR_STATUS=0x%08x/0x%08x\n",
		 readl_relaxed(c->spm + SPM_MD1_PWR_CON),
		 readl_relaxed(c->spm + SPM_PWR_STATUS),
		 readl_relaxed(c->spm + SPM_PWR_STATUS_2ND));
	return 0;
}

static void t800_pre_access_md_reg(struct t800_ccci *c)
{
	u32 v;

	v = readl_relaxed(c->infracfg + INFRA_AP2MD_DUMMY_REG);
	v &= ~BIT(INFRA_AP2MD_DUMMY_BIT);
	writel_relaxed(v, c->infracfg + INFRA_AP2MD_DUMMY_REG);

	writel_relaxed(BIT(INFRA_MD2PERI_PROT_BIT),
		       c->infracfg + INFRA_MD2PERI_PROT_SET);
	t800_wait_reg(c, c->infracfg + INFRA_MD2PERI_PROT_RDY,
		      BIT(INFRA_MD2PERI_PROT_BIT),
		      BIT(INFRA_MD2PERI_PROT_BIT), 200, true);
}

static void t800_post_access_md_reg(struct t800_ccci *c)
{
	u32 v;

	writel_relaxed(BIT(INFRA_PERI2MD_PROT_BIT),
		       c->infracfg + INFRA_PERI2MD_PROT_SET);
	t800_wait_reg(c, c->infracfg + INFRA_PERI2MD_PROT_RDY,
		      BIT(INFRA_PERI2MD_PROT_BIT),
		      BIT(INFRA_PERI2MD_PROT_BIT), 200, true);

	writel_relaxed(BIT(INFRA_MD2PERI_PROT_BIT),
		       c->infracfg + INFRA_MD2PERI_PROT_CLR);
	t800_wait_reg(c, c->infracfg + INFRA_MD2PERI_PROT_RDY,
		      BIT(INFRA_MD2PERI_PROT_BIT),
		      BIT(INFRA_MD2PERI_PROT_BIT), 200, false);

	v = readl_relaxed(c->infracfg + INFRA_AP2MD_DUMMY_REG);
	v |= BIT(INFRA_AP2MD_DUMMY_BIT);
	writel_relaxed(v, c->infracfg + INFRA_AP2MD_DUMMY_REG);
}

static void t800_md1_pll_init(struct t800_ccci *c)
{
	u32 v;
	int i;

	/* Wait for LK/ROM to release the PLL (bounded). */
	for (i = 0; i < 100; i++) {
		v = readl_relaxed(c->md_pll);
		if (v)
			break;
		msleep(20);
	}
	if (!v)
		dev_warn(c->dev, "power: MD PLL version stays 0\n");

	v = readl_relaxed(c->apmixed);
	writel_relaxed(v | 0x2, c->apmixed);
	udelay(100);

	writel_relaxed(0x02020E93, c->md_pll + 0x04);
	writel_relaxed(0x801713B1, c->md_pll + 0x60);
	writel_relaxed(0x80171400, c->md_pll + 0x58);
	writel_relaxed(0x80229E00, c->md_pll + 0x50);
	writel_relaxed(0x80204E00, c->md_pll + 0x48);
	writel_relaxed(0x80213C00, c->md_pll + 0x40);

	for (i = 0; i < 100; i++) {
		if (!((readl_relaxed(c->md_pll + 0xC00) >> 14) & 1))
			break;
		msleep(1);
	}

	v = readl_relaxed(c->md_pll + 0x64);
	writel_relaxed(v & ~0x80, c->md_pll + 0x64);

	writel_relaxed(0x04C43100, c->md_pll + 0x104);
	writel_relaxed(0x00100010, c->md_pll + 0x10);
	for (i = 0; i < 200; i++) {
		v = readl_relaxed(c->md_pll + 0x10);
		if (v == 0x00100010)
			break;
		if ((i % 5) == 0)
			writel_relaxed(0x00100010, c->md_pll + 0x10);
		msleep(20);
	}
	if (v != 0x00100010)
		dev_warn(c->dev, "power: MD PLL 0x10 = 0x%08x\n", v);

	for (i = 0; i < 100; i++) {
		if ((readl_relaxed(c->md_clksw + 0x84) & 0x8000) == 0x8000)
			break;
		msleep(5);
	}

	writel_relaxed(readl_relaxed(c->md_clksw + 0x24) | 0x3,
		       c->md_clksw + 0x24);
	writel_relaxed(readl_relaxed(c->md_clksw + 0x24) | 0x58103FC,
		       c->md_clksw + 0x24);
	writel_relaxed(readl_relaxed(c->md_clksw + 0x28) | 0x10,
		       c->md_clksw + 0x28);
	writel_relaxed(0x1, c->md_clksw + 0x20);

	writel_relaxed(0xFFFF, c->md_pll + 0x314);
	writel_relaxed(0xFFFF, c->md_pll + 0x318);
	writel_relaxed(0x62930000, c->md_pll + 0xF00);
	dev_info(c->dev, "power: MD1 PLL init done (ver 0x%08x)\n",
		 readl_relaxed(c->md_pll));
}

int t800_ccci_power_on(struct t800_ccci *c)
{
	u32 v;
	int ret;

	if (!c->topckgen || !c->spm)
		return -ENODEV;

	dev_info(c->dev, "power: powering on MD1\n");
	t800_enable_md_clocks(c);

	v = readl_relaxed(c->infracfg + INFRA_AO_MD_SRCCLKENA);
	v &= ~0xffu;
	v |= 0x21u;
	writel_relaxed(v, c->infracfg + INFRA_AO_MD_SRCCLKENA);

	ret = t800_md1_mtcmos_on(c);
	if (ret) {
		dev_err(c->dev, "power: MD1 MTCMOS on failed %d\n", ret);
		return ret;
	}

	t800_pre_access_md_reg(c);
	t800_md1_pll_init(c);

	/* Disable MD WDT before releasing the boot vector. */
	writel_relaxed(WDT_MD_MODE_KEY, c->md_rgu);
	dev_info(c->dev, "power: MD1 WDT disabled (RGU 0x%08x)\n",
		 readl_relaxed(c->md_rgu));
	return 0;
}

int t800_ccci_let_md_go(struct t800_ccci *c)
{
	dev_info(c->dev, "power: releasing MD1 boot vector\n");
	writel_relaxed(1, c->md_boot_slave);
	dev_info(c->dev, "power: MD boot slave = 0x%08x\n",
		 readl_relaxed(c->md_boot_slave));
	t800_post_access_md_reg(c);
	return 0;
}

void t800_ccci_power_off(struct t800_ccci *c)
{
	u32 v;

	if (c->md_boot_slave)
		writel_relaxed(0, c->md_boot_slave);
	if (!c->spm || !c->infracfg)
		return;

	/* Re-enter MD1 bus protection before MTCMOS power down. */
	writel_relaxed(MD1_PROT_STEP1_0,
		       c->infracfg + INFRA_TOPAXI_PROTECTEN_SET);
	writel_relaxed(MD1_PROT_STEP2_0,
		       c->infracfg + INFRA_TOPAXI_PROTECTEN_SET);
	writel_relaxed(MD1_PROT_STEP2_1,
		       c->infracfg + 0x02a8);

	v = readl_relaxed(c->spm + SPM_MD_EXTRA_PWR_CON);
	writel_relaxed(v | BIT(0), c->spm + SPM_MD_EXTRA_PWR_CON);

	v = readl_relaxed(c->spm + SPM_MD1_PWR_CON);
	v |= SPM_PWR_CLK_DIS | SPM_PWR_ISO | SPM_MD1_SRAM_PDN;
	v &= ~(SPM_PWR_ON | SPM_PWR_ON_2ND);
	writel_relaxed(v, c->spm + SPM_MD1_PWR_CON);

	v = readl_relaxed(c->spm + SPM_MD_SRAM_ISO_CON);
	writel_relaxed(v & ~BIT(0), c->spm + SPM_MD_SRAM_ISO_CON);

	if (t800_wait_reg(c, c->spm + SPM_PWR_STATUS, BIT(0), BIT(0),
			  500, false))
		dev_warn(c->dev, "power: MD1 power down status timeout\n");
	if (t800_wait_reg(c, c->spm + SPM_PWR_STATUS_2ND, BIT(0), BIT(0),
			  500, false))
		dev_warn(c->dev, "power: MD1 power down 2nd timeout\n");

	v = readl_relaxed(c->infracfg + INFRA_AO_MD_SRCCLKENA);
	writel_relaxed(v & ~0xffu, c->infracfg + INFRA_AO_MD_SRCCLKENA);
	if (c->topckgen) {
		v = readl_relaxed(c->topckgen);
		writel_relaxed(v | BIT(8) | BIT(9), c->topckgen);
	}
}
