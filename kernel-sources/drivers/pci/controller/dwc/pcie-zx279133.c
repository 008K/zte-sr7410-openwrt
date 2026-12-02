// SPDX-License-Identifier: GPL-2.0-only
/* SR7410 two-x1 host with external fixed-vector MSI parent. Lab opt-in only. */
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/iopoll.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/msi.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/reset.h>
#include "pcie-designware.h"
#include "zx279133-two-x1-phy.h"
#include "zx279133-pcie-shared.h"
#include "zx279133-msi-parent.h"

struct zx279133_pcie {
	struct dw_pcie pci;
	void __iomem *csr;
	struct zx279133_pcie_shared *shared;
	struct zx279133_msi_parent *msi;
	struct device_node *msi_node;
	unsigned int domain;
	bool shared_held;
	void __iomem *irq_mode;

	bool link_started;

};

static struct zx279133_pcie *to_zx(struct dw_pcie *pci)
{
	return container_of(pci, struct zx279133_pcie, pci);
}

static int zx279133_host_init(struct dw_pcie_rp *pp)
{
	struct dw_pcie *pci = to_dw_pcie_from_pp(pp);
	struct zx279133_pcie *zx = to_zx(pci);
	int ret;

	ret = zx279133_pcie_domain_allowed(zx->shared, zx->domain);
	if (ret)
		return ret;
	ret = zx279133_pcie_shared_get(zx->shared, zx->csr);
	if (ret)
		return ret;
	zx->shared_held = true;
	ret = zx279133_phy_wait_x1(zx->csr);
	if (ret)
		goto shared_put;
	/* Generic DWC setup uses DT num-lanes=1. Do not force x2 DBI images. */
	/* A new host must not inherit the vendor's enabled MSI receiver. */
	dw_pcie_writel_dbi(pci, PCIE_MSI_INTR0_ENABLE, 0);
	dw_pcie_writel_dbi(pci, PCIE_MSI_INTR0_MASK, ~0U);
	return 0;

shared_put:
	zx279133_pcie_shared_put(zx->shared);
	zx->shared_held = false;
	return ret;
}

static bool zx279133_link_up(struct dw_pcie *pci)
{
	/* Force post-setup quirks even if firmware left a stale link-up bit. */
	return to_zx(pci)->link_started &&
	       !!(readl(to_zx(pci)->csr + 0x1100) & BIT(0));
}

/* No shared PHY/reset operation: a sibling domain may already be live.
 * This bounds repeated safe CSR reads, not a non-responding MMIO bus access.
 */
static int zx279133_failed_link_cleanup(struct zx279133_pcie *zx)
{
 struct dw_pcie *pci = &zx->pci;
 u32 status, link_status, enable, mask;
 int ret, link_ret;

 zx->link_started = false;
 /* Stop new MSI dispatch locally, without W1C-erasing failure evidence. */
 dw_pcie_writel_dbi(pci, 0x82c, ~0U);
 dw_pcie_writel_dbi(pci, 0x828, 0);
 mask = dw_pcie_readl_dbi(pci, 0x82c);
 enable = dw_pcie_readl_dbi(pci, 0x828);
 writel(readl(zx->csr + 0x1008) & ~BIT(11), zx->csr + 0x1008);
 ret = readl_poll_timeout(zx->csr + 0x1008, status,
                          !(status & BIT(11)), 10, 10000);
 link_ret = readl_poll_timeout(zx->csr + 0x1100, link_status,
                               !(link_status & BIT(0)), 100, 100000);
 if (enable || mask != ~0U || ret || link_ret) {
  dev_err(pci->dev,
          "PCIe%u failed cleanup: msi_enable=%#x mask=%#x csr=%#x link=%#x rc=%d/%d; cleanup incomplete\n",
          zx->domain, enable, mask, status, link_status, ret, link_ret);
  return ret ? ret : (link_ret ? link_ret : -EIO);
 }
 dev_info(pci->dev,
          "PCIe%u failure cleanup: MSI masked/disabled, LTSSM enable cleared; DMA quiescence unproven\n",
          zx->domain);
 return 0;
}

