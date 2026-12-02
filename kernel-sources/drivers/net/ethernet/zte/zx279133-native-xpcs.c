// SPDX-License-Identifier: GPL-2.0-only
#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/mdio.h>
#include <linux/mii.h>
#include <linux/of_address.h>
#include <linux/pcs/pcs-xpcs.h>
#include <linux/phy.h>
#include <linux/phy/phy.h>
#include <linux/phylink.h>
#include <linux/pm_runtime.h>
#include "zx279133.h"

#define ZX279133_XPCS_VR_MII_DIG_CTRL1	0x8000
#define ZX279133_XPCS_VR_MII_AN_CTRL	0x8001
#define ZX279133_XPCS_VR_MII_LINK_TIMER	0x800a
#define ZX279133_XPCS_VR_XS_PCS_DIG_CTRL1 0x8000
#define ZX279133_XPCS_VR_XS_PCS_XAUI_CTRL 0x8004
#define ZX279133_XPCS_VR_XS_PCS_DIG_STS	0x8010
#define ZX279133_XPCS_MAC_AUTO_SW	BIT(9)
#define ZX279133_XPCS_CL37_TMR_OVR	BIT(3)
#define ZX279133_XPCS_2G5_EN		BIT(2)
#define ZX279133_XPCS_AN_INTR_EN	BIT(0)
#define ZX279133_XPCS_SGMII_LINK_STS	BIT(4)
#define ZX279133_XPCS_PCS_MODE_MASK	GENMASK(2, 1)
#define ZX279133_XPCS_LOW_POWER		BIT(11)
#define ZX279133_XPCS_SPEED_SEL		BIT(13)
#define ZX279133_XPCS_SR_MII_SPEED_MASK (BIT(13) | BIT(6) | BIT(5))
#define ZX279133_XPCS_DUPLEX		BIT(8)
#define ZX279133_XPCS_LINK_TIMER_VALUE	1953
#define ZX279133_XPCS_PSEQ_MASK		GENMASK(4, 2)
#define ZX279133_XPCS_PSEQ_IDLE		0x4

/* Independent XPCS0/Uni SerDes resource lifetime for the native LAN child. */
static bool zx279133_native_xpcs_interface(phy_interface_t interface)
{
	return interface == PHY_INTERFACE_MODE_SGMII ||
	       interface == PHY_INTERFACE_MODE_2500BASEX;
}

static int zx279133_native_xpcs_geometry(struct device_node *node,
				       const char *compatible,
				       resource_size_t start,
				       resource_size_t size)
{
	struct resource resource;
	int ret;

	if (!node || !of_device_is_available(node) ||
	    !of_device_is_compatible(node, compatible))
		return -EINVAL;
	ret = of_address_to_resource(node, 0, &resource);
	if (ret)
		return ret;
	return resource.start == start && resource_size(&resource) == size ?
		0 : -EINVAL;
}

int zx279133_native_xpcs_release(struct zx279133_native_port *port)
{
	struct zx279133_native_xpcs *endpoint = &port->xpcs;

	/* A failed stop keeps the owned power/PM references, never pretends off. */
	if (endpoint->powered || endpoint->initialized || endpoint->runtime_held)
		return -EBUSY;
	if (endpoint->pcs) {
		xpcs_destroy(endpoint->pcs);
		endpoint->pcs = NULL;
	}
	if (endpoint->pcs_link) {
		device_link_del(endpoint->pcs_link);
		endpoint->pcs_link = NULL;
	}
	if (endpoint->phy_link) {
		device_link_del(endpoint->phy_link);
		endpoint->phy_link = NULL;
	}
	if (endpoint->mdiodev) {
		mdio_device_put(endpoint->mdiodev);
		endpoint->mdiodev = NULL;
	}
	if (endpoint->serdes) {
		of_phy_put(endpoint->serdes);
		endpoint->serdes = NULL;
	}
	endpoint->consumer = NULL;
	return 0;
}

int zx279133_native_xpcs_bind(struct zx279133_native_port *port,
			     struct device *consumer)
{
	struct zx279133_native_xpcs *endpoint = &port->xpcs;
	struct device_node *pcs_node = NULL;
	struct of_phandle_args serdes_args;
	u32 width;
	int ret;

