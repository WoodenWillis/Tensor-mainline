// SPDX-License-Identifier: GPL-2.0-only
/*
 * PCIe root complex driver for Google Tensor G4 (zumapro).
 *
 * Copyright 2026 Will
 */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/iopoll.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/pci.h>
#include <linux/pcie-zumapro.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>

#include "pcie-designware.h"

#define PCIE_IRQ0			0x0000
#define   IRQ_RADM_PM_TO_ACK		BIT(29)
#define PCIE_IRQ1			0x0004
#define PCIE_IRQ2			0x0008
#define   IRQ_MSI_RISING_ASSERT		BIT(17)
#define PCIE_IRQ2_EN			0x0018
#define   IRQ_MSI_CTRL_EN_RISING_EDG	BIT(17)
#define PCIE_DEVICE_TYPE		0x0080
#define   DEVICE_TYPE_RC		0x4
#define PCIE_APP_LTSSM_ENABLE		0x0054
#define PCIE_APP_REQ_EXIT_L1		0x006c
#define XMIT_PME_TURNOFF		0x0118
#define   LTSSM_ENABLE			0x1
#define   LTSSM_DISABLE			0x0
#define PCIE_L1_EXIT_OFF		0x1078
#define PCIE_SOFT_PWR_RST		0x03a4
#define   SOFT_PWR_RESET		BIT(1)
#define PCIE_SLV_PEND_SEL_NAK		0x03d8
#define PCIE_APP_XFER_PENDING		0x0074
#define PCIE_LINKDOWN_RST_CTRL_SEL	0x03a0
#define   LINKDOWN_RST_MANUAL		BIT(1)
#define PCIE_QCH_SEL			0x03a8
#define   CLOCK_GATING_MASK		GENMASK(11, 0)
#define PCIE_APP_REQ_EXIT_L1_MODE	0x03bc
#define   APP_REQ_EXIT_L1_MODE		BIT(0)
#define   L1_REQ_NAK_CONTROL_MASTER	BIT(4)
#define PCIE_MSTR_PEND_SEL_NAK		0x0474
#define   NACK_ENABLE			0x1
#define PCIE_PMA_RST_CTRL0		0x1400
#define PCIE_PMA_RST_CTRL1		0x1404
#define PCIE_PMA_RST_CTRL2		0x1408
#define PCIE_ELBI_RDLH_LINKUP		0x02c8
#define   LTSSM_STATE_MASK		0x3f
#define   S_RCVRY_LOCK			0x0d
#define   S_L0				0x11
#define   S_L1_IDLE			0x14
#define   S_L2_IDLE			0x15

#define PCIE_SOC_CLK_MODE		0x4000
#define   SOC_CLK_MODE_SW_OSC		0x15
#define   SOC_CLK_MODE_LEVEL_MASK	0x3
#define PCIE_SOC_CTRL			0x4004
#define   SOC_CTRL_PHY_CLK_SEL_EXTPLL	(0x3 << 4)
#define   SOC_CTRL_PHY_CLK_TCXO		BIT(2)

#define PCIE_UDBG_EXTPLL		0xc700
#define   EXTPLL_INIT			BIT(0)
#define   EXTPLL_RESETB			BIT(1)
#define PCIE_UDBG_EXTPLL_LOCK		0xc734
#define   EXTPLL_LOCK_BIT		2
#define PCIE_UDBG_EXTPLL_2L_LOCK	0xc704
#define   EXTPLL_2L_LOCK_BIT		3
#define PCIE_UDBG_EXTPLL_2L_CTRL	0xc710
#define   EXTPLL_2L_INIT		BIT(1)
#define   EXTPLL_2L_L2_CLK_GATE		(0x3 << 8)
#define PCIE_UDBG_HSI2_CLK_CTRL		0xc800
#define   UDBG_HSI2_CLK_CTRL_VAL	0x421
#define   UDBG_HSI1_CLK_CTRL_MASK	(0x3 << 5)

#define PCIE_PHY_CLK_GATE		0x032c
#define PCIE_PHY_PLL_LOCK_SIG		0x0600
#define   PLL_LOCK_SIG_MASK		(0x3 << 4)
#define PCIE_PHY_LANE_STRIDE		0x1000
#define PCIE_PHY_PLL_STATE		0x0260
#define   PMA_PLL_ENGAGED		BIT(2)
#define PCIE_PHY_PLL_LOCK		0x0a80
#define PCIE_PHY_CDR_LOCK		0x15c0
#define   CDR_LOCK_BIT			4
#define PCIE_PHY_OC_DONE		0x140c
#define   OC_DONE_BIT			7

#define PCIE_COHERENCY_CONTROL_3_OFF	0x8e8
#define   AXCACHE1_ALL_PORTS		0x10101010
#define   SYSREG_SHARABLE_MASK		0x3
#define   SYSREG_SHARABLE_ENABLE	0x3

#define PCIE_PHY_CONTROL_MASK		0x1
#define PCIE_PHY_BYPASS			0x1

#define PCIE_PCS_PLL_BIAS_CTRL		0x150
#define   PCS_PLL_BIAS_ALWAYS_ON	0x300d5
#define   PCS_PLL_OFF_BIAS_ON		0x300d9
#define   PCS_PLL_OFF_BIAS_OFF		0x300de
#define PCIE_PCS_PM_POWER_STATE		0x188

#define LINK_WAIT_US			10
#define LINK_WAIT_CNT			10000

#define PCIE_LINK_RETRIES		10
#define LINK_UP_POLL_CNT		50

#define WLAN_POWER_ON_MS		10

#define EP_SAMSUNG_MODEM		4

#define MSI_FAKE_MULTI_MSG_16		(0x4 << 1)

