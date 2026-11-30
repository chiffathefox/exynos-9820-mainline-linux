// SPDX-License-Identifier: GPL-2.0-only
/*
 * PCIe host controller driver for Samsung Exynos 9820 SoCs
 *
 * Copyright (C) 2013-2020 Samsung Electronics Co., Ltd.
 *		https://www.samsung.com
 * Copyright (C) 2026 Denys Romaniuk <chiffathefoxx@gmail.com>
 *
 * Based on the downstream kernel driver pcie-exynos-host-v0.c
 * by Kisang Lee <kisang80.lee@samsung.com>
 * and Kwangho Kim <kwangho2.kim@samsung.com>.
 */

#include <linux/clk.h>
#include <linux/bitfield.h>
#include <linux/gpio/consumer.h>
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/pci.h>
#include <linux/pci-pwrctrl.h>
#include <linux/platform_device.h>
#include <linux/phy/phy.h>
#include <linux/module.h>

#include "pcie-designware.h"

#define to_exynos9820_pcie(x) container_of(x, struct exynos9820_pcie, pci)

/* PCIe ELBI registers */
#define ELBI_IRQ_PULSE			0x000
#define ELBI_IRQ_INTA			BIT(0)
#define ELBI_IRQ_INTB			BIT(2)
#define ELBI_IRQ_INTC			BIT(4)
#define ELBI_IRQ_INTD			BIT(6)
#define ELBI_IRQ_LINK_DOWN		BIT(30)
#define ELBI_IRQ_LEVEL			0x004
#define ELBI_IRQ_SPECIAL		0x008
#define ELBI_IRQ_EN_PULSE		0x00c
#define ELBI_IRQ_EN_LEVEL		0x010
#define ELBI_IRQ_EN_SPECIAL		0x014
#define ELBI_SW_WAKE			0x018
#define ELBI_BUS_EN			BIT(1)
#define ELBI_APP_LTSSM_ENABLE		0x02c
#define ELBI_LTSSM_ENABLE		BIT(0)
#define ELBI_IRQ_TOE_EN_PULSE2		0x034
#define ELBI_IRQ_TOE_EN_LEVEL		0x038
#define ELBI_RDLH_LINKUP		0x074
#define ELBI_LTSSM_STATE		GENMASK(4, 0)
#define ELBI_APP_REQ_EXIT_L1_MODE	0x0f4
#define ELBI_EXIT_L1_MODE_HW		BIT(0)
#define ELBI_L1_REQ_NAK_MASTER		BIT(4)
#define ELBI_LINKDOWN_RST_CTRL_SEL	0x1b8
#define ELBI_LINKDOWN_RST_MANUAL	BIT(1)
#define ELBI_SOFT_CORE_RESET		0x1d0
#define ELBI_STATE_HISTORY_CHECK	0x274
#define ELBI_HISTORY_BUFFER_ENABLE	0x3
#define ELBI_PCS_G_RST			0x288
#define ELBI_PHY_PCS_PMA_RST		0x28c
#define ELBI_MAC_RST			0x290
#define ELBI_STATE_POWER_S		0x2bc
#define ELBI_STATE_POWER_M		0x2c0
#define ELBI_QCH_SEL			0x2c8
#define ELBI_QCH_CLOCK_GATING_MASK	GENMASK(11, 0)
#define ELBI_L12ERR_CTRL		0x2f0
#define ELBI_L12ERR_NCLK_OFF		BIT(2)
#define ELBI_AUX_CLK_FREQ_OFF		0xb40
#define ELBI_AUX_CLK_FREQ_26MHZ		0x1a
#define ELBI_L1_SUBSTATES_OFF		0xb44
#define ELBI_L1_SUBSTATES_VAL		0xea

struct exynos9820_pcie {
	struct dw_pcie pci;
	struct clk_bulk_data *clks;
	struct phy *phy;
	struct gpio_desc *reset;
};