	if (port->kind != ZX279133_NATIVE_MAC_XMAC || port->smac != 0 ||
	    port->ppu != 5 || port->spa != 5 || !consumer || !consumer->of_node ||
	    endpoint->consumer || endpoint->pcs || endpoint->serdes || endpoint->fault)
		return -EINVAL;
	ret = device_get_phy_mode(consumer);
	if (ret < 0)
		return ret;
	if (!zx279133_native_xpcs_interface(ret))
		return -EOPNOTSUPP;
	endpoint->interface = ret;
	/* Exactly one zero-cell generic PHY belongs to this child. */
	if (of_count_phandle_with_args(consumer->of_node, "phys", "#phy-cells") != 1 ||
	    of_property_count_strings(consumer->of_node, "phy-names") != 1 ||
	    of_property_match_string(consumer->of_node, "phy-names", "serdes") != 0 ||
	    of_count_phandle_with_args(consumer->of_node, "pcs-handle", NULL) != 1)
		return -EINVAL;
	ret = of_parse_phandle_with_args(consumer->of_node, "phys", "#phy-cells",
					 0, &serdes_args);
	if (ret)
		return ret;
	if (serdes_args.args_count) {
		ret = -EINVAL;
		goto out_nodes;
	}
	ret = zx279133_native_xpcs_geometry(serdes_args.np,
			"zte,zx279133-uni-serdes", 0x16100000, 0x100000);
	if (ret)
		goto out_nodes;
	pcs_node = of_parse_phandle(consumer->of_node, "pcs-handle", 0);
	ret = zx279133_native_xpcs_geometry(pcs_node, "snps,dw-xpcs",
					 0x1a000000, 0x800000);
	if (ret)
		goto out_nodes;
	if (of_property_read_u32(pcs_node, "reg-io-width", &width) || width != 4 ||
	    of_property_match_string(pcs_node, "reg-names", "direct") != 0) {
		ret = -EINVAL;
		goto out_nodes;
	}
	/* of_phy_get owns a PHY/module ref but no implicit stateless link. */
	endpoint->serdes = of_phy_get(consumer->of_node, "serdes");
	if (IS_ERR(endpoint->serdes)) {
		ret = PTR_ERR(endpoint->serdes);
		endpoint->serdes = NULL;
		goto out_nodes;
	}
	if (!endpoint->serdes->dev.parent ||
	    endpoint->serdes->dev.parent->of_node != serdes_args.np) {
		ret = -EINVAL;
		goto out_refs;
	}
	endpoint->mdiodev = fwnode_mdio_find_device(of_fwnode_handle(pcs_node));
	if (!endpoint->mdiodev) {
		ret = -EPROBE_DEFER;
		goto out_refs;
	}
	if (!endpoint->mdiodev->bus || !endpoint->mdiodev->bus->parent ||
	    endpoint->mdiodev->bus->parent->of_node != pcs_node ||
	    endpoint->mdiodev->dev.of_node != pcs_node) {
		ret = -EINVAL;
		goto out_refs;
	}
	endpoint->phy_link = device_link_add(consumer, endpoint->serdes->dev.parent,
					    DL_FLAG_AUTOREMOVE_CONSUMER);
	if (!endpoint->phy_link) {
		ret = -ENOMEM;
		goto out_refs;
	}
	endpoint->pcs_link = device_link_add(consumer, endpoint->mdiodev->bus->parent,
					    DL_FLAG_AUTOREMOVE_CONSUMER);
	if (!endpoint->pcs_link) {
		ret = -ENOMEM;
		goto out_refs;
	}
	endpoint->pcs = xpcs_create_fwnode(of_fwnode_handle(pcs_node));
	if (IS_ERR(endpoint->pcs)) {
		ret = PTR_ERR(endpoint->pcs);
		endpoint->pcs = NULL;
		goto out_refs;
	}
	endpoint->consumer = consumer;
	ret = 0;
	goto out_nodes;
out_refs:
	zx279133_native_xpcs_release(port);
out_nodes:
	of_node_put(pcs_node);
	of_node_put(serdes_args.np);
	return ret;
}