#define MAX_L2_TIMEOUT			2000
#define PMA_PLL_OFF_TIMEOUT		100
#define ZUMAPRO_PCIE_MAX_CH		2

struct zumapro_pcie {
	struct dw_pcie		pci;
	void __iomem		*soc;
	void __iomem		*udbg;
	void __iomem		*phy;
	void __iomem		*pcs;
	struct clk_bulk_data	*clks;
	int			num_clks;
	struct regmap		*pmu;
	u32			pmu_offset;
	struct regmap		*sysreg;
	u32			sysreg_offset;
	struct gpio_desc	*perst;
	struct gpio_desc	*wlan;
	u32			perst_delay_us;
	bool			on_demand;
	bool			link_requested;
	bool			scanned;
	int			irq;
	int			max_link_speed;
	int			max_link_width;
	struct mutex		power_lock;
	struct pci_saved_state	*rp_state;
	struct pci_ops		modem_bus_ops;
	struct pci_ops		*dw_bus_ops;
	unsigned int		modem_devfn;
	u8			modem_msi_cap;
};

static struct zumapro_pcie *zumapro_pcie_ch[ZUMAPRO_PCIE_MAX_CH];

#define to_zumapro_pcie(x)	container_of((x), struct zumapro_pcie, pci)

static bool zumapro_pcie_poll_bit(void __iomem *base, u32 reg, int bit)
{
	u32 val;

	return !readl_poll_timeout(base + reg, val, val & BIT(bit),
				   LINK_WAIT_US, LINK_WAIT_US * LINK_WAIT_CNT);
}

struct zumapro_pcie_reg {
	u32 offset;
	u32 val;
};

static const struct zumapro_pcie_reg zumapro_pcie_lane_regs[] = {
	{ 0x1140, 0x04 },
	{ 0x1144, 0x04 },
	{ 0x1148, 0x04 },
	{ 0x114c, 0x02 },
	{ 0x1150, 0x00 },
	{ 0x1154, 0x00 },
	{ 0x1158, 0x00 },
	{ 0x115c, 0x00 },
	{ 0x12cc, 0x1c },
	{ 0x12dc, 0x6c },
	{ 0x130c, 0x29 },
	{ 0x13b4, 0x2f },
	{ 0x1a64, 0x05 },
	{ 0x1a68, 0x05 },
	{ 0x1a84, 0x05 },
	{ 0x1a88, 0x05 },
	{ 0x1a98, 0x00 },
	{ 0x1a9c, 0x00 },
	{ 0x1aa8, 0x07 },
	{ 0x1ab8, 0x00 },
	{ 0x1abc, 0x00 },
	{ 0x1af8, 0x90 },
	{ 0x1b34, 0x03 },
	{ 0x1bb0, 0x03 },
	{ 0x1bb4, 0x03 },
	{ 0x1bc0, 0x06 },
	{ 0x1bc4, 0x06 },
	{ 0x1be8, 0x01 },
	{ 0x1bf8, 0x04 },
	{ 0x1c98, 0x00 },
	{ 0x1ca4, 0x81 },
};

static bool zumapro_pcie_two_lane(struct zumapro_pcie *zp)
{
	return zp->pci.num_lanes == 2;
}

static void __iomem *zumapro_pcie_last_lane(struct zumapro_pcie *zp)
{
	return zp->phy + (zp->pci.num_lanes - 1) * PCIE_PHY_LANE_STRIDE;
}

static void zumapro_pcie_phy_lanes(struct zumapro_pcie *zp)
{
	const struct zumapro_pcie_reg *r;
	void __iomem *lane;
	u32 i, j;

	for (i = 0; i < zp->pci.num_lanes; i++) {
		lane = zp->phy + i * PCIE_PHY_LANE_STRIDE;
		for (j = 0; j < ARRAY_SIZE(zumapro_pcie_lane_regs); j++) {
			r = &zumapro_pcie_lane_regs[j];
			writel(r->val, lane + r->offset);
		}
	}
}

static bool zumapro_pcie_extpll_release_1l(void __iomem *udbg)
{
	u32 val;

	val = readl(udbg + PCIE_UDBG_EXTPLL) | EXTPLL_INIT;
	writel(val, udbg + PCIE_UDBG_EXTPLL);
	val = readl(udbg + PCIE_UDBG_EXTPLL) & ~EXTPLL_RESETB;
	writel(val, udbg + PCIE_UDBG_EXTPLL);

	return zumapro_pcie_poll_bit(udbg, PCIE_UDBG_EXTPLL_LOCK, EXTPLL_LOCK_BIT);
}

static bool zumapro_pcie_extpll_release_2l(void __iomem *udbg)
{
	u32 val;

	val = readl(udbg + PCIE_UDBG_EXTPLL_2L_CTRL) & ~EXTPLL_2L_INIT;
	writel(val, udbg + PCIE_UDBG_EXTPLL_2L_CTRL);
	val = readl(udbg + PCIE_UDBG_EXTPLL) & ~EXTPLL_RESETB;
	writel(val, udbg + PCIE_UDBG_EXTPLL);

	return zumapro_pcie_poll_bit(udbg, PCIE_UDBG_EXTPLL_2L_LOCK,
				     EXTPLL_2L_LOCK_BIT);
}

static void zumapro_pcie_bcm_wifi_tweaks(struct zumapro_pcie *zp)
{
	void __iomem *phy = zp->phy;
	u32 val;

	writel(0x02, phy + 0x1b20);
	writel(0x23, phy + 0x1340);
	writel(0x3c, phy + 0x002c);

	val = readl(phy + 0x1350) | 0x1;
	writel(val, phy + 0x1350);
}