static int zx279133_start_link(struct dw_pcie *pci)
{
	struct zx279133_pcie *zx = to_zx(pci);
	u32 status;
	int ret;

	ret = zx279133_pcie_domain_allowed(zx->shared, zx->domain);
	if (ret)
		return ret;
	dw_pcie_dbi_ro_wr_en(pci);
	dw_pcie_writel_dbi(pci, 0x890, dw_pcie_readl_dbi(pci, 0x890) & ~BIT(16));
	msleep(10);
	dw_pcie_writel_dbi(pci, 0x154, 0xff52ff52);
	dw_pcie_writel_dbi(pci, 0x8c4, dw_pcie_readl_dbi(pci, 0x8c4) & ~0xff);
	msleep(100);
	dw_pcie_dbi_ro_wr_dis(pci);
	writel(readl(zx->csr + 0x1008) | BIT(11), zx->csr + 0x1008);
	msleep(200);
	ret = zx279133_irq_mode_type8(zx->irq_mode, zx->domain);
	if (ret)
		goto failed_link;
	if (!zx->msi) {
		ret = -ENODEV;
		goto failed_link;
	}
	zx279133_msi_enable_receiver(zx->msi,
		zx279133_pcie_vector_slave(zx->shared, zx->domain));
	msleep(100);
	ret = readl_poll_timeout(zx->csr + 0x1100, status,
				 status & BIT(0), 20000, 4000000);
	if (ret) {
		dev_err(pci->dev, "PCIe%u link did not come up\n", zx->domain);
		goto failed_link;
	}
	/* PCIe Base Spec 6.6.1: wait >=100ms after >5GT/s Link Active before Config Read */
	msleep(150);
	zx->link_started = true;
	return 0;
failed_link:
	/* Keep the first failure errno; cleanup failure is separately logged. */
	zx279133_failed_link_cleanup(zx);
	zx279133_pcie_domain_failed(zx->shared, zx->domain);
	dev_err(pci->dev, "PCIe%u post-LTSSM failure latched; domain retry prohibited until fresh cold-entry\n", zx->domain);
	return ret;
}

static void zx279133_stop_link(struct dw_pcie *pci)
{
	struct zx279133_pcie *zx = to_zx(pci);

	zx->link_started = false;
	/* Inverse of the observed enable operation; electrical stop behavior
	 * is unverified. This is not a vendor DMA shutdown protocol.
	 */
	writel(readl(zx->csr + 0x1008) & ~BIT(11), zx->csr + 0x1008);
}

static void zx279133_host_deinit(struct dw_pcie_rp *pp)
{
	struct zx279133_pcie *zx = to_zx(to_dw_pcie_from_pp(pp));

	if (zx->msi) {
		zx279133_msi_destroy(zx->msi);
		zx->msi = NULL;
	}
	if (zx->shared_held) {
		zx279133_pcie_shared_put(zx->shared);
		zx->shared_held = false;
	}
}

static int zx279133_external_msi_init(struct dw_pcie_rp *pp)
{
	struct zx279133_pcie *zx = to_zx(to_dw_pcie_from_pp(pp));
	struct zx279133_msi_parent *msi;

	msi = zx279133_msi_create(zx->msi_node, zx->pci.dbi_base,
				 0x10e00000 + 4 * zx->domain);
	if (IS_ERR(msi))
		return PTR_ERR(msi);
	zx->msi = msi;
	return 0;
}

static const struct dw_pcie_ops zx279133_ops = {
	.link_up = zx279133_link_up,
	.start_link = zx279133_start_link,
	.stop_link = zx279133_stop_link,
};

static const struct dw_pcie_host_ops zx279133_host_ops = {
	.init = zx279133_host_init,
	.deinit = zx279133_host_deinit,
	.msi_init = zx279133_external_msi_init,
};

