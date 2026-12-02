// SPDX-License-Identifier: GPL-2.0-only
/* One hardware owner for the two-x1 PHY, global reset and common clocks. */
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pinctrl/consumer.h>
#include <linux/reset.h>
#include "zx279133-pcie-shared.h"
#include "zx279133-two-x1-phy.h"

struct zx279133_pcie_shared {
	struct device *dev;
	void __iomem *phy;
	void __iomem *sys;
	struct reset_control *reset;
	struct pinctrl *pinctrl;
	struct pinctrl_state *pins;
	struct clk_bulk_data clocks[2];
	struct mutex lock;
	unsigned int users;
	bool initialized;
	int init_error;
	u8 failed_domains;
};

struct zx279133_pcie_shared *zx279133_pcie_shared_find(struct device *dev)
{
	struct device_node *np;
	struct platform_device *pdev;
	struct zx279133_pcie_shared *s;

	np = of_parse_phandle(dev->of_node, "zte,shared-owner", 0);
	if (!np)
		return ERR_PTR(-EINVAL);
	if (!of_device_is_compatible(np, "zte,zx279133-pcie-two-x1-owner")) {
		of_node_put(np);
		return ERR_PTR(-EINVAL);
	}
	pdev = of_find_device_by_node(np);
	of_node_put(np);
	if (!pdev)
		return ERR_PTR(-EPROBE_DEFER);
	s = platform_get_drvdata(pdev);
	if (s && !device_link_add(dev, &pdev->dev, DL_FLAG_AUTOREMOVE_CONSUMER))
		s = ERR_PTR(-ENOMEM);
	put_device(&pdev->dev);
	return s ? s : ERR_PTR(-EPROBE_DEFER);
}

/* Boot-lifetime latch lives in the supplier, not the failed host instance.
 * No runtime clear: a fresh reviewed cold-entry is needed for this domain.
 */
int zx279133_pcie_domain_allowed(struct zx279133_pcie_shared *s, unsigned int domain)
{
 int ret;
 if (domain > 1)
  return -EINVAL;
 mutex_lock(&s->lock);
 ret = s->init_error ?: (s->failed_domains & BIT(domain) ? -EIO : 0);
 mutex_unlock(&s->lock);
 return ret;
}

void zx279133_pcie_domain_failed(struct zx279133_pcie_shared *s, unsigned int domain)
{
 if (WARN_ON(domain > 1))
  return;
 mutex_lock(&s->lock);
 s->failed_domains |= BIT(domain);
 mutex_unlock(&s->lock);
}

int zx279133_pcie_shared_get(struct zx279133_pcie_shared *s, void __iomem *csr)
{
	int ret = 0;
	u32 a, b;

	mutex_lock(&s->lock);
	/* A failed supplier operation may have partially changed shared hardware.
	 * Neither host may repeat it until a fresh reviewed cold entry.
	 */
	if (s->init_error) {
		ret = s->init_error;
		goto out;
	}
	if (s->initialized) {
		s->users++;
		goto out;
	}
	/* Non-default state: driver core must not mux before the DMA gate. */
	ret = pinctrl_select_state(s->pinctrl, s->pins);
	if (ret)
		goto latch;
	ret = clk_bulk_prepare_enable(ARRAY_SIZE(s->clocks), s->clocks);
	if (ret)
		goto latch;
	a = readl(s->sys + 0x40);
	b = readl(s->sys + 0x48);
	writel(a & ~BIT(0), s->sys + 0x40);
	writel(b & ~BIT(0), s->sys + 0x48);
	/* Hold PERST# low long enough for cold-boot QCN6224 reset */
	msleep(20);
	ret = reset_control_assert(s->reset);
	if (ret)
		goto restore;
	udelay(500);
	ret = reset_control_deassert(s->reset);
	if (ret)
		goto restore;
	udelay(500);
	zx279133_phy_program_two_x1(s->phy);
	ret = zx279133_phy_wait_x1(csr);
	if (ret)
		goto restore;
	writel(a | BIT(0), s->sys + 0x40);
	writel(b | BIT(0), s->sys + 0x48);
	/* PCIe Electromechanical Spec T_PVPERL >= 100ms after PERST# deassert */
	msleep(100);
	s->initialized = true;
	s->users = 1;
	goto out;
restore:
	writel(a, s->sys + 0x40);
	writel(b, s->sys + 0x48);
	clk_bulk_disable_unprepare(ARRAY_SIZE(s->clocks), s->clocks);
latch:
	s->init_error = ret;
out:
	mutex_unlock(&s->lock);
	return ret;
}

void zx279133_pcie_shared_put(struct zx279133_pcie_shared *s)
{
	mutex_lock(&s->lock);
	if (WARN_ON(!s->users))
		goto out;
	s->users--;
	/* The PHY cannot be reset/reprogrammed while either domain has a link.
	 * Keep its initialized clock/reset state even after a failed host probe;
	 * no speculative inverse hardware sequence is executed here.
	 */
out:
	mutex_unlock(&s->lock);
}

void __iomem *zx279133_pcie_vector_slave(struct zx279133_pcie_shared *s,
					unsigned int domain)
{
	return domain < 2 ? s->sys + 4 * domain : NULL;
}

static int zx279133_shared_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct zx279133_pcie_shared *s;
	int ret;
	struct resource *res;

	/* DT is disabled by default; inherited DMA/power must be verified first. */
	if (!of_property_read_bool(dev->of_node, "zte,allow-sr7410-lab-init") ||
	    !of_property_read_bool(dev->of_node, "zte,vendor-dma-quiesced"))
		return dev_err_probe(dev, -EPERM, "PCIe lab initialization gate is closed\n");
	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "phy");
	if (!res || res->start != 0x15204000 || resource_size(res) != 0x1000)
		return -EINVAL;
	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "sys");
	if (!res || res->start != 0x10e00000 || resource_size(res) != 0x50)
		return -EINVAL;
	s = devm_kzalloc(dev, sizeof(*s), GFP_KERNEL);
	if (!s)
		return -ENOMEM;
	s->dev = dev;
	mutex_init(&s->lock);
	s->phy = devm_platform_ioremap_resource_byname(pdev, "phy");
	if (IS_ERR(s->phy))
		return PTR_ERR(s->phy);
	s->sys = devm_platform_ioremap_resource_byname(pdev, "sys");
	if (IS_ERR(s->sys))
		return PTR_ERR(s->sys);
	s->pinctrl = devm_pinctrl_get(dev);
	if (IS_ERR(s->pinctrl))
		return PTR_ERR(s->pinctrl);
	s->pins = pinctrl_lookup_state(s->pinctrl, "lab");
	if (IS_ERR(s->pins))
		return PTR_ERR(s->pins);
	s->reset = devm_reset_control_get_exclusive(dev, "core");
	if (IS_ERR(s->reset))
		return PTR_ERR(s->reset);
	s->clocks[0].id = "pclk";
	s->clocks[1].id = "cci";
	ret = devm_clk_bulk_get(dev, ARRAY_SIZE(s->clocks), s->clocks);
	if (ret)
		return ret;
	platform_set_drvdata(pdev, s);
	return 0;
}

static const struct of_device_id zx279133_shared_match[] = {
	{ .compatible = "zte,zx279133-pcie-two-x1-owner" }, { }
};
static struct platform_driver zx279133_shared_driver = {
	.probe = zx279133_shared_probe,
	.driver = { .name = "zx279133-pcie-shared", .of_match_table = zx279133_shared_match,
		.suppress_bind_attrs = true },
};
builtin_platform_driver(zx279133_shared_driver);