static void zumapro_pcie_pcs_config(struct zumapro_pcie *zp)
{
	void __iomem *pcs = zp->pcs;

	writel(0x100b0604, pcs + 0x190);
	writel(0x000700d5, pcs + 0x154);
	writel(0x16400000, pcs + 0x100);
	writel(0x08600000, pcs + 0x104);
	writel(0x18500000, pcs + 0x114);
	writel(0x60700000, pcs + 0x124);
	writel(0x00000007, pcs + 0x174);
	writel(0x00000100, pcs + 0x178);

	if (zumapro_pcie_two_lane(zp)) {
		writel(0x00000010, pcs + 0x17c);
		return;
	}

	writel(0x00000700, pcs + 0x17c);
	writel(0x01600202, pcs + 0x110);
}

static void zumapro_pcie_phy_config(struct zumapro_pcie *zp)
{
	void __iomem *elbi = zp->pci.elbi_base;
	void __iomem *soc = zp->soc;
	void __iomem *udbg = zp->udbg;
	void __iomem *phy = zp->phy;
	void __iomem *lane = zumapro_pcie_last_lane(zp);
	struct device *dev = zp->pci.dev;
	bool two_lane = zumapro_pcie_two_lane(zp);
	bool extpll, pll, cdr, oc;
	u32 val;

	writel(0x3, phy + PCIE_PHY_CLK_GATE);

	if (two_lane)
		extpll = zumapro_pcie_extpll_release_2l(udbg);
	else
		extpll = zumapro_pcie_extpll_release_1l(udbg);

	val = readl(soc + PCIE_SOC_CTRL) & ~SOC_CTRL_PHY_CLK_TCXO;
	writel(val, soc + PCIE_SOC_CTRL);
	val = readl(soc + PCIE_SOC_CTRL) | SOC_CTRL_PHY_CLK_SEL_EXTPLL;
	writel(val, soc + PCIE_SOC_CTRL);

	writel(DEVICE_TYPE_RC, elbi + PCIE_DEVICE_TYPE);

	writel(0xf, elbi + PCIE_SOFT_PWR_RST);
	writel(0xd, elbi + PCIE_SOFT_PWR_RST);
	udelay(10);
	writel(0xf, elbi + PCIE_SOFT_PWR_RST);
	udelay(10);

	writel(0x1, elbi + PCIE_PMA_RST_CTRL1);
	writel(0x1, elbi + PCIE_PMA_RST_CTRL2);
	writel(0x1, elbi + PCIE_PMA_RST_CTRL0);
	writel(0x0, elbi + PCIE_PMA_RST_CTRL1);
	writel(0x0, elbi + PCIE_PMA_RST_CTRL2);
	writel(0x0, elbi + PCIE_PMA_RST_CTRL0);

	writel(0x1, elbi + PCIE_SLV_PEND_SEL_NAK);

	writel(0x88, phy + 0x0000);
	writel(0x66, phy + 0x001c);
	writel(0x00, phy + 0x01f4);
	if (two_lane)
		writel(0x81, phy + 0x0510);
	writel(0x59, phy + 0x0514);
	writel(0x11, phy + 0x051c);
	writel(0x0e, phy + 0x062c);
	writel(0x22, phy + 0x0644);
	writel(0x03, phy + 0x0688);
	writel(0x28, phy + 0x06d4);
	writel(0x64, phy + 0x0788);
	writel(0x64, phy + 0x078c);
	writel(0x50, phy + 0x0790);
	writel(0x50, phy + 0x0794);
	writel(0x05, phy + 0x0944);
	writel(0x05, phy + 0x0948);
	writel(0x05, phy + 0x094c);
	writel(0x05, phy + 0x0950);

	writel(0x02, phy + 0x0590);
	writel(0xb0, phy + 0x07f8);
	writel(0x08, phy + 0x0730);

	writel(0xc0, phy + 0x0344);

	writel(0x04, phy + 0x0040);
	writel(0x03, phy + 0x0204);
	writel(0x1f, phy + 0x02d4);
	writel(0x10, phy + 0x0358);

	writel(0x01, phy + 0x0018);

	writel(0x5b, phy + 0x0514);
	writel(0x0c, phy + 0x0608);
	writel(0x0f, phy + 0x060c);
	writel(0x0f, phy + 0x0610);
	writel(0x0f, phy + 0x0614);
	writel(0x0f, phy + 0x0618);
	writel(0x80, phy + 0x0510);
	writel(0x03, phy + 0x0688);
	writel(0x23, phy + 0x0644);
	writel(0x11, phy + 0x0624);

	writel(0x0f, phy + 0x0630);
	writel(0x53, phy + 0x06d0);

	zumapro_pcie_phy_lanes(zp);

	if (!two_lane)
		zumapro_pcie_bcm_wifi_tweaks(zp);

	zumapro_pcie_pcs_config(zp);

	writel(0x1, elbi + PCIE_PMA_RST_CTRL1);
	udelay(10);
	writel(0x1, elbi + PCIE_PMA_RST_CTRL2);
	writel(0x1, elbi + PCIE_PMA_RST_CTRL0);

	pll = zumapro_pcie_poll_bit(lane, PCIE_PHY_PLL_LOCK, 0);
	cdr = zumapro_pcie_poll_bit(lane, PCIE_PHY_CDR_LOCK, CDR_LOCK_BIT);
	oc = zumapro_pcie_poll_bit(lane, PCIE_PHY_OC_DONE, OC_DONE_BIT);

	dev_info(dev, "phy locks: extpll=%d pll=%d cdr=%d oc=%d\n",
		 extpll, pll, cdr, oc);

	if (two_lane) {
		val = readl(udbg + PCIE_UDBG_EXTPLL_2L_CTRL) | EXTPLL_2L_L2_CLK_GATE;
		writel(val, udbg + PCIE_UDBG_EXTPLL_2L_CTRL);
	} else {
		writel(UDBG_HSI2_CLK_CTRL_VAL, udbg + PCIE_UDBG_HSI2_CLK_CTRL);
	}

	writel(0x0, lane + PCIE_PHY_CLK_GATE);
	writel(0x1, elbi + PCIE_L1_EXIT_OFF);
}