static void zx279133_native_xpcs_fault(struct zx279133_native_port *port, int ret)
{
	struct zx279133_eth *eth = port->eth;

	spin_lock_bh(&eth->tx_lock);
	if (!port->xpcs.fault)
		port->xpcs.fault = ret;
	WRITE_ONCE(port->ready, false);
	WRITE_ONCE(eth->native_faulted, true);
	WRITE_ONCE(eth->tx_stopping, true);
	spin_unlock_bh(&eth->tx_lock);
	/* All producers consult the latch under tx_lock; no runtime clear. */
}

int zx279133_native_xpcs_stop(struct zx279133_native_port *port)
{
	struct zx279133_native_xpcs *endpoint = &port->xpcs;
	int ret;

	if (endpoint->powered) {
		ret = phy_power_off(endpoint->serdes);
		if (ret) {
			zx279133_native_xpcs_fault(port, ret);
			return ret;
		}
		endpoint->powered = false;
	}
	if (endpoint->initialized) {
		ret = phy_exit(endpoint->serdes);
		if (ret) {
			zx279133_native_xpcs_fault(port, ret);
			return ret;
		}
		endpoint->initialized = false;
	}
	if (endpoint->runtime_held) {
		pm_runtime_put(endpoint->mdiodev->bus->parent);
		endpoint->runtime_held = false;
	}
	return 0;
}

static int zx279133_native_xpcs_init(struct zx279133_native_xpcs *endpoint);

int zx279133_native_xpcs_start(struct zx279133_native_port *port,
			      phy_interface_t interface)
{
	struct zx279133_native_xpcs *endpoint = &port->xpcs;
	int ret;

	if (!endpoint->consumer || !endpoint->pcs || !endpoint->serdes ||
	    !endpoint->mdiodev || !zx279133_native_xpcs_interface(interface))
		return -EINVAL;
	if (endpoint->fault || READ_ONCE(port->eth->native_faulted))
		return endpoint->fault ?: -EIO;
	if (endpoint->powered)
		return endpoint->interface == interface ? 0 : -EBUSY;
	if (endpoint->initialized || endpoint->runtime_held)
		return -EBUSY;
	ret = pm_runtime_resume_and_get(endpoint->mdiodev->bus->parent);
	if (ret < 0)
		return ret;
	endpoint->runtime_held = true;
	ret = phy_init(endpoint->serdes);
	if (ret)
		goto fail;
	endpoint->initialized = true;
	ret = phy_set_mode_ext(endpoint->serdes, PHY_MODE_ETHERNET, interface);
	if (ret)
		goto fail;
	/* The OEM xmac_init_by_work_mode() completes XPCS initialization
	 * before its mode callback waits for Uni SerDes CDR. CSR MMIO is
	 * clocked by the runtime reference acquired above; no analog
	 * clock-off reads or TX/RX producers are enabled here.
	 */
	ret = zx279133_native_xpcs_init(endpoint);
	dev_info(endpoint->consumer, "R856_XPCS_PREFLIGHT interface=%d rc=%d\n",
		 interface, ret);
	if (ret)
		goto fail;
	/* OEM ordering: XPCS preflight -> XMAC reset -> Uni SerDes power.
	 * Both callers have stopped admissions and successfully drained this
	 * XMAC0 owner under xmac_lock. Reuse the guarded shared-word pulse;
	 * no outstanding owner or previously asserted reset may be released.
	 */
	ret = zx279133_xmac_port_reset(port->eth, 0);
	dev_info(endpoint->consumer, "R869_XMAC_PREPOWER_RESET index=0 interface=%d rc=%d\n",
		 interface, ret);
	if (ret)
		goto fail;
	ret = phy_power_on(endpoint->serdes);
	if (ret)
		goto fail;
	endpoint->powered = true;
	endpoint->interface = interface;
	return 0;
fail:
	/* Preserve the first error. Cleanup failure retains its owned refs. */
	zx279133_native_xpcs_fault(port, ret);
	zx279133_native_xpcs_stop(port);
	return ret;
}