static void exynos9820_pcie_writel(void __iomem *base, u32 val, u32 reg)
{
	writel(val, base + reg);
}

static u32 exynos9820_pcie_readl(void __iomem *base, u32 reg)
{
	return readl(base + reg);
}

static void exynos9820_pcie_update(void __iomem *base, u32 reg, u32 mask,
				   u32 val)
{
	u32 tmp = exynos9820_pcie_readl(base, reg);
	exynos9820_pcie_writel(base, (tmp & ~mask) | (val & mask), reg);
}

static irqreturn_t exynos9820_pcie_irq_handler(int irq, void *arg)
{
	struct exynos9820_pcie *ep = arg;
	struct dw_pcie *pci = &ep->pci;
	u32 val = exynos9820_pcie_readl(pci->elbi_base, ELBI_IRQ_PULSE);

	if (!val)
		return IRQ_NONE;

	if (val & ELBI_IRQ_LINK_DOWN)
		dev_warn_ratelimited(pci->dev, "link is down\n");

	exynos9820_pcie_writel(pci->elbi_base, val, ELBI_IRQ_PULSE);

	return IRQ_HANDLED;
}

static void exynos9820_pcie_enable_irq_pulse(struct exynos9820_pcie *ep)
{
	struct dw_pcie *pci = &ep->pci;

	exynos9820_pcie_writel(pci->elbi_base,
			       ELBI_IRQ_INTA | ELBI_IRQ_INTB | ELBI_IRQ_INTC |
				       ELBI_IRQ_INTD,
			       ELBI_IRQ_EN_PULSE);
	exynos9820_pcie_writel(pci->elbi_base, 0, ELBI_IRQ_TOE_EN_PULSE2);
	exynos9820_pcie_writel(pci->elbi_base, 0, ELBI_IRQ_TOE_EN_LEVEL);
	exynos9820_pcie_writel(pci->elbi_base, 0, ELBI_IRQ_EN_LEVEL);
	exynos9820_pcie_writel(pci->elbi_base, 0, ELBI_IRQ_EN_SPECIAL);
}

static void exynos9820_pcie_pulse_reset(void __iomem *base, u32 reg,
					unsigned long settle_us)
{
	exynos9820_pcie_writel(base, 1, reg);
	udelay(10);
	exynos9820_pcie_writel(base, 0, reg);
	udelay(10);
	exynos9820_pcie_writel(base, 1, reg);
	udelay(settle_us);
}

static void exynos9820_pcie_assert_reset(struct exynos9820_pcie *ep)
{
	struct dw_pcie *pci = &ep->pci;

	exynos9820_pcie_writel(pci->elbi_base, 0, ELBI_SOFT_CORE_RESET);
	exynos9820_pcie_writel(pci->elbi_base, 0, ELBI_MAC_RST);
	exynos9820_pcie_writel(pci->elbi_base, 0, ELBI_PHY_PCS_PMA_RST);
}

static void exynos9820_pcie_deassert_reset(struct exynos9820_pcie *ep)
{
	struct dw_pcie *pci = &ep->pci;

	exynos9820_pcie_writel(pci->elbi_base, 1, ELBI_PHY_PCS_PMA_RST);
	exynos9820_pcie_writel(pci->elbi_base, 1, ELBI_MAC_RST);
	exynos9820_pcie_writel(pci->elbi_base, 1, ELBI_SOFT_CORE_RESET);
}

static int exynos9820_pcie_rd_own_conf(struct pci_bus *bus, unsigned int devfn,
				       int where, int size, u32 *val)
{
	struct dw_pcie *pci = to_dw_pcie_from_pp(bus->sysdata);

	if (PCI_SLOT(devfn))
		return PCIBIOS_DEVICE_NOT_FOUND;

	*val = dw_pcie_read_dbi(pci, where, size);

	return PCIBIOS_SUCCESSFUL;
}