static void zumapro_pcie_phy_ungate_2l(struct zumapro_pcie *zp)
{
	u32 val;

	val = readl(zp->udbg + PCIE_UDBG_HSI2_CLK_CTRL) & ~UDBG_HSI1_CLK_CTRL_MASK;
	writel(val, zp->udbg + PCIE_UDBG_HSI2_CLK_CTRL);

	writel(0x0, zp->phy + PCIE_PHY_CLK_GATE);
}

static void zumapro_pcie_phy_pwrdn_clear_2l(struct zumapro_pcie *zp)
{
	void __iomem *udbg = zp->udbg;
	void __iomem *phy = zp->phy;
	u32 val;

	val = readl(udbg + PCIE_UDBG_EXTPLL) & ~EXTPLL_RESETB;
	writel(val, udbg + PCIE_UDBG_EXTPLL);
	udelay(100);

	val = readl(phy + PCIE_PHY_PLL_LOCK_SIG) & ~PLL_LOCK_SIG_MASK;
	writel(val, phy + PCIE_PHY_PLL_LOCK_SIG);

	writel(0x00, phy + 0x000c);
	writel(0x55, phy + 0x0928);
	writel(0x02, phy + 0x0580);
	writel(0x00, phy + 0x0208);
	writel(0x00, phy + 0x0228);
	writel(0x00, phy + 0x1044);
	writel(0x00, phy + 0x1048);
	writel(0x00, phy + 0x104c);
	writel(0x00, phy + 0x1050);
	writel(0x00, phy + 0x185c);
	writel(0x00, phy + 0x2044);
	writel(0x00, phy + 0x2048);
	writel(0x00, phy + 0x204c);
	writel(0x00, phy + 0x2050);
	writel(0x00, phy + 0x285c);
	udelay(10);
}

static void zumapro_pcie_phy_pwrdn_clear(struct zumapro_pcie *zp)
{
	void __iomem *udbg = zp->udbg;
	void __iomem *phy = zp->phy;
	u32 val;

	val = readl(udbg + PCIE_UDBG_EXTPLL) | EXTPLL_INIT;
	writel(val, udbg + PCIE_UDBG_EXTPLL);
	udelay(100);

	writel(0x00, phy + 0x000c);
	writel(0x55, phy + 0x0928);
	writel(0x02, phy + 0x0580);
	writel(0x00, phy + 0x0208);
	writel(0x00, phy + 0x1044);
	writel(0x00, phy + 0x1048);
	writel(0x00, phy + 0x104c);
	writel(0x00, phy + 0x1050);
	writel(0x00, phy + 0x185c);
	udelay(10);
}

static u32 zumapro_pcie_irq_ack(void __iomem *elbi, u32 reg)
{
	u32 val = readl(elbi + reg);

	writel(val, elbi + reg);

	return val;
}

static void zumapro_pcie_msi_rearm(struct dw_pcie_rp *pp)
{
	struct dw_pcie *pci = to_dw_pcie_from_pp(pp);
	unsigned int ctrl, num_ctrls = pp->num_vectors / MAX_MSI_IRQS_PER_CTRL;
	unsigned long flags;

	raw_spin_lock_irqsave(&pp->lock, flags);
	for (ctrl = 0; ctrl < num_ctrls; ctrl++) {
		u32 reg = PCIE_MSI_INTR0_MASK + ctrl * MSI_REG_CTRL_BLOCK_SIZE;

		dw_pcie_writel_dbi(pci, reg, ~0);
		dw_pcie_writel_dbi(pci, reg, pp->irq_mask[ctrl]);
	}
	raw_spin_unlock_irqrestore(&pp->lock, flags);
}

static irqreturn_t zumapro_pcie_irq_handler(int irq, void *arg)
{
	struct dw_pcie_rp *pp = arg;
	void __iomem *elbi = to_dw_pcie_from_pp(pp)->elbi_base;
	u32 irq2;

	zumapro_pcie_irq_ack(elbi, PCIE_IRQ0);
	zumapro_pcie_irq_ack(elbi, PCIE_IRQ1);
	irq2 = zumapro_pcie_irq_ack(elbi, PCIE_IRQ2);

	if (irq2 & IRQ_MSI_RISING_ASSERT) {
		dw_handle_msi_irq(pp);
		zumapro_pcie_msi_rearm(pp);
	}

	return IRQ_HANDLED;
}

static void zumapro_pcie_msi_enable(struct zumapro_pcie *zp)
{
	void __iomem *elbi = zp->pci.elbi_base;
	u32 val;

	zumapro_pcie_irq_ack(elbi, PCIE_IRQ2);

	val = readl(elbi + PCIE_IRQ2_EN) | IRQ_MSI_CTRL_EN_RISING_EDG;
	writel(val, elbi + PCIE_IRQ2_EN);
}

static void zumapro_pcie_phy_power_on(struct zumapro_pcie *zp)
{
	writel(SOC_CLK_MODE_SW_OSC, zp->soc + PCIE_SOC_CLK_MODE);

	if (zumapro_pcie_two_lane(zp))
		zumapro_pcie_phy_pwrdn_clear_2l(zp);
	else
		zumapro_pcie_phy_pwrdn_clear(zp);
	zumapro_pcie_phy_config(zp);

	regmap_update_bits(zp->pmu, zp->pmu_offset, BIT(10), BIT(10));

	if (zumapro_pcie_two_lane(zp))
		zumapro_pcie_phy_ungate_2l(zp);
}