/* Caller holds xmac_lock; callbacks never acquire datapath_lock. */
static int zx279133_native_xmac_quiesce(struct zx279133_native_port *port)
{
	struct zx279133_eth *eth = port->eth;
	struct net_device *ndev;
	int ret = 0;

	lockdep_assert_held(&eth->xmac_lock);
	if (port->kind != ZX279133_NATIVE_MAC_XMAC || port->smac != 0 ||
	    port->ppu != 5 || port->spa != 5 || port->phy_addr != 1)
		return -EINVAL;
	/* Serialize against the last TX producer's admission/publication. */
	spin_lock_bh(&eth->tx_lock);
	WRITE_ONCE(port->ready, false);
	if (READ_ONCE(eth->native_faulted) ||
	    port->xpcs.fault)
		ret = port->xpcs.fault ?: -EIO;
	spin_unlock_bh(&eth->tx_lock);
	if (ret)
		return ret;

	/* Teardown may unpublish. Hold a real owner reference across the sleep. */
	rcu_read_lock();
	ndev = rcu_dereference(port->ndev);
	if (ndev)
		dev_hold(ndev);
	rcu_read_unlock();
	if (!ndev)
		return -ENODEV;
	if (!zx279133_idm_tx_drain_owner(eth, ndev)) {
		ret = -ETIMEDOUT;
		zx279133_native_xpcs_fault(port, ret);
	}
	dev_put(ndev);
	return ret;
}

static void zx279133_native_xmac_disable_drained(struct zx279133_native_port *port)
{
	lockdep_assert_held(&port->eth->xmac_lock);
	WARN_ON_ONCE(zx279133_xmac_port_set_enabled(port->eth, 0, false));
	writel(0, port->eth->base + 0x342c0);
}

void zx279133_native_xmac_disable(struct zx279133_native_port *port)
{
	/* A timeout is not permission to disable/reset an outstanding owner. */
	if (!zx279133_native_xmac_quiesce(port))
		zx279133_native_xmac_disable_drained(port);
}

int zx279133_native_xmac_init(struct zx279133_native_port *port)
{
	int ret;

	ret = zx279133_native_xmac_quiesce(port);
	if (ret)
		return ret;
	ret = zx279133_native_xpcs_start(port, port->xpcs.interface);
	if (ret)
		return ret;
	zx279133_native_xmac_disable_drained(port);
	return 0;
}