static int exynos9820_pcie_wr_own_conf(struct pci_bus *bus, unsigned int devfn,
				       int where, int size, u32 val)
{
	struct dw_pcie *pci = to_dw_pcie_from_pp(bus->sysdata);

	if (PCI_SLOT(devfn))
		return PCIBIOS_DEVICE_NOT_FOUND;

	dw_pcie_write_dbi(pci, where, size, val);

	return PCIBIOS_SUCCESSFUL;
}

static struct pci_ops exynos9820_pci_ops = {
	.read = exynos9820_pcie_rd_own_conf,
	.write = exynos9820_pcie_wr_own_conf,
};

static int exynos9820_pcie_host_init(struct dw_pcie_rp *pp)
{
	int ret;
	struct dw_pcie *pci = to_dw_pcie_from_pp(pp);
	struct exynos9820_pcie *ep = to_exynos9820_pcie(pci);

	if (!pci->suspended) {
		ret = pci_pwrctrl_create_devices(pci->dev);
		if (ret)
			return ret;
	}

	if (!pp->skip_pwrctrl_off) {
		ret = pci_pwrctrl_power_on_devices(pci->dev);
		if (ret)
			goto err_pwrctrl_destroy;
	}

	pp->bridge->ops = &exynos9820_pci_ops;

	exynos9820_pcie_pulse_reset(pci->elbi_base, ELBI_PCS_G_RST, 10);
	exynos9820_pcie_assert_reset(ep);

	ret = phy_init(ep->phy);
	if (ret)
		goto err_pwrctrl_power_off;

	ret = phy_power_on(ep->phy);
	if (ret)
		goto err_phy_exit;

	exynos9820_pcie_writel(pci->elbi_base, 0x200000, ELBI_STATE_POWER_S);
	exynos9820_pcie_writel(pci->elbi_base, 0xffffffff, ELBI_STATE_POWER_M);

	exynos9820_pcie_update(pci->elbi_base, ELBI_APP_REQ_EXIT_L1_MODE,
			       ELBI_EXIT_L1_MODE_HW | ELBI_L1_REQ_NAK_MASTER,
			       ELBI_EXIT_L1_MODE_HW | ELBI_L1_REQ_NAK_MASTER);
	exynos9820_pcie_writel(pci->elbi_base, ELBI_LINKDOWN_RST_MANUAL,
			       ELBI_LINKDOWN_RST_CTRL_SEL);
	exynos9820_pcie_update(pci->elbi_base, ELBI_QCH_SEL,
			       ELBI_QCH_CLOCK_GATING_MASK, 0);

	exynos9820_pcie_update(pci->elbi_base, ELBI_SW_WAKE, ELBI_BUS_EN, 0);

	exynos9820_pcie_deassert_reset(ep);
	udelay(200);

	ret = phy_calibrate(ep->phy);
	if (ret)
		goto err_phy_power_off;

	exynos9820_pcie_enable_irq_pulse(ep);

	dw_pcie_writel_dbi(pci, ELBI_L1_SUBSTATES_OFF, ELBI_L1_SUBSTATES_VAL);

	return 0;

err_phy_power_off:
	phy_power_off(ep->phy);

err_phy_exit:
	phy_exit(ep->phy);

err_pwrctrl_power_off:
	if (!pp->skip_pwrctrl_off)
		pci_pwrctrl_power_off_devices(pci->dev);

err_pwrctrl_destroy:
	if (ret != -EPROBE_DEFER && !pci->suspended)
		pci_pwrctrl_destroy_devices(pci->dev);

	return ret;
}

static void exynos9820_pcie_host_deinit(struct dw_pcie_rp *pp)
{
	struct dw_pcie *pci = to_dw_pcie_from_pp(pp);
	struct exynos9820_pcie *ep = to_exynos9820_pcie(pci);

	gpiod_set_value_cansleep(ep->reset, 1);
	exynos9820_pcie_assert_reset(ep);

	phy_power_off(ep->phy);
	phy_exit(ep->phy);

	if (!pp->skip_pwrctrl_off)
		pci_pwrctrl_power_off_devices(pci->dev);
}