static int zx279133_pcie_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct zx279133_pcie *zx;
	u32 lanes, domain;
	int ret;
	struct resource *res;

	if (!pci_msi_enabled())
		return dev_err_probe(dev, -ENODEV, "SR7410 host requires MSI (remove pci=nomsi)\n");
	if (of_property_read_u32(dev->of_node, "num-lanes", &lanes) || lanes != 1 ||
	    of_property_read_u32(dev->of_node, "linux,pci-domain", &domain) || domain > 1)
		return dev_err_probe(dev, -EINVAL, "two-x1 requires domain 0 or 1 and num-lanes=1\n");
	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "csr");
	if (!res || res->start != 0x15200000 + domain * 0x2000 ||
	    resource_size(res) != 0x2000)
		return -EINVAL;
	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "dbi");
	if (!res || res->start != 0x1f000000 + domain * 0x400000 ||
	    resource_size(res) != 0x400000)
		return -EINVAL;
	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "config");
	if (!res || res->start != 0x2f800000 + domain * 0x10000000 ||
	    resource_size(res) != 0x800000)
		return -EINVAL;
	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "irq-mode");
	if (!res || res->start != 0x600060 + domain * 0xc ||
	    resource_size(res) != 0x4)
		return -EINVAL;
	zx = devm_kzalloc(dev, sizeof(*zx), GFP_KERNEL);
	if (!zx)
		return -ENOMEM;
	zx->domain = domain;
	zx->pci.dev = dev;
	zx->pci.ops = &zx279133_ops;
	zx->pci.pp.ops = &zx279133_host_ops;
	zx->csr = devm_platform_ioremap_resource_byname(pdev, "csr");
	if (IS_ERR(zx->csr))
		return PTR_ERR(zx->csr);
	zx->irq_mode = devm_platform_ioremap_resource_byname(pdev, "irq-mode");
	if (IS_ERR(zx->irq_mode))
		return PTR_ERR(zx->irq_mode);
	zx->shared = zx279133_pcie_shared_find(dev);
	if (IS_ERR(zx->shared))
		return dev_err_probe(dev, PTR_ERR(zx->shared), "shared PCIe owner unavailable\n");
	zx->msi_node = of_parse_phandle(dev->of_node, "msi-parent", 0);
	if (!zx->msi_node)
		return -EINVAL;
	platform_set_drvdata(pdev, zx);
	ret = dw_pcie_host_init(&zx->pci.pp);
	of_node_put(zx->msi_node);
	zx->msi_node = NULL;
	if (!ret && zx->pci.pp.bridge && zx->pci.pp.bridge->bus) {
		struct pci_bus *root_bus = zx->pci.pp.bridge->bus;
		struct pci_bus *child = NULL;
		struct pci_dev *rp = NULL, *ep = NULL;
		int attempt;
		for (attempt = 0; attempt < 2; attempt++) {
			child = list_first_entry_or_null(&root_bus->children, struct pci_bus, node);
			if (child && !list_empty(&child->devices))
				break;
			dev_info(dev, "PCIe%u endpoint not ready on initial scan, rescanning (%d/2)\n", zx->domain, attempt + 1);
			msleep(250);
			pci_lock_rescan_remove();
			pci_rescan_bus(root_bus);
			pci_unlock_rescan_remove();
		}
		child = list_first_entry_or_null(&root_bus->children, struct pci_bus, node);
		rp = list_first_entry_or_null(&root_bus->devices, struct pci_dev, bus_list);
		if (child)
			ep = list_first_entry_or_null(&child->devices, struct pci_dev, bus_list);
		if (rp && ep && pci_is_pcie(rp) && pci_is_pcie(ep)) {
			int mps = min(128 << rp->pcie_mpss, 128 << ep->pcie_mpss);
			if (mps >= 256) {
				pcie_set_mps(rp, 256);
				pcie_set_mps(ep, 256);
				pcie_set_readrq(ep, 512);
				dev_info(dev, "PCIe%u tuned MPS=%d MRRS=%d\n", zx->domain, pcie_get_mps(ep), pcie_get_readrq(ep));
			}
		}
	}
	return ret;
}

static const struct of_device_id zx279133_pcie_of_match[] = {
	{ .compatible = "zte,sr7410-pcie-x1-msi" },
	{ }
};

static struct platform_driver zx279133_pcie_driver = {
	.probe = zx279133_pcie_probe,
	.driver = {
		.name = "zx279133-pcie",
		.of_match_table = zx279133_pcie_of_match,
		.suppress_bind_attrs = true,
	},
};
builtin_platform_driver(zx279133_pcie_driver);
MODULE_DESCRIPTION("SR7410 two-x1 PCIe MSI host controller");
MODULE_LICENSE("GPL");