static int zumapro_pcie_host_init(struct dw_pcie_rp *pp)
{
	struct dw_pcie *pci = to_dw_pcie_from_pp(pp);
	struct zumapro_pcie *zp = to_zumapro_pcie(pci);
	int ret;

	ret = clk_bulk_prepare_enable(zp->num_clks, zp->clks);
	if (ret)
		return ret;

	regmap_update_bits(zp->pmu, zp->pmu_offset, PCIE_PHY_CONTROL_MASK,
			   PCIE_PHY_BYPASS);

	gpiod_set_value_cansleep(zp->wlan, 1);
	msleep(WLAN_POWER_ON_MS);

	zumapro_pcie_phy_power_on(zp);

	if (!zp->on_demand) {
		gpiod_set_value_cansleep(zp->perst, 1);
		usleep_range(zp->perst_delay_us, zp->perst_delay_us + 2000);
	}

	zumapro_pcie_msi_enable(zp);

	return 0;
}

static const struct dw_pcie_host_ops zumapro_pcie_host_ops = {
	.init = zumapro_pcie_host_init,
};

static int zumapro_pcie_start_link(struct dw_pcie *pci)
{
	struct zumapro_pcie *zp = to_zumapro_pcie(pci);
	void __iomem *elbi = pci->elbi_base;
	u32 val;
	int i;

	if (zp->on_demand && !zp->link_requested)
		return 0;

	val = readl(elbi + PCIE_APP_REQ_EXIT_L1_MODE);
	val |= APP_REQ_EXIT_L1_MODE | L1_REQ_NAK_CONTROL_MASTER;
	writel(val, elbi + PCIE_APP_REQ_EXIT_L1_MODE);

	writel(LINKDOWN_RST_MANUAL, elbi + PCIE_LINKDOWN_RST_CTRL_SEL);
	writel(0x1, elbi + PCIE_APP_XFER_PENDING);

	val = readl(elbi + PCIE_QCH_SEL) & ~CLOCK_GATING_MASK;
	writel(val, elbi + PCIE_QCH_SEL);

	writel(NACK_ENABLE, elbi + PCIE_MSTR_PEND_SEL_NAK);

	writel(LTSSM_ENABLE, elbi + PCIE_APP_LTSSM_ENABLE);

	for (i = 0; i < LINK_UP_POLL_CNT; i++) {
		usleep_range(1000, 1100);
		val = readl(elbi + PCIE_ELBI_RDLH_LINKUP) & LTSSM_STATE_MASK;
		if (val == S_L0)
			break;
	}

	dev_info(pci->dev, "ltssm after enable: 0x%02x pcs_pm=0x%08x\n",
		 val, readl(zp->pcs + PCIE_PCS_PM_POWER_STATE));

	if (val == S_L0 && zumapro_pcie_two_lane(zp))
		writel(PCS_PLL_BIAS_ALWAYS_ON, zp->pcs + PCIE_PCS_PLL_BIAS_CTRL);

	return 0;
}

static void zumapro_pcie_stop_link(struct dw_pcie *pci)
{
	struct zumapro_pcie *zp = to_zumapro_pcie(pci);

	writel(0x0, zp->pci.elbi_base + PCIE_APP_LTSSM_ENABLE);
}

static bool zumapro_pcie_link_up(struct dw_pcie *pci)
{
	struct zumapro_pcie *zp = to_zumapro_pcie(pci);
	u32 val;

	val = readl(zp->pci.elbi_base + PCIE_ELBI_RDLH_LINKUP) & LTSSM_STATE_MASK;

	return val >= S_RCVRY_LOCK && val <= S_L1_IDLE;
}

static const struct dw_pcie_ops zumapro_dw_pcie_ops = {
	.link_up	= zumapro_pcie_link_up,
	.start_link	= zumapro_pcie_start_link,
	.stop_link	= zumapro_pcie_stop_link,
};

static void __iomem *zumapro_pcie_map(struct platform_device *pdev,
				      const char *name)
{
	struct resource *res;

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, name);

	return devm_ioremap_resource(&pdev->dev, res);
}