static enum dw_pcie_ltssm exynos9820_pcie_get_ltssm(struct dw_pcie *pci)
{
	return FIELD_GET(ELBI_LTSSM_STATE,
			 exynos9820_pcie_readl(pci->elbi_base,
					       ELBI_RDLH_LINKUP));
}

static bool exynos9820_pcie_link_up(struct dw_pcie *pci)
{
	enum dw_pcie_ltssm ltssm = exynos9820_pcie_get_ltssm(pci);

	return ltssm >= DW_PCIE_LTSSM_RCVRY_LOCK &&
	       ltssm <= DW_PCIE_LTSSM_L2_IDLE;
}

static void exynos9820_pcie_host_post_init(struct dw_pcie_rp *pp)
{
	struct dw_pcie *pci = to_dw_pcie_from_pp(pp);

	if (!exynos9820_pcie_link_up(pci))
		return;

	exynos9820_pcie_update(pci->elbi_base, ELBI_IRQ_EN_PULSE,
			       ELBI_IRQ_LINK_DOWN, ELBI_IRQ_LINK_DOWN);
	exynos9820_pcie_writel(pci->elbi_base, 0, ELBI_L12ERR_CTRL);
}

/* Fall back to INTx as this is what the vendor kernel uses */
static int exynos9820_pcie_host_msi_init(struct dw_pcie_rp *pp)
{
	return 0;
}

static const struct dw_pcie_host_ops exynos9820_pcie_host_ops = {
	.init = exynos9820_pcie_host_init,
	.deinit = exynos9820_pcie_host_deinit,
	.post_init = exynos9820_pcie_host_post_init,
	.msi_init = exynos9820_pcie_host_msi_init,
};

static int exynos9820_add_pcie_port(struct exynos9820_pcie *ep,
				    struct platform_device *pdev)
{
	struct dw_pcie *pci = &ep->pci;
	struct dw_pcie_rp *pp = &pci->pp;
	struct device *dev = &pdev->dev;
	int ret;

	pp->irq = platform_get_irq(pdev, 0);
	if (pp->irq < 0)
		return pp->irq;

	ret = devm_request_irq(dev, pp->irq, exynos9820_pcie_irq_handler,
			       IRQF_SHARED, "exynos9820-pcie", ep);
	if (ret)
		return dev_err_probe(dev, ret, "failed to request IRQ\n");

	pp->ops = &exynos9820_pcie_host_ops;

	ret = dw_pcie_host_init(pp);
	if (ret)
		return dev_err_probe(dev, ret, "failed to initialize host\n");

	return 0;
}

static bool exynos9820_pcie_dbi_guard_enter(struct exynos9820_pcie *ep)
{
	struct dw_pcie *pci = &ep->pci;

	if (exynos9820_pcie_link_up(pci))
		return false;

	exynos9820_pcie_writel(pci->elbi_base, 0, ELBI_L12ERR_CTRL);

	return true;
}

static void exynos9820_pcie_dbi_guard_exit(struct exynos9820_pcie *ep)
{
	struct dw_pcie *pci = &ep->pci;

	exynos9820_pcie_writel(pci->elbi_base, ELBI_L12ERR_NCLK_OFF,
			       ELBI_L12ERR_CTRL);
}

static u32 exynos9820_pcie_read_dbi(struct dw_pcie *pci, void __iomem *base,
				    u32 reg, size_t size)
{
	struct exynos9820_pcie *ep = to_exynos9820_pcie(pci);
	u32 val;
	bool guarded;

	guarded = exynos9820_pcie_dbi_guard_enter(ep);
	dw_pcie_read(base + reg, size, &val);
	if (guarded)
		exynos9820_pcie_dbi_guard_exit(ep);

	return val;
}

