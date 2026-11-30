// SPDX-License-Identifier: GPL-2.0-only
/*
 * Samsung Exynos 9820 SoC PCIe PHY driver
 *
 * Copyright (C) 2013-2020 Samsung Electronics Co., Ltd.
 *		https://www.samsung.com
 * Copyright (C) 2026 Denys Romaniuk <chiffathefoxx@gmail.com>
 *
 * Based on the downstream kernel driver pci-exynos9820_cal.c
 * by Kyoungil Kim <ki0351.kim@samsung.com>.
 */

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/mfd/syscon.h>
#include <linux/of_platform.h>
#include <linux/phy/phy.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>

/* PMU */
#define EXYNOS9820_PCIE_PHY_CONTROL	0x071c
#define EXYNOS9820_PCIE_PHY_ENABLE	BIT(0)

/* PHY */
#define EXYNOS9820_PHY_REG_N(x)		((x) * 4)
#define EXYNOS9820_PHY_TRSV_REG_N(x)	EXYNOS9820_PHY_REG_N(0x30 + (x))

/* PHY PCS registers */
#define EXYNOS9820_PCS_PRGM_TIMEOUT		0x00c
#define EXYNOS9820_PCS_CDR_CTRL			0x0d0
#define EXYNOS9820_PCS_CDR_RESET_MASK		GENMASK(7, 6)
#define EXYNOS9820_PCS_RX_ELECIDLE_CTRL		0x0ec
#define EXYNOS9820_PCS_RX_ELECIDLE_IGNORE	BIT(3)
#define EXYNOS9820_PCS_TX_LATENCY		0x0f8
#define EXYNOS9820_PCS_REFCLK_OUT_CTRL0		0x100
#define EXYNOS9820_PCS_REFCLK_OUT_PWRDN0	BIT(6)
#define EXYNOS9820_PCS_REFCLK_OUT_CTRL1		0x104
#define EXYNOS9820_PCS_REFCLK_OUT_PWRDN1	BIT(7)

/* FSYS1 */
#define EXYNOS9820_FSYS1_PCIE_PHY_CTRL0		0x1044
#define EXYNOS9820_FSYS1_PCIE_PCS_HIGH_SPEED	BIT(1)
#define EXYNOS9820_FSYS1_PCIE_PHY_CTRL3		0x1050
#define EXYNOS9820_FSYS1_PCIE_PHY_CFG_MASK	GENMASK(7, 1)
#define EXYNOS9820_FSYS1_PCIE_PHY_CFG		(0x3 << 2)
#define EXYNOS9820_FSYS1_PCIE_LANE0_EN		BIT(12)

/* Lane 0, HS1, Gen2 */
static const u8 exynos9820_pcie_phy_cmn[] = {
	0x01, 0xE1, 0x05, 0x00, 0x88, 0x88, 0x88, 0x0C, 0x61, 0x45, 0x65, 0x24,
	0x33, 0x18, 0xE3, 0xFC, 0xD8, 0x05, 0xE6, 0x80, 0x00, 0x00, 0x00, 0x00,
	0x60, 0x11, 0x00, 0xA0, 0x05, 0x04, 0x18, 0x88, 0xC0, 0xFF, 0x9B, 0x52,
	0x22, 0x30, 0x4F, 0xDC, 0x40, 0x00, 0x00, 0x00, 0x00, 0xFF, 0x00, 0x80,
};

/* Lane 0, Gen2 */
static const u8 exynos9820_pcie_phy_trsv[] = {
	0x31, 0x40, 0x37, 0x99, 0x85, 0x00, 0xC0, 0xFF, 0xFF, 0x3F, 0x8C, 0xC8,
	0x02, 0x01, 0x88, 0x80, 0x06, 0x90, 0x6C, 0x66, 0x09, 0x61, 0x42, 0x44,
	0xC6, 0x50, 0x0A, 0x33, 0x58, 0xE7, 0x20, 0x22, 0x80, 0x38, 0x05, 0x85,
	0x00, 0x00, 0x00, 0x7E, 0x00, 0x00, 0x55, 0x15, 0xAC, 0xAA, 0x3E, 0x00,
	0x00, 0x00, 0x20, 0x3F, 0x00, 0x03, 0x01, 0x00, 0xFF, 0xFF, 0xFF, 0xFF,
	0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x40,
	0x05, 0x85, 0xFF, 0x00, 0x00, 0x00, 0x00, 0x00,
};

