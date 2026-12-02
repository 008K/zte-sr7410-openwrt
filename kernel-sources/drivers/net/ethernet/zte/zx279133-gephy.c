// SPDX-License-Identifier: GPL-2.0-only
/*
 * ZTE ZX279133 on-die GEPHY provider for the integrated switch LAN.
 *
 * The SR7410/SR1010 LAN ports are the PHYs of the SoC's built-in switch,
 * reachable on MDIO0 at addresses 10..13. The vendor firmware powers them up
 * through the gephy APB block; the step that actually gates link is clearing
 * BMCR power-down (bit 11). This driver keeps that step and owns the LAN
 * datapath lifetime:
 *
 *   datapath_get -> power up PHYs -> datapath_set_ready(true)
 *                -> set_dsa_active(true)
 *
 * dsa_active is not about DSA here: the IDM RX path drops every LAN frame
 * while that flag is false, so it must be raised before the conduit can
 * receive anything.
 */

#include <linux/delay.h>
#include <linux/mdio.h>
#include <linux/mii.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_mdio.h>
#include <linux/phy.h>
#include <linux/platform_device.h>

#include "zx279133-lan.h"

#define ZX279133_GEPHY_MAX_PORTS	8
#define ZX279133_GEPHY_DEFAULT_FIRST	0x0a
#define ZX279133_GEPHY_DEFAULT_COUNT	4
#define ZX279133_GEPHY_SETTLE_MS	20

struct zx279133_gephy {
	struct zx279133_lan_service *service;
	struct mii_bus *bus;
	struct device *dev;
	unsigned int count;
	u8 addr[ZX279133_GEPHY_MAX_PORTS];
	bool datapath_held;
	bool datapath_ready;
	bool dsa_active;
};

static int zx279133_gephy_power_up(struct zx279133_gephy *priv, u8 addr)
{
	int bmcr;

	bmcr = mdiobus_read(priv->bus, addr, MII_BMCR);
	if (bmcr < 0)
		return bmcr;
	if (!(bmcr & BMCR_PDOWN))
		return 0;

	/* Autoneg stays on so the PHY resolves 10/100/1000 from the copper
	 * side, exactly like the factory enable sequence leaves it.
	 */
	bmcr = (bmcr & ~BMCR_PDOWN) | BMCR_ANENABLE;
	return mdiobus_write(priv->bus, addr, MII_BMCR, bmcr);
}

static int zx279133_gephy_read_addresses(struct zx279133_gephy *priv)
{
	struct device_node *np = priv->dev->of_node;
	u32 addr[ZX279133_GEPHY_MAX_PORTS];
	int n, i;

	n = of_property_count_u32_elems(np, "zte,phy-addresses");
	if (n == -EINVAL) {
		for (i = 0; i < ZX279133_GEPHY_DEFAULT_COUNT; i++)
			priv->addr[i] = ZX279133_GEPHY_DEFAULT_FIRST + i;
		priv->count = ZX279133_GEPHY_DEFAULT_COUNT;
		return 0;
	}
	if (n < 0)
		return n;
	if (!n || n > ZX279133_GEPHY_MAX_PORTS)
		return -EINVAL;
	if (of_property_read_u32_array(np, "zte,phy-addresses", addr, n))
		return -EINVAL;

	for (i = 0; i < n; i++) {
		if (addr[i] > 31)
			return -EINVAL;
		priv->addr[i] = addr[i];
	}
	priv->count = n;
	return 0;
}

static int zx279133_gephy_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *mdio_np;
	struct zx279133_gephy *priv;
	unsigned int i, powered = 0;
	int ret;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;
	priv->dev = dev;

	priv->service = dev_get_drvdata(dev->parent);
	if (!priv->service)
		return dev_err_probe(dev, -EPROBE_DEFER,
				     "NPPT LAN service is not ready\n");
	if (!zx279133_lan_service_valid(priv->service))
		return dev_err_probe(dev, -EINVAL,
				     "incomplete NPPT LAN service\n");

	ret = zx279133_gephy_read_addresses(priv);
	if (ret)
		return dev_err_probe(dev, ret, "invalid PHY address list\n");

	mdio_np = of_parse_phandle(dev->of_node, "zte,mdio-handle", 0);
	if (!mdio_np)
		return dev_err_probe(dev, -ENODEV,
				     "zte,mdio-handle is missing\n");
	priv->bus = of_mdio_find_bus(mdio_np);
	of_node_put(mdio_np);
	if (!priv->bus)
		return dev_err_probe(dev, -EPROBE_DEFER,
				     "MDIO bus is not registered yet\n");

	ret = zx279133_lan_service_datapath_get(priv->service);
	if (ret)
		return dev_err_probe(dev, ret,
				     "failed to acquire shared NPPT/IDM datapath\n");
	priv->datapath_held = true;

	for (i = 0; i < priv->count; i++) {
		ret = zx279133_gephy_power_up(priv, priv->addr[i]);
		if (ret) {
			dev_warn(dev, "PHY %u power-up failed: %d\n",
				 priv->addr[i], ret);
			continue;
		}
		powered++;
	}
	msleep(ZX279133_GEPHY_SETTLE_MS);

	zx279133_lan_service_datapath_set_ready(priv->service, true);
	priv->datapath_ready = true;

	zx279133_lan_service_set_dsa_active(priv->service, true);
	priv->dsa_active = true;

	platform_set_drvdata(pdev, priv);
	dev_info(dev, "LAN datapath enabled, %u/%u GEPHY powered up\n",
		 powered, priv->count);
	return 0;
}

static void zx279133_gephy_remove(struct platform_device *pdev)
{
	struct zx279133_gephy *priv = platform_get_drvdata(pdev);

	if (priv->dsa_active) {
		zx279133_lan_service_set_dsa_active(priv->service, false);
		priv->dsa_active = false;
	}
	if (priv->datapath_ready) {
		zx279133_lan_service_datapath_set_ready(priv->service, false);
		priv->datapath_ready = false;
	}
	synchronize_net();
	if (priv->datapath_held) {
		if (zx279133_lan_service_datapath_quiesce(priv->service))
			dev_warn(&pdev->dev, "LAN datapath did not quiesce\n");
		zx279133_lan_service_datapath_put(priv->service);
		priv->datapath_held = false;
	}
}

static const struct of_device_id zx279133_gephy_of_match[] = {
	{ .compatible = "zte,zx279133-gephy-apb" },
	{ }
};
MODULE_DEVICE_TABLE(of, zx279133_gephy_of_match);

static struct platform_driver zx279133_gephy_driver = {
	.probe = zx279133_gephy_probe,
	.remove = zx279133_gephy_remove,
	.driver = {
		.name = "zx279133-gephy",
		.of_match_table = zx279133_gephy_of_match,
	},
};
module_platform_driver(zx279133_gephy_driver);

MODULE_DESCRIPTION("ZTE ZX279133 integrated switch GEPHY provider");
MODULE_LICENSE("GPL");