/* Exact existing PCS sequences, parameterized by the independently owned MDIO endpoint. */
static int zx279133_native_xpcs_read(struct zx279133_native_xpcs *endpoint, int devad, int reg)
{
	return mdiodev_c45_read(endpoint->mdiodev, devad, reg);
}
static int zx279133_native_xpcs_write(struct zx279133_native_xpcs *endpoint, int devad, int reg,
			       u16 val)
{
	return mdiodev_c45_write(endpoint->mdiodev, devad, reg, val);
}
static int zx279133_native_xpcs_modify(struct zx279133_native_xpcs *endpoint, int devad, int reg,
				u16 mask, u16 set)
{
	return mdiodev_c45_modify(endpoint->mdiodev, devad, reg, mask, set);
}
static int zx279133_native_xpcs_init(struct zx279133_native_xpcs *endpoint)
{
	int val;
	int ret;

	ret = read_poll_timeout(zx279133_native_xpcs_read, val,
				val < 0 || !(val & BIT(15)), 859, 859 * 400,
				false, endpoint, MDIO_MMD_PCS, MII_BMCR);
	if (ret)
		return ret;
	if (val < 0)
		return val;

	ret = read_poll_timeout(zx279133_native_xpcs_read, val,
				val < 0 || !(val & BIT(15)), 859, 859 * 400,
				false, endpoint, MDIO_MMD_VEND2, MII_BMCR);
	if (ret)
		return ret;
	if (val < 0)
		return val;

	return zx279133_native_xpcs_modify(endpoint, MDIO_MMD_VEND2,
				      ZX279133_XPCS_VR_MII_AN_CTRL,
				      BIT(3) | BIT(8), 0);
}
static int zx279133_native_xpcs_apply_sgmii_vend2(struct zx279133_native_xpcs *endpoint,
					   int duplex)
{
	u32 bmcr = BMCR_ANENABLE | BMCR_SPEED1000;
	int ret;

	if (duplex != DUPLEX_HALF)
		bmcr |= BMCR_FULLDPLX;

	ret = zx279133_native_xpcs_write(endpoint, MDIO_MMD_VEND2,
				  ZX279133_XPCS_VR_MII_AN_CTRL,
				 ZX279133_XPCS_SGMII_LINK_STS |
				 ZX279133_XPCS_AN_INTR_EN |
				 FIELD_PREP(ZX279133_XPCS_PCS_MODE_MASK, 2));
	if (ret)
		return ret;

	ret = zx279133_native_xpcs_write(endpoint, MDIO_MMD_VEND2,
				  ZX279133_XPCS_VR_MII_DIG_CTRL1,
				 0x2000 | ZX279133_XPCS_MAC_AUTO_SW);
	if (ret)
		return ret;

	return zx279133_native_xpcs_write(endpoint, MDIO_MMD_VEND2, MII_BMCR, bmcr);
}
static int zx279133_native_xpcs_sgmii_quirk(struct zx279133_native_xpcs *endpoint)
{
	int val;
	int ret;

	ret = zx279133_native_xpcs_init(endpoint);
	if (ret)
		return ret;

	/* xpcs_exit_sgmii_mode(): clear any previous mode state. */
	ret = zx279133_native_xpcs_modify(endpoint, MDIO_MMD_VEND2, MII_BMCR,
				   BMCR_ANENABLE, 0);
	if (ret)
		return ret;
	ret = zx279133_native_xpcs_modify(endpoint, MDIO_MMD_VEND2,
				   ZX279133_XPCS_VR_MII_AN_CTRL,
				  ZX279133_XPCS_AN_INTR_EN |
				  ZX279133_XPCS_SGMII_LINK_STS, 0);
	if (ret)
		return ret;
	ret = zx279133_native_xpcs_modify(endpoint, MDIO_MMD_VEND2,
				   ZX279133_XPCS_VR_MII_DIG_CTRL1,
				  ZX279133_XPCS_MAC_AUTO_SW |
				  ZX279133_XPCS_2G5_EN, 0);
	if (ret)
		return ret;
	ret = zx279133_native_xpcs_modify(endpoint, MDIO_MMD_PCS,
				   ZX279133_XPCS_VR_XS_PCS_DIG_CTRL1,
				  ZX279133_XPCS_2G5_EN, 0);
	if (ret)
		return ret;

	/* xpcs_1g_mode_conf(xmac, speed=3, duplex=1, pcs_mode=2). */
	ret = zx279133_native_xpcs_write(endpoint, MDIO_MMD_PCS, 7, 1);
	if (ret)
		return ret;
	ret = zx279133_native_xpcs_modify(endpoint, MDIO_MMD_PCS,
				   ZX279133_XPCS_VR_XS_PCS_XAUI_CTRL,
				  BIT(0), 0);
	if (ret)
		return ret;
	ret = zx279133_native_xpcs_modify(endpoint, MDIO_MMD_PMAPMD, MII_BMCR,
				   ZX279133_XPCS_SPEED_SEL, 0);
	if (ret)
		return ret;
	ret = zx279133_native_xpcs_modify(endpoint, MDIO_MMD_PCS, MII_BMCR,
				   ZX279133_XPCS_SPEED_SEL, 0);
	if (ret)
		return ret;
	/* SGMII SerDes stays 1.25G; 10/100/1000 are in-band. Vendor
	 * xpcs_sgmii_mode_conf() always programs SR-MII speed 3 / full.
	 */
	ret = zx279133_native_xpcs_modify(endpoint, MDIO_MMD_VEND2, MII_BMCR,
				   ZX279133_XPCS_SR_MII_SPEED_MASK, BIT(6));
	if (ret)
		return ret;
	ret = zx279133_native_xpcs_modify(endpoint, MDIO_MMD_VEND2, MII_BMCR,
				   ZX279133_XPCS_DUPLEX, ZX279133_XPCS_DUPLEX);
	if (ret)
		return ret;
	ret = zx279133_native_xpcs_modify(endpoint, MDIO_MMD_PCS, MII_BMCR,
				   ZX279133_XPCS_LOW_POWER,
				  ZX279133_XPCS_LOW_POWER);
	if (ret)
		return ret;

	ret = read_poll_timeout(zx279133_native_xpcs_read, val,
				val < 0 ||
				FIELD_GET(ZX279133_XPCS_PSEQ_MASK, val) !=
				ZX279133_XPCS_PSEQ_IDLE,
				859, 859 * 400, false, endpoint, MDIO_MMD_PCS,
				ZX279133_XPCS_VR_XS_PCS_DIG_STS);
	if (ret)
		return ret;
	if (val < 0)
		return val;

	ret = zx279133_native_xpcs_modify(endpoint, MDIO_MMD_PCS, MII_BMCR,
				   ZX279133_XPCS_LOW_POWER, 0);
	if (ret)
		return ret;
	ret = zx279133_native_xpcs_modify(endpoint, MDIO_MMD_VEND2,
				   ZX279133_XPCS_VR_MII_AN_CTRL,
				  ZX279133_XPCS_PCS_MODE_MASK,
				  FIELD_PREP(ZX279133_XPCS_PCS_MODE_MASK, 2));
	if (ret)
		return ret;

	/*
	 * xmac_init_by_work_mode(3) calls xmac_sgmii_conf(..., auto=0).
	 * After 2.5GBASE-X, ANENABLE will not stick; use the vendor
	 * AN-disabled path: PCS mode 2 + SGMII_LINK_STS, no MAC_AUTO_SW.
	 */
	ret = zx279133_native_xpcs_write(endpoint, MDIO_MMD_VEND2,
				  ZX279133_XPCS_VR_MII_AN_CTRL,
				 ZX279133_XPCS_SGMII_LINK_STS |
				 FIELD_PREP(ZX279133_XPCS_PCS_MODE_MASK, 2));
	if (ret)
		return ret;
	ret = zx279133_native_xpcs_write(endpoint, MDIO_MMD_VEND2,
				  ZX279133_XPCS_VR_MII_DIG_CTRL1, 0x2000);
	if (ret)
		return ret;

	return zx279133_native_xpcs_write(endpoint, MDIO_MMD_VEND2, MII_BMCR,
				     BMCR_SPEED1000 | BMCR_FULLDPLX);
}
static int zx279133_native_xpcs_2500basex_quirk(struct zx279133_native_xpcs *endpoint)
{
	int ret;

	ret = zx279133_native_xpcs_init(endpoint);
	if (ret)
		return ret;

	/*
	 * Vendor xpcs_2p5gbase_x_conf(): program PCS type 0xe and pulse
	 * PMA low power. The fixed VEND2 image is the live vendor-Linux
	 * 2.5G state after the mode-3-to-mode-4 transition.
	 */
	ret = zx279133_native_xpcs_write(endpoint, MDIO_MMD_PCS, 7, 0x0e);
	if (ret)
		return ret;
	ret = zx279133_native_xpcs_modify(endpoint, MDIO_MMD_PMAPMD, MII_BMCR,
				   ZX279133_XPCS_SPEED_SEL, 0);
	if (ret)
		return ret;
	ret = zx279133_native_xpcs_modify(endpoint, MDIO_MMD_PMAPMD, MII_BMCR,
				   ZX279133_XPCS_LOW_POWER,
				  ZX279133_XPCS_LOW_POWER);
	if (ret)
		return ret;
	usleep_range(859, 959);
	ret = zx279133_native_xpcs_modify(endpoint, MDIO_MMD_PMAPMD, MII_BMCR,
				   ZX279133_XPCS_LOW_POWER, 0);
	if (ret)
		return ret;

	ret = zx279133_native_xpcs_modify(endpoint, MDIO_MMD_VEND2, MII_BMCR,
				   BMCR_ANENABLE | BMCR_SPEED1000 | BMCR_SPEED100 |
				  BMCR_FULLDPLX,
				  BMCR_SPEED1000 | BMCR_FULLDPLX);
	if (ret)
		return ret;
	ret = zx279133_native_xpcs_modify(endpoint, MDIO_MMD_VEND2,
				   ZX279133_XPCS_VR_MII_DIG_CTRL1,
				  ZX279133_XPCS_MAC_AUTO_SW |
				  ZX279133_XPCS_2G5_EN | BIT(13), BIT(13));
	if (ret)
		return ret;

	return zx279133_native_xpcs_modify(endpoint, MDIO_MMD_VEND2,
				      ZX279133_XPCS_VR_MII_AN_CTRL,
				      ZX279133_XPCS_AN_INTR_EN |
				      ZX279133_XPCS_SGMII_LINK_STS |
				      ZX279133_XPCS_PCS_MODE_MASK,
				      FIELD_PREP(ZX279133_XPCS_PCS_MODE_MASK, 2));
}
static int zx279133_native_xpcs_set_bypass(struct zx279133_native_xpcs *endpoint, bool enabled)
{
	int value;

	value = zx279133_native_xpcs_read(endpoint, MDIO_MMD_PCS, ZX279133_XPCS_BYPASS_REG);
	if (value < 0)
		return value;

	if (enabled)
		value |= ZX279133_XPCS_BYPASS_EN;
	else
		value &= ~ZX279133_XPCS_BYPASS_EN;

	return zx279133_native_xpcs_write(endpoint, MDIO_MMD_PCS,
				     ZX279133_XPCS_BYPASS_REG, value);
}
static struct phylink_pcs *
zx279133_native_xmac_select_pcs(struct phylink_config *config,
				 phy_interface_t interface)
{
	struct zx279133_native_port *port = container_of(config,
					struct zx279133_native_port, config);

	if (!zx279133_native_xpcs_interface(interface) || !port->xpcs.pcs)
		return ERR_PTR(-EOPNOTSUPP);
	return xpcs_to_phylink_pcs(port->xpcs.pcs);
}