static int zumapro_pcie_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	struct zumapro_pcie *zp;
	u32 ep_type;
	int irq, ret, ch;

	zp = devm_kzalloc(dev, sizeof(*zp), GFP_KERNEL);
	if (!zp)
		return -ENOMEM;

	mutex_init(&zp->power_lock);
	zp->pci.dev = dev;
	zp->pci.ops = &zumapro_dw_pcie_ops;
	zp->pci.pp.ops = &zumapro_pcie_host_ops;

	zp->soc = zumapro_pcie_map(pdev, "soc");
	if (IS_ERR(zp->soc))
		return PTR_ERR(zp->soc);
	zp->udbg = zumapro_pcie_map(pdev, "udbg");
	if (IS_ERR(zp->udbg))
		return PTR_ERR(zp->udbg);
	zp->phy = zumapro_pcie_map(pdev, "phy");
	if (IS_ERR(zp->phy))
		return PTR_ERR(zp->phy);
	zp->pcs = zumapro_pcie_map(pdev, "pcs");
	if (IS_ERR(zp->pcs))
		return PTR_ERR(zp->pcs);

	zp->num_clks = devm_clk_bulk_get_all(dev, &zp->clks);
	if (zp->num_clks < 0)
		return zp->num_clks;

	zp->pmu = syscon_regmap_lookup_by_phandle(np, "samsung,pmu-syscon");
	if (IS_ERR(zp->pmu))
		return PTR_ERR(zp->pmu);
	if (of_property_read_u32(np, "samsung,pmu-offset", &zp->pmu_offset))
		return -EINVAL;

	zp->sysreg = syscon_regmap_lookup_by_phandle_args(np, "samsung,sysreg", 1,
							  &zp->sysreg_offset);
	if (IS_ERR(zp->sysreg)) {
		if (PTR_ERR(zp->sysreg) != -ENOENT && PTR_ERR(zp->sysreg) != -ENODEV)
			return PTR_ERR(zp->sysreg);
		zp->sysreg = NULL;
	}

	zp->perst = devm_gpiod_get(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(zp->perst))
		return PTR_ERR(zp->perst);
	zp->wlan = devm_gpiod_get_optional(dev, "wlan-reg-on", GPIOD_OUT_LOW);
	if (IS_ERR(zp->wlan))
		return PTR_ERR(zp->wlan);

	zp->on_demand = !of_property_read_u32(np, "samsung,ep-device-type", &ep_type) &&
			ep_type == EP_SAMSUNG_MODEM;

	if (of_property_read_u32(np, "samsung,perst-delay-us",
				 &zp->perst_delay_us))
		zp->perst_delay_us = 15000;

	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return irq;

	platform_set_drvdata(pdev, zp);

	zp->pci.pp.msi_irq[0] = -ENODEV;

	ret = dw_pcie_host_init(&zp->pci.pp);
	if (ret)
		return ret;

	zp->max_link_speed = zp->pci.max_link_speed;
	zp->max_link_width = zp->pci.num_lanes;

	zp->irq = irq;
	ret = devm_request_irq(dev, irq, zumapro_pcie_irq_handler,
			       zp->on_demand ? IRQF_NO_AUTOEN : 0,
			       "zumapro-pcie", &zp->pci.pp);
	if (ret)
		return ret;

	ch = of_alias_get_id(np, "pcie");
	if (ch >= 0 && ch < ZUMAPRO_PCIE_MAX_CH)
		zumapro_pcie_ch[ch] = zp;

	return 0;
}

static void zumapro_pcie_phy_pwrdn_2l(struct zumapro_pcie *zp)
{
	void __iomem *udbg = zp->udbg;
	void __iomem *phy = zp->phy;
	void __iomem *pcs = zp->pcs;
	u32 val;
	int cnt;

	val = readl(phy + 0x0204) & ~(0x3 << 2);
	writel(val, phy + 0x0204);

	writel(PCS_PLL_OFF_BIAS_ON, pcs + PCIE_PCS_PLL_BIAS_CTRL);
	udelay(5);

	writel(0x2a, phy + 0x1044);
	writel(0xaa, phy + 0x1048);
	writel(0xa8, phy + 0x104c);
	writel(0x80, phy + 0x1050);
	writel(0x0a, phy + 0x185c);
	udelay(1);

	writel(0x2a, phy + 0x2044);
	writel(0xaa, phy + 0x2048);
	writel(0xa8, phy + 0x204c);
	writel(0x80, phy + 0x2050);
	writel(0x0a, phy + 0x285c);
	udelay(1);

	writel(0xff, phy + 0x0208);
	writel(0xff, phy + 0x0228);
	udelay(1);

	writel(0x0a, phy + 0x0580);
	writel(0xaa, phy + 0x0928);
	writel(0x0a, phy + 0x000c);

	val = readl(phy + PCIE_PHY_PLL_LOCK_SIG) | (0x2 << 4);
	writel(val, phy + PCIE_PHY_PLL_LOCK_SIG);

	writel(PCS_PLL_OFF_BIAS_OFF, pcs + PCIE_PCS_PLL_BIAS_CTRL);
	udelay(5);

	for (cnt = 0; cnt < PMA_PLL_OFF_TIMEOUT; cnt++) {
		if (!(readl(phy + PCIE_PHY_PLL_STATE) & PMA_PLL_ENGAGED))
			break;
		udelay(1);
	}
	if (cnt == PMA_PLL_OFF_TIMEOUT) {
		dev_err(zp->pci.dev, "PMA PLL did not turn off\n");
		return;
	}

	val = readl(udbg + PCIE_UDBG_EXTPLL) | EXTPLL_RESETB;
	writel(val, udbg + PCIE_UDBG_EXTPLL);
	udelay(10);
}

static void zumapro_pcie_phy_pwrdn_1l(struct zumapro_pcie *zp)
{
	void __iomem *udbg = zp->udbg;
	void __iomem *phy = zp->phy;
	u32 val;

	val = readl(phy + 0x0204) & ~(0x3 << 2);
	writel(val, phy + 0x0204);

	writel(0x2a, phy + 0x1044);
	writel(0xaa, phy + 0x1048);
	writel(0xa8, phy + 0x104c);
	writel(0x80, phy + 0x1050);
	writel(0x0a, phy + 0x185c);
	udelay(1);

	writel(0xff, phy + 0x0208);
	udelay(1);

	writel(0x0a, phy + 0x0580);
	writel(0xaa, phy + 0x0928);
	writel(0x0a, phy + 0x000c);
	udelay(50);

	val = readl(udbg + PCIE_UDBG_EXTPLL) & ~EXTPLL_INIT;
	writel(val, udbg + PCIE_UDBG_EXTPLL);
	udelay(10);
}