static void exynos9820_pcie_write_dbi(struct dw_pcie *pci, void __iomem *base,
				      u32 reg, size_t size, u32 val)
{
	struct exynos9820_pcie *ep = to_exynos9820_pcie(pci);
	bool guarded;

	guarded = exynos9820_pcie_dbi_guard_enter(ep);
	dw_pcie_write(base + reg, size, val);
	if (guarded)
		exynos9820_pcie_dbi_guard_exit(ep);
}

static int exynos9820_pcie_start_link(struct dw_pcie *pci)
{
	struct exynos9820_pcie *ep = to_exynos9820_pcie(pci);

	exynos9820_pcie_writel(pci->elbi_base, 0, ELBI_L12ERR_CTRL);

	exynos9820_pcie_writel(pci->elbi_base, ELBI_LTSSM_ENABLE,
			       ELBI_APP_LTSSM_ENABLE);

	msleep(PCIE_T_PVPERL_MS);
	gpiod_set_value_cansleep(ep->reset, 0);
	msleep(PCIE_RESET_CONFIG_WAIT_MS);

	return 0;
}

static void exynos9820_pcie_stop_link(struct dw_pcie *pci)
{
	exynos9820_pcie_writel(pci->elbi_base, 0, ELBI_APP_LTSSM_ENABLE);
}

static const struct dw_pcie_ops exynos9820_pcie_ops = {
	.read_dbi = exynos9820_pcie_read_dbi,
	.write_dbi = exynos9820_pcie_write_dbi,
	.link_up = exynos9820_pcie_link_up,
	.get_ltssm = exynos9820_pcie_get_ltssm,
	.start_link = exynos9820_pcie_start_link,
	.stop_link = exynos9820_pcie_stop_link,
};

static int exynos9820_pcie_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct exynos9820_pcie *ep;
	struct device_node *np = dev->of_node;
	int ret;

	ep = devm_kzalloc(dev, sizeof(*ep), GFP_KERNEL);
	if (!ep)
		return -ENOMEM;

	ep->pci.dev = dev;
	ep->pci.ops = &exynos9820_pcie_ops;

	ep->phy = devm_of_phy_get(dev, np, NULL);
	if (IS_ERR(ep->phy))
		return dev_err_probe(dev, PTR_ERR(ep->phy),
				     "failed to get PHY\n");

	ret = devm_clk_bulk_get_all_enabled(dev, &ep->clks);
	if (ret < 0)
		return dev_err_probe(dev, ret,
				     "failed to get and enable the clocks\n");

	ep->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(ep->reset))
		return dev_err_probe(dev, PTR_ERR(ep->reset),
				     "failed to get reset GPIO\n");

	platform_set_drvdata(pdev, ep);

	ret = exynos9820_add_pcie_port(ep, pdev);
	if (ret)
		return ret;

	return 0;
}

static void exynos9820_pcie_remove(struct platform_device *pdev)
{
	struct exynos9820_pcie *ep = platform_get_drvdata(pdev);

	dw_pcie_host_deinit(&ep->pci.pp);
	pci_pwrctrl_destroy_devices(&pdev->dev);
}

static const struct of_device_id exynos9820_pcie_of_match[] = {
	{
		.compatible = "samsung,exynos9820-pcie",
	},
	{},
};
MODULE_DEVICE_TABLE(of, exynos9820_pcie_of_match);

static struct platform_driver exynos9820_pcie_driver = {
	.probe		= exynos9820_pcie_probe,
	.remove		= exynos9820_pcie_remove,
	.driver = {
		.name	= "exynos9820-pcie",
		.of_match_table = exynos9820_pcie_of_match,
	},
};
module_platform_driver(exynos9820_pcie_driver);
MODULE_DESCRIPTION("Samsung Exynos 9820 PCIe host controller driver");
MODULE_LICENSE("GPL");