static int zx279133_native_xmac_prepare(struct phylink_config *config,
				       unsigned int mode,
				       phy_interface_t interface)
{
	struct zx279133_native_port *port = container_of(config,
					struct zx279133_native_port, config);
	struct zx279133_eth *eth = port->eth;
	int ret = 0;

	if (!zx279133_native_xpcs_interface(interface))
		return -EOPNOTSUPP;
	mutex_lock(&eth->xmac_lock);
	if (!READ_ONCE(eth->hardware_prepared) || !READ_ONCE(port->active))
		goto out;
	if (READ_ONCE(eth->native_faulted) || port->xpcs.fault) {
		ret = port->xpcs.fault ?: -EIO;
		goto out;
	}
	if (port->xpcs.powered && port->xpcs.interface == interface)
		goto out;
	ret = zx279133_native_xmac_quiesce(port);
	if (ret)
		goto out;
	zx279133_native_xmac_disable_drained(port);
	ret = zx279133_native_xpcs_stop(port);
	if (!ret)
		ret = zx279133_native_xpcs_start(port, interface);
out:
	mutex_unlock(&eth->xmac_lock);
	return ret;
}

static void zx279133_native_xmac_config(struct phylink_config *config,
		unsigned int mode, const struct phylink_link_state *state)
{
	/* All mode/rate errors are returned by mac_prepare and mac_finish. */
}