static void zumapro_pcie_send_pme_turn_off(struct zumapro_pcie *zp)
{
	void __iomem *elbi = zp->pci.elbi_base;
	u32 val;
	int cnt;

	if (!zumapro_pcie_link_up(&zp->pci))
		return;

	writel(0x1, elbi + PCIE_APP_REQ_EXIT_L1);
	val = readl(elbi + PCIE_APP_REQ_EXIT_L1_MODE) & ~APP_REQ_EXIT_L1_MODE;
	writel(val | L1_REQ_NAK_CONTROL_MASTER, elbi + PCIE_APP_REQ_EXIT_L1_MODE);

	writel(0x1, elbi + XMIT_PME_TURNOFF);
	for (cnt = 0; cnt < MAX_L2_TIMEOUT; cnt++) {
		if (readl(elbi + PCIE_IRQ0) & IRQ_RADM_PM_TO_ACK) {
			udelay(10);
			break;
		}
		udelay(10);
	}
	if (cnt == MAX_L2_TIMEOUT)
		dev_err(zp->pci.dev, "no PME_TO_Ack from the endpoint\n");
	writel(0x0, elbi + XMIT_PME_TURNOFF);

	for (cnt = 0; cnt < MAX_L2_TIMEOUT; cnt++) {
		val = readl(elbi + PCIE_ELBI_RDLH_LINKUP) & LTSSM_STATE_MASK;
		if (val == S_L2_IDLE)
			break;
		udelay(10);
	}
}

static struct pci_dev *zumapro_pcie_root_port(struct zumapro_pcie *zp)
{
	return pci_get_slot(zp->pci.pp.bridge->bus, 0);
}

static void zumapro_pcie_save_root_port(struct zumapro_pcie *zp)
{
	struct pci_dev *rp = zumapro_pcie_root_port(zp);

	if (!rp)
		return;

	pci_save_state(rp);
	kfree(zp->rp_state);
	zp->rp_state = pci_store_saved_state(rp);
	pci_dev_put(rp);
}

static void zumapro_pcie_restore_root_port(struct zumapro_pcie *zp)
{
	struct pci_dev *rp;

	if (!zp->rp_state)
		return;

	rp = zumapro_pcie_root_port(zp);
	if (!rp)
		return;

	pci_load_saved_state(rp, zp->rp_state);
	pci_restore_state(rp);
	pci_dev_put(rp);
}

static struct zumapro_pcie *zumapro_pcie_get(int ch_num)
{
	if (ch_num < 0 || ch_num >= ZUMAPRO_PCIE_MAX_CH)
		return NULL;

	return zumapro_pcie_ch[ch_num];
}

static void zumapro_pcie_set_iocc(struct zumapro_pcie *zp)
{
	if (!zp->sysreg)
		return;

	dw_pcie_writel_dbi(&zp->pci, PCIE_COHERENCY_CONTROL_3_OFF, AXCACHE1_ALL_PORTS);
	regmap_update_bits(zp->sysreg, zp->sysreg_offset, SYSREG_SHARABLE_MASK,
			   SYSREG_SHARABLE_ENABLE);
}

static int zumapro_pcie_modem_bus_read(struct pci_bus *bus, unsigned int devfn,
				       int where, int size, u32 *val)
{
	struct dw_pcie_rp *pp = bus->sysdata;
	struct zumapro_pcie *zp = to_zumapro_pcie(to_dw_pcie_from_pp(pp));
	int ret;

	ret = zp->dw_bus_ops->read(bus, devfn, where, size, val);
	if (ret || !zp->modem_msi_cap || devfn != zp->modem_devfn)
		return ret;

	if (where == zp->modem_msi_cap + PCI_MSI_FLAGS &&
	    !(*val & PCI_MSI_FLAGS_QMASK))
		*val |= MSI_FAKE_MULTI_MSG_16;

	return ret;
}

static void zumapro_pcie_hook_modem_bus(struct zumapro_pcie *zp)
{
	struct pci_dev *rp = zumapro_pcie_root_port(zp);

	if (!rp)
		return;

	if (rp->subordinate && !zp->dw_bus_ops) {
		zp->dw_bus_ops = rp->subordinate->ops;
		zp->modem_bus_ops = *zp->dw_bus_ops;
		zp->modem_bus_ops.read = zumapro_pcie_modem_bus_read;
		pci_bus_set_ops(rp->subordinate, &zp->modem_bus_ops);
	}

	pci_dev_put(rp);
}

static void zumapro_pcie_cache_modem_msi(struct zumapro_pcie *zp)
{
	struct pci_dev *rp = zumapro_pcie_root_port(zp);
	struct pci_dev *ep;

	if (!rp)
		return;

	ep = rp->subordinate ? pci_get_slot(rp->subordinate, PCI_DEVFN(0, 0)) : NULL;
	if (ep) {
		zp->modem_devfn = ep->devfn;
		zp->modem_msi_cap = ep->msi_cap;
		pci_dev_put(ep);
	}

	pci_dev_put(rp);
}

static int zumapro_pcie_link_on(struct zumapro_pcie *zp, int speed, int width)
{
	struct dw_pcie *pci = &zp->pci;
	int ret;

	pci->max_link_speed = speed;
	pci->num_lanes = width;

	regmap_update_bits(zp->pmu, zp->pmu_offset, PCIE_PHY_CONTROL_MASK,
			   PCIE_PHY_BYPASS);
	zumapro_pcie_phy_power_on(zp);
	zumapro_pcie_restore_root_port(zp);

	ret = dw_pcie_setup_rc(&pci->pp);
	if (ret)
		return ret;
	zumapro_pcie_set_iocc(zp);
	zumapro_pcie_msi_enable(zp);

	gpiod_set_value_cansleep(zp->perst, 1);
	usleep_range(zp->perst_delay_us, zp->perst_delay_us + 2000);

	zp->link_requested = true;
	ret = dw_pcie_start_link(pci);
	if (!ret)
		ret = dw_pcie_wait_for_link(pci);
	if (ret) {
		zp->link_requested = false;
		return ret;
	}

	enable_irq(zp->irq);

	if (!zp->scanned) {
		zumapro_pcie_hook_modem_bus(zp);
		pci_lock_rescan_remove();
		pci_rescan_bus(pci->pp.bridge->bus);
		pci_unlock_rescan_remove();
		zumapro_pcie_cache_modem_msi(zp);
		zp->scanned = true;
	}

	return 0;
}