struct exynos9820_pcie_phy {
	void __iomem *base;
	void __iomem *pcs;
	struct regmap *pmureg;
	struct regmap *fsysreg;
};

static void exynos9820_pcie_phy_writel(void __iomem *base, u32 val, u32 offset)
{
	writel(val, base + offset);
}

static u32 exynos9820_pcie_phy_readl(void __iomem *base, u32 offset)
{
	return readl(base + offset);
}

static void exynos9820_pcie_phy_update(void __iomem *base, u32 reg, u32 mask,
				       u32 val)
{
	u32 tmp = exynos9820_pcie_phy_readl(base, reg);
	exynos9820_pcie_phy_writel(base, (tmp & ~mask) | (val & mask), reg);
}

static int exynos9820_pcie_phy_init(struct phy *phy)
{
	struct exynos9820_pcie_phy *ep = phy_get_drvdata(phy);

	regmap_set_bits(ep->pmureg, EXYNOS9820_PCIE_PHY_CONTROL,
			EXYNOS9820_PCIE_PHY_ENABLE);
	regmap_set_bits(ep->fsysreg, EXYNOS9820_FSYS1_PCIE_PHY_CTRL0,
			EXYNOS9820_FSYS1_PCIE_PCS_HIGH_SPEED);
	regmap_update_bits(ep->fsysreg, EXYNOS9820_FSYS1_PCIE_PHY_CTRL3,
			   EXYNOS9820_FSYS1_PCIE_PHY_CFG_MASK,
			   EXYNOS9820_FSYS1_PCIE_PHY_CFG);
	regmap_set_bits(ep->fsysreg, EXYNOS9820_FSYS1_PCIE_PHY_CTRL3,
			EXYNOS9820_FSYS1_PCIE_LANE0_EN);

	return 0;
}

static int exynos9820_pcie_phy_exit(struct phy *phy)
{
	struct exynos9820_pcie_phy *ep = phy_get_drvdata(phy);

	regmap_clear_bits(ep->pmureg, EXYNOS9820_PCIE_PHY_CONTROL,
			  EXYNOS9820_PCIE_PHY_ENABLE);

	return 0;
}

static int exynos9820_pcie_phy_power_on(struct phy *phy)
{
	struct exynos9820_pcie_phy *ep = phy_get_drvdata(phy);
	size_t i;

	for (i = 0; i < ARRAY_SIZE(exynos9820_pcie_phy_cmn); i++) {
		exynos9820_pcie_phy_writel(ep->base, exynos9820_pcie_phy_cmn[i],
					   EXYNOS9820_PHY_REG_N(i));
	}

	for (i = 0; i < ARRAY_SIZE(exynos9820_pcie_phy_trsv); i++) {
		exynos9820_pcie_phy_writel(ep->base,
					   exynos9820_pcie_phy_trsv[i],
					   EXYNOS9820_PHY_TRSV_REG_N(i));
	}

	exynos9820_pcie_phy_writel(ep->pcs, 0x70, EXYNOS9820_PCS_TX_LATENCY);
	exynos9820_pcie_phy_writel(ep->pcs, 0x87,
				   EXYNOS9820_PCS_REFCLK_OUT_CTRL0);
	exynos9820_pcie_phy_writel(ep->pcs, 0x50,
				   EXYNOS9820_PCS_REFCLK_OUT_CTRL1);
	exynos9820_pcie_phy_update(ep->pcs, EXYNOS9820_PCS_PRGM_TIMEOUT,
				   BIT(4) | BIT(1), BIT(4));

	return 0;
}

static int exynos9820_pcie_phy_power_off(struct phy *phy)
{
	struct exynos9820_pcie_phy *ep = phy_get_drvdata(phy);

	exynos9820_pcie_phy_update(ep->pcs, EXYNOS9820_PCS_REFCLK_OUT_CTRL0,
				   EXYNOS9820_PCS_REFCLK_OUT_PWRDN0,
				   EXYNOS9820_PCS_REFCLK_OUT_PWRDN0);
	exynos9820_pcie_phy_update(ep->pcs, EXYNOS9820_PCS_REFCLK_OUT_CTRL1,
				   EXYNOS9820_PCS_REFCLK_OUT_PWRDN1,
				   EXYNOS9820_PCS_REFCLK_OUT_PWRDN1);

	return 0;
}