static int zx279133_native_xmac_finish(struct phylink_config *config,
				      unsigned int mode,
				      phy_interface_t interface)
{
	struct zx279133_native_port *port = container_of(config,
					struct zx279133_native_port, config);
	int ret = 0;

	mutex_lock(&port->eth->xmac_lock);
	if (!READ_ONCE(port->active) || !READ_ONCE(port->eth->hardware_prepared))
		goto out;
	if (!zx279133_native_xpcs_interface(interface) ||
	    port->xpcs.interface != interface || !port->xpcs.powered ||
	    !port->xpcs.runtime_held || READ_ONCE(port->eth->native_faulted)) {
		ret = -EIO;
		goto out;
	}
	ret = zx279133_native_xpcs_set_bypass(&port->xpcs, true);
	if (ret)
		zx279133_native_xpcs_fault(port, ret);
out:
	mutex_unlock(&port->eth->xmac_lock);
	return ret;
}

static void zx279133_native_xmac_down(struct phylink_config *config,
				    unsigned int mode,
				    phy_interface_t interface)
{
	struct zx279133_native_port *port = container_of(config,
					struct zx279133_native_port, config);

	mutex_lock(&port->eth->xmac_lock);
	if (READ_ONCE(port->eth->hardware_prepared))
		zx279133_native_xmac_disable(port);
	mutex_unlock(&port->eth->xmac_lock);
}