int zumapro_pcie_poweron(int ch_num, int speed, int width)
{
	struct zumapro_pcie *zp = zumapro_pcie_get(ch_num);
	int ret = 0;

	if (!zp)
		return -ENODEV;

	dev_info(zp->pci.dev, "poweron requested: Gen%d x%d\n", speed, width);

	mutex_lock(&zp->power_lock);
	if (!zp->link_requested)
		ret = zumapro_pcie_link_on(zp, speed, width);
	mutex_unlock(&zp->power_lock);

	return ret;
}
EXPORT_SYMBOL_GPL(zumapro_pcie_poweron);

void zumapro_pcie_poweroff(int ch_num)
{
	struct zumapro_pcie *zp = zumapro_pcie_get(ch_num);
	void __iomem *elbi;
	u32 val;

	if (!zp)
		return;

	elbi = zp->pci.elbi_base;

	mutex_lock(&zp->power_lock);
	if (!zp->link_requested)
		goto unlock;

	disable_irq(zp->irq);
	zumapro_pcie_save_root_port(zp);
	zumapro_pcie_send_pme_turn_off(zp);

	gpiod_set_value_cansleep(zp->perst, 0);

	val = readl(zp->soc + PCIE_SOC_CLK_MODE) & ~SOC_CLK_MODE_LEVEL_MASK;
	writel(val, zp->soc + PCIE_SOC_CLK_MODE);

	writel(LTSSM_DISABLE, elbi + PCIE_APP_LTSSM_ENABLE);

	val = readl(elbi + PCIE_SOFT_PWR_RST) & ~SOFT_PWR_RESET;
	writel(val, elbi + PCIE_SOFT_PWR_RST);
	udelay(20);
	writel(val | SOFT_PWR_RESET, elbi + PCIE_SOFT_PWR_RST);

	if (zumapro_pcie_two_lane(zp))
		zumapro_pcie_phy_pwrdn_2l(zp);
	else
		zumapro_pcie_phy_pwrdn_1l(zp);

	regmap_update_bits(zp->pmu, zp->pmu_offset, PCIE_PHY_CONTROL_MASK, 0);

	zp->link_requested = false;
	dev_info(zp->pci.dev, "powered off\n");
unlock:
	mutex_unlock(&zp->power_lock);
}
EXPORT_SYMBOL_GPL(zumapro_pcie_poweroff);

int zumapro_pcie_set_msi_ctrl_addr(int ch_num, u64 msi_ctrl_addr)
{
	struct zumapro_pcie *zp = zumapro_pcie_get(ch_num);

	if (!zp)
		return -ENODEV;

	zp->pci.pp.msi_data = msi_ctrl_addr;
	dev_info(zp->pci.dev, "MSI target set to %pad\n", &zp->pci.pp.msi_data);

	return 0;
}
EXPORT_SYMBOL_GPL(zumapro_pcie_set_msi_ctrl_addr);

int zumapro_pcie_get_max_link_speed(int ch_num)
{
	struct zumapro_pcie *zp = zumapro_pcie_get(ch_num);

	return zp ? zp->max_link_speed : -ENODEV;
}
EXPORT_SYMBOL_GPL(zumapro_pcie_get_max_link_speed);

int zumapro_pcie_get_max_link_width(int ch_num)
{
	struct zumapro_pcie *zp = zumapro_pcie_get(ch_num);

	return zp ? zp->max_link_width : -ENODEV;
}
EXPORT_SYMBOL_GPL(zumapro_pcie_get_max_link_width);

int zumapro_pcie_chk_link_status(int ch_num)
{
	struct zumapro_pcie *zp = zumapro_pcie_get(ch_num);

	if (!zp)
		return -ENODEV;

	return zp->link_requested && zumapro_pcie_link_up(&zp->pci);
}
EXPORT_SYMBOL_GPL(zumapro_pcie_chk_link_status);

void zumapro_pcie_set_perst_gpio(int ch_num, bool on)
{
	struct zumapro_pcie *zp = zumapro_pcie_get(ch_num);

	if (zp)
		gpiod_set_value_cansleep(zp->perst, on);
}
EXPORT_SYMBOL_GPL(zumapro_pcie_set_perst_gpio);

static void zumapro_pcie_fixup_modem_class(struct pci_dev *dev)
{
	if (dev->hdr_type != PCI_HEADER_TYPE_NORMAL ||
	    dev->class >> 8 != PCI_CLASS_NOT_DEFINED)
		return;

	dev->class = PCI_CLASS_NETWORK_OTHER << 8;
}
DECLARE_PCI_FIXUP_EARLY(PCI_VENDOR_ID_SAMSUNG, 0xa5a5,
			zumapro_pcie_fixup_modem_class);

static const struct of_device_id zumapro_pcie_of_match[] = {
	{ .compatible = "google,zumapro-pcie" },
	{ }
};
MODULE_DEVICE_TABLE(of, zumapro_pcie_of_match);

static struct platform_driver zumapro_pcie_driver = {
	.probe	= zumapro_pcie_probe,
	.driver	= {
		.name		= "pcie-zumapro",
		.of_match_table	= zumapro_pcie_of_match,
		.suppress_bind_attrs = true,
	},
};
builtin_platform_driver(zumapro_pcie_driver);

MODULE_DESCRIPTION("Google Tensor G4 (zumapro) PCIe RC driver");
MODULE_LICENSE("GPL");