static int exynos9820_pcie_phy_calibrate(struct phy *phy)
{
	struct exynos9820_pcie_phy *ep = phy_get_drvdata(phy);

	/* Reset Clock Data Recovery */
	exynos9820_pcie_phy_update(ep->pcs, EXYNOS9820_PCS_CDR_CTRL,
				   EXYNOS9820_PCS_CDR_RESET_MASK,
				   EXYNOS9820_PCS_CDR_RESET_MASK);
	udelay(20);
	exynos9820_pcie_phy_update(
		ep->pcs, EXYNOS9820_PCS_CDR_CTRL, EXYNOS9820_PCS_CDR_RESET_MASK,
		FIELD_PREP(EXYNOS9820_PCS_CDR_RESET_MASK, 2));
	exynos9820_pcie_phy_update(ep->pcs, EXYNOS9820_PCS_CDR_CTRL,
				   EXYNOS9820_PCS_CDR_RESET_MASK, 0);

	return 0;
}

static const struct phy_ops exynos9820_phy_ops = {
	.init		= exynos9820_pcie_phy_init,
	.exit		= exynos9820_pcie_phy_exit,
	.power_on	= exynos9820_pcie_phy_power_on,
	.power_off	= exynos9820_pcie_phy_power_off,
	.calibrate	= exynos9820_pcie_phy_calibrate,
	.owner		= THIS_MODULE,
};

static const struct of_device_id exynos9820_pcie_phy_match[] = {
	{
		.compatible = "samsung,exynos9820-pcie-phy",
	},
	{},
};

static int exynos9820_pcie_phy_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct exynos9820_pcie_phy *exynos_phy;
	struct phy *generic_phy;
	struct phy_provider *phy_provider;

	exynos_phy = devm_kzalloc(dev, sizeof(*exynos_phy), GFP_KERNEL);
	if (!exynos_phy)
		return -ENOMEM;

	exynos_phy->base = devm_platform_ioremap_resource_byname(pdev, "phy");
	if (IS_ERR(exynos_phy->base))
		return PTR_ERR(exynos_phy->base);

	exynos_phy->pcs = devm_platform_ioremap_resource_byname(pdev, "pcs");
	if (IS_ERR(exynos_phy->pcs))
		return PTR_ERR(exynos_phy->pcs);

	exynos_phy->pmureg = syscon_regmap_lookup_by_phandle(
		dev->of_node, "samsung,pmu-syscon");
	if (IS_ERR(exynos_phy->pmureg))
		return dev_err_probe(dev, PTR_ERR(exynos_phy->pmureg),
				     "PMU regmap lookup failed\n");

	exynos_phy->fsysreg = syscon_regmap_lookup_by_phandle(
		dev->of_node, "samsung,fsys-sysreg");
	if (IS_ERR(exynos_phy->fsysreg))
		return dev_err_probe(dev, PTR_ERR(exynos_phy->fsysreg),
				     "FSYS sysreg regmap lookup failed\n");

	generic_phy = devm_phy_create(dev, dev->of_node, &exynos9820_phy_ops);
	if (IS_ERR(generic_phy))
		return dev_err_probe(dev, PTR_ERR(generic_phy),
				     "failed to create PHY\n");

	phy_set_drvdata(generic_phy, exynos_phy);
	phy_provider = devm_of_phy_provider_register(dev, of_phy_simple_xlate);

	return PTR_ERR_OR_ZERO(phy_provider);
}

static struct platform_driver exynos9820_pcie_phy_driver = {
	.probe	= exynos9820_pcie_phy_probe,
	.driver = {
		.of_match_table	= exynos9820_pcie_phy_match,
		.name		= "exynos9820-pcie-phy",
		.suppress_bind_attrs = true,
	},
};
builtin_platform_driver(exynos9820_pcie_phy_driver);