static int zx279133_native_xmac_link_init(struct zx279133_native_port *port,
					int speed, int duplex)
{
	struct zx279133_eth *eth = port->eth;
	struct zx279133_native_xpcs *endpoint = &port->xpcs;
	u32 code;
	int ret;

	if (duplex != DUPLEX_FULL)
		return -EOPNOTSUPP;
	if (endpoint->interface == PHY_INTERFACE_MODE_SGMII) {
		if (speed == SPEED_10)
			code = 7;
		else if (speed == SPEED_100)
			code = 4;
		else if (speed == SPEED_1000)
			code = 3;
		else
			return -EOPNOTSUPP;
	} else if (endpoint->interface == PHY_INTERFACE_MODE_2500BASEX &&
		   speed == SPEED_2500) {
		code = 6;
	} else {
		return -EOPNOTSUPP;
	}
	ret = zx279133_native_xmac_quiesce(port);
	if (ret)
		return ret;
	zx279133_native_xmac_disable_drained(port);
	if (endpoint->interface == PHY_INTERFACE_MODE_2500BASEX) {
		ret = zx279133_native_xpcs_init(endpoint);
		if (ret)
			return ret;
	}
	ret = zx279133_xmac_port_reset(eth, 0);
	if (ret)
		return ret;
	if (endpoint->interface == PHY_INTERFACE_MODE_SGMII)
		ret = zx279133_native_xpcs_sgmii_quirk(endpoint);
	else
		ret = zx279133_native_xpcs_2500basex_quirk(endpoint);
	if (ret)
		return ret;
	ret = zx279133_native_xpcs_set_bypass(endpoint, true);
	if (ret)
		return ret;
	ret = zx279133_xmac_port_program(eth, 0, code, duplex);
	if (ret)
		return ret;
	ret = zx279133_xmac_port_publish(eth, 0, duplex);
	if (ret)
		return ret;
	ret = zx279133_xmac_port_set_enabled(eth, 0, true);
	if (ret)
		return ret;
	if (endpoint->interface == PHY_INTERFACE_MODE_SGMII)
		return zx279133_native_xpcs_apply_sgmii_vend2(endpoint, duplex);
	return 0;
}

static void zx279133_native_xmac_up(struct phylink_config *config,
		struct phy_device *phy, unsigned int mode, phy_interface_t interface,
		int speed, int duplex, bool tx_pause, bool rx_pause)
{
	struct zx279133_native_port *port = container_of(config,
					struct zx279133_native_port, config);
	struct zx279133_eth *eth = port->eth;
	int ret;

	mutex_lock(&eth->xmac_lock);
	if (READ_ONCE(eth->native_faulted) || !READ_ONCE(eth->hardware_prepared) ||
	    !READ_ONCE(port->active) || !phy || !phy->link || !port->xpcs.powered ||
	    !port->xpcs.runtime_held || port->xpcs.interface != interface)
		goto out;
	ret = zx279133_native_xmac_link_init(port, speed, duplex);
	if (!ret)
		ret = zx279133_xmac_port_set_pause(eth, 0, tx_pause, rx_pause);
	if (ret) {
		zx279133_native_xmac_disable(port);
		zx279133_native_xpcs_fault(port, ret);
		dev_err(eth->dev, "native XMAC0 link initialization failed: %d\n", ret);
		goto out;
	}
	spin_lock_bh(&eth->tx_lock);
	if (!READ_ONCE(eth->native_faulted) && !READ_ONCE(eth->tx_stopping) &&
	    READ_ONCE(port->active))
		WRITE_ONCE(port->ready, true);
	spin_unlock_bh(&eth->tx_lock);
	dev_info(eth->dev, "native XMAC0 PPU5 SPA5: %d Mbps full\n", speed);
out:
	mutex_unlock(&eth->xmac_lock);
}

const struct phylink_mac_ops zx279133_native_xmac_ops = {
	.mac_select_pcs = zx279133_native_xmac_select_pcs,
	.mac_prepare = zx279133_native_xmac_prepare,
	.mac_config = zx279133_native_xmac_config,
	.mac_finish = zx279133_native_xmac_finish,
	.mac_link_down = zx279133_native_xmac_down,
	.mac_link_up = zx279133_native_xmac_up,
};
