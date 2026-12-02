// SPDX-License-Identifier: GPL-2.0-only

#include <linux/bitfield.h>
#include <linux/filter.h>
#include <linux/dma-mapping.h>
#include <linux/etherdevice.h>
#include <linux/ethtool.h>
#include <linux/if_vlan.h>
#include <linux/io.h>
#include <linux/ip.h>
#include <linux/netdevice.h>
#include <linux/of.h>
#include <linux/of_mdio.h>
#include <linux/phy.h>
#include <linux/phylink.h>
#include <linux/pm_runtime.h>
#include <linux/rtnetlink.h>
#include <linux/skbuff.h>
#include <linux/tcp.h>

#include <net/page_pool/helpers.h>
#include <net/xdp.h>
#include <net/xdp_sock_drv.h>

#include "zx279133.h"
#include "zx279133-lan.h"

static struct zx279133_native_port *zx279133_native_find_port(struct zx279133_eth *eth, struct net_device *ndev);

static bool zx279133_native_route_admitted(struct zx279133_eth *eth,
					struct zx279133_native_port *port)
{
	unsigned int slot;

	return port && !zx279133_native_route_slot(port->kind, port->smac,
						 port->ppu, port->spa, &slot) &&
	       port == &eth->native_ports[slot] &&
	       (eth->native_required_mask & BIT(slot));
}

static int zx279133_native_topology_ready(struct zx279133_eth *eth)
{
	unsigned int registered = 0, connected = 0, i;

	for (i = 0; i < ZX279133_NATIVE_PORTS; i++) {
		struct zx279133_native_port *port = &eth->native_ports[i];

		if (!rcu_access_pointer(port->ndev))
			continue;
		if (!zx279133_native_route_admitted(eth, port))
			return -EINVAL;
		registered |= BIT(i);
		if (port->phylink)
			connected |= BIT(i);
	}
	return zx279133_native_required_ready(eth->native_required_mask,
					     registered, connected);
}

static void zx279133_native_queues(struct zx279133_eth *eth, bool wake);
static int zx279133_native_reinit(struct zx279133_eth *eth);
static void zx279133_native_links(struct zx279133_eth *eth, bool start);
static void zx279133_native_device_state(struct zx279133_eth *eth, bool attach);
static int zx279133_native_setup(struct zx279133_eth *eth, struct net_device *ndev);
static int zx279133_native_open(struct zx279133_eth *eth, struct net_device *ndev);
static int zx279133_native_stop(struct zx279133_eth *eth, struct net_device *ndev);
static void zx279133_native_teardown(struct zx279133_eth *eth, struct net_device *ndev);

static int zx279133_shared_idm_prepare(struct zx279133_eth *eth)
{
	int ret;

	if (eth->native_four_uni && READ_ONCE(eth->native_faulted))
		return -EIO;

	ret = zx279133_idm_tx_prepare(eth);
	if (ret)
		return ret;
	eth->tx_stopping = false;

	ret = zx279133_idm_rx_prepare(eth);
	if (ret) {
		zx279133_idm_tx_release(eth, true);
		return ret;
	}

	page_pool_enable_direct_recycling(eth->rx_page_pool, &eth->napi);
	page_pool_enable_direct_recycling(eth->lan_rx_page_pool, &eth->lan_napi);
	napi_enable(&eth->lan_napi);
	napi_enable(&eth->napi);
	WRITE_ONCE(eth->napi_enabled, true);

	return 0;
}

static void zx279133_shared_idm_abort(struct zx279133_eth *eth)
{
	if (eth->native_four_uni && READ_ONCE(eth->native_faulted))
		return;
	napi_disable(&eth->lan_napi);
	napi_disable(&eth->napi);
	WRITE_ONCE(eth->napi_enabled, false);
	page_pool_disable_direct_recycling(eth->rx_page_pool);
	page_pool_disable_direct_recycling(eth->lan_rx_page_pool);
	zx279133_idm_rx_release(eth);
	zx279133_idm_tx_release(eth, true);
}

static void zx279133_shared_rx_start(struct zx279133_eth *eth)
{
	spin_lock_irq(&eth->irq_lock);
	WRITE_ONCE(eth->rx_running, true);
	spin_unlock_irq(&eth->irq_lock);
	enable_irq(eth->irqs[1]);
	eth->rx_irq_enabled = true;
	enable_irq(eth->irqs[4]);
	eth->idm_local_irq_enabled = true;
	spin_lock_irq(&eth->irq_lock);
	zx279133_idm_set_masked(eth, ZX279133_IDM_NAPI_MASK, false);
	spin_unlock_irq(&eth->irq_lock);
}

static void zx279133_shared_rx_stop(struct zx279133_eth *eth)
{
	unsigned long flags;

	spin_lock_irqsave(&eth->irq_lock, flags);
	WRITE_ONCE(eth->rx_running, false);
	zx279133_idm_set_masked(eth, ZX279133_IDM_NAPI_MASK, true);
	spin_unlock_irqrestore(&eth->irq_lock, flags);
	cancel_delayed_work_sync(&eth->rx_refill_work);
	if (eth->idm_local_irq_enabled) {
		disable_irq(eth->irqs[4]);
		eth->idm_local_irq_enabled = false;
	}
	if (eth->rx_irq_enabled) {
		disable_irq(eth->irqs[1]);
		eth->rx_irq_enabled = false;
	}
	if (eth->napi_enabled) {
		napi_disable(&eth->lan_napi);
		napi_disable(&eth->napi);
		WRITE_ONCE(eth->napi_enabled, false);
		page_pool_disable_direct_recycling(eth->rx_page_pool);
		page_pool_disable_direct_recycling(eth->lan_rx_page_pool);
	}
}

static bool zx279133_shared_tx_pause(struct zx279133_eth *eth)
{
	/* Publish the quiesce state before stopping either logical queue so TX
	 * completion reclaim cannot wake one between the two disable calls.
	 */
	WRITE_ONCE(eth->tx_stopping, true);
	/* XDP and XSK producers test tx_stopping before taking tx_lock from
	 * softirq context; wait for any that passed the test to finish.
	 */
	synchronize_net();
	if (netif_running(eth->ndev))
		netif_tx_disable(eth->ndev);
	if (eth->native_four_uni)
		zx279133_native_queues(eth, false);
	else if (eth->lan_ndev && netif_running(eth->lan_ndev))
		netif_tx_disable(eth->lan_ndev);
	cancel_delayed_work_sync(&eth->tx_reclaim_work);

	return zx279133_idm_tx_drain(eth);
}

static void zx279133_shared_tx_resume(struct zx279133_eth *eth)
{
	bool rearm;

	if (READ_ONCE(eth->native_faulted))
		return;

	WRITE_ONCE(eth->tx_stopping, false);
	spin_lock_bh(&eth->tx_lock);
	rearm = zx279133_idm_tx_pending(eth);
	spin_unlock_bh(&eth->tx_lock);
	if (rearm)
		mod_delayed_work(system_wq, &eth->tx_reclaim_work,
				 msecs_to_jiffies(ZX279133_TX_RECLAIM_DELAY_MS));
	if ((eth->datapath_users & ZX279133_DATAPATH_USER_WAN) &&
	    netif_running(eth->ndev))
		netif_tx_wake_all_queues(eth->ndev);
	if ((eth->datapath_users & ZX279133_DATAPATH_USER_LAN) &&
	    eth->lan_datapath_ready && eth->lan_ndev &&
	    netif_running(eth->lan_ndev))
		netif_tx_wake_all_queues(eth->lan_ndev);
	if (eth->native_four_uni)
		zx279133_native_queues(eth, true);
}

static void zx279133_shared_idm_release(struct zx279133_eth *eth,
					struct net_device *ndev,
					bool tx_quiesced)
{
	if (eth->native_four_uni && (!tx_quiesced || READ_ONCE(eth->native_faulted))) {
		WRITE_ONCE(eth->native_faulted, true);
		return;
	}
	if (!tx_quiesced) {
		netdev_warn(ndev,
			    "TX did not quiesce; shutting down hardware before release\n");
		zx279133_xmac_set_enabled(eth, false);
		zx279133_route_set(eth, false);
		/* Stop future IDM fetches from the DMA-coherent descriptor ring
		 * while its clocks are still available. Pending payload mappings are
		 * released only after the remaining NPPT pipeline is shut down.
		 */
		zx279133_idm_tx_deactivate(eth);
		zx279133_hardware_unprepare(eth);
	}
	zx279133_idm_tx_release(eth, tx_quiesced);
	if (tx_quiesced)
		zx279133_hardware_unprepare(eth);
	if (eth->native_four_uni && READ_ONCE(eth->native_faulted))
		return; /* A callback fault cannot become permission to release RX DMA. */
	zx279133_idm_rx_release(eth);
}

/* RTL8221B config_init uses this contract to select copper/host modes.
 * phylink only supplies it for SFP PHYs in this kernel. Describe our existing
 * MAC capabilities before the first native attach; never overwrite user AN.
 */
static int zx279133_connect_phy_interfaces(struct phylink *phylink,
                                    struct phylink_config *config,
				    struct device_node *node)
{
	DECLARE_PHY_INTERFACE_MASK(saved);
	struct device_node *phy_node;
	struct phy_device *phy;
	int ret;

	phy_node = of_parse_phandle(node, "phy-handle", 0);
	if (!phy_node)
		return phylink_of_phy_connect(phylink, node, 0);
	phy = of_phy_find_device(phy_node);
	of_node_put(phy_node);
	if (!phy)
		return -EPROBE_DEFER;

	mutex_lock(&phy->lock);
	if (phy->attached_dev) {
		mutex_unlock(&phy->lock);
		ret = -EBUSY;
		goto put_phy;
	}
	phy_interface_copy(saved, phy->host_interfaces);
	phy_interface_copy(phy->host_interfaces,
			   config->supported_interfaces);
	mutex_unlock(&phy->lock);

	/* Native attach takes its own locks and may sleep. Never hold phy->lock
	 * across it. Its failure path detaches before the prior mask is restored.
	 */
	ret = phylink_of_phy_connect(phylink, node, 0);
	if (ret) {
		mutex_lock(&phy->lock);
		phy_interface_copy(phy->host_interfaces, saved);
		mutex_unlock(&phy->lock);
	}
put_phy:
	put_device(&phy->mdio.dev);
	return ret;
}

static int zx279133_open(struct net_device *ndev)
{
	struct zx279133_eth *eth = netdev_priv(ndev);
	bool first_user;
	int ret;

	mutex_lock(&eth->datapath_lock);
	if (eth->native_four_uni && (!READ_ONCE(eth->native_probe_complete) || READ_ONCE(eth->native_faulted))) {
		ret = -EIO;
		goto out_unlock;
	}
	if (eth->datapath_users & ZX279133_DATAPATH_USER_WAN) {
		ret = -EBUSY;
		goto out_unlock;
	}
	first_user = !eth->datapath_users;

	if (first_user) {
		ret = zx279133_hardware_prepare(eth);
		if (ret)
			goto out_unlock;

		/* The XPCS platform runtime reference belongs to the shared
		 * hardware lifetime. hardware_unprepare() clears PCS bypass and
		 * must run before the last reference is dropped.
		 */
		ret = pm_runtime_resume_and_get(eth->xpcs_mdiodev->bus->parent);
		if (ret < 0)
			goto err_hardware_unprepare;
		eth->xpcs_runtime_held = true;

		ret = zx279133_shared_idm_prepare(eth);
		if (ret)
			goto err_hardware_unprepare;
	}

	ret = zx279133_connect_phy_interfaces(eth->phylink, &eth->phylink_config, ndev->dev.parent->of_node);
	if (ret)
		goto err_idm_abort;

	phylink_start(eth->phylink);
	if (first_user)
		zx279133_shared_rx_start(eth);
	eth->datapath_users |= ZX279133_DATAPATH_USER_WAN;
	netif_tx_start_all_queues(ndev);
	mutex_unlock(&eth->datapath_lock);

	return 0;

err_idm_abort:
	if (first_user)
		zx279133_shared_idm_abort(eth);
err_hardware_unprepare:
	if (first_user) {
		zx279133_hardware_unprepare(eth);
		if (eth->xpcs_runtime_held && !(eth->native_four_uni && READ_ONCE(eth->native_faulted))) {
			pm_runtime_put(eth->xpcs_mdiodev->bus->parent);
			eth->xpcs_runtime_held = false;
		}
	}
out_unlock:
	mutex_unlock(&eth->datapath_lock);
	return ret;
}

static void zx279133_xmac_close(struct zx279133_eth *eth, u32 base, u32 ctrl)
{
	void __iomem *reg = eth->base + base + ctrl;

	writel(readl(reg) & ~ZX279133_XMAC_ENABLE, reg);
}

/*
 * Leave the NPPT quiet for whatever runs next. Nothing else stops it on
 * reboot or kexec: the LAN switch keeps its share of the datapath until it
 * is removed, so frames still arriving would be written by DMA into memory
 * that a kexec'ed kernel already uses. Close both MACs so that nothing more
 * comes in, then stop the interrupts and the IDM descriptor fetches, and
 * leave the rest as it is: undoing the whole setup here with
 * zx279133_hardware_unprepare() was followed by a reset of the board about
 * a second later, every time.
 */
void zx279133_shutdown(struct zx279133_eth *eth)
{
	mutex_lock(&eth->datapath_lock);
	if (eth->hardware_prepared) {
		if (eth->native_four_uni)
			zx279133_native_links(eth, false);
		if (eth->lan2_phylink && eth->lan_ndev && netif_running(eth->lan_ndev))
			phylink_stop(eth->lan2_phylink);
		mutex_lock(&eth->xmac_lock);
		if (eth->native_four_uni) {
			unsigned int i;

			for (i = 0; i < ZX279133_NATIVE_PORTS; i++)
				if (rcu_access_pointer(eth->native_ports[i].ndev))
					zx279133_native_port_disable(&eth->native_ports[i]);
		} else if (eth->native_lan2_smac)
			zx279133_native_lan2_disable(eth);
		zx279133_xmac_close(eth, ZX279133_XMAC0_BASE,
				    ZX279133_XMAC_RX_CTRL);
		zx279133_xmac_close(eth, ZX279133_XMAC1_BASE,
				    ZX279133_XMAC_RX_CTRL);
		mutex_unlock(&eth->xmac_lock);
		zx279133_shared_rx_stop(eth);
		zx279133_shared_tx_pause(eth);
		mutex_lock(&eth->xmac_lock);
		zx279133_xmac_close(eth, ZX279133_XMAC0_BASE,
				    ZX279133_XMAC_TX_CTRL);
		zx279133_xmac_close(eth, ZX279133_XMAC1_BASE,
				    ZX279133_XMAC_TX_CTRL);
		mutex_unlock(&eth->xmac_lock);
		zx279133_route_set(eth, false);
		zx279133_idm_tx_deactivate(eth);
	}
	mutex_unlock(&eth->datapath_lock);
}

static int zx279133_stop(struct net_device *ndev)
{
	struct zx279133_eth *eth = netdev_priv(ndev);
	bool last_user;
	bool tx_quiesced;

	mutex_lock(&eth->datapath_lock);
	last_user = eth->datapath_users == ZX279133_DATAPATH_USER_WAN;
	if (last_user)
		zx279133_shared_rx_stop(eth);
	tx_quiesced = zx279133_shared_tx_pause(eth);
	if (eth->native_four_uni && !tx_quiesced)
		WRITE_ONCE(eth->native_faulted, true);
	phylink_stop(eth->phylink);
	phylink_disconnect_phy(eth->phylink);
	eth->datapath_users &= ~ZX279133_DATAPATH_USER_WAN;
	if (last_user) {
		zx279133_shared_idm_release(eth, ndev, tx_quiesced);
		if (eth->xpcs_runtime_held && !(eth->native_four_uni && READ_ONCE(eth->native_faulted))) {
			pm_runtime_put(eth->xpcs_mdiodev->bus->parent);
			eth->xpcs_runtime_held = false;
		}
	} else {
		if (!tx_quiesced)
			netdev_warn(ndev,
				    "shared TX did not quiesce while LAN remains active\n");
		zx279133_shared_tx_resume(eth);
	}
	mutex_unlock(&eth->datapath_lock);

	return 0;
}

static bool zx279133_tx_csum_supported(struct sk_buff *skb)
{
	const struct iphdr *iph;
	unsigned int network = skb_network_offset(skb);
	unsigned int transport = skb_transport_offset(skb);

	if (skb->protocol != htons(ETH_P_IP) || skb->encapsulation ||
	    network > 63 || transport > 63 ||
	    skb_checksum_start_offset(skb) != transport ||
	    skb->csum_offset != offsetof(struct tcphdr, check) ||
	    skb_csum_is_sctp(skb))
		return false;
	if (!pskb_may_pull(skb, transport + sizeof(struct tcphdr)))
		return false;
	iph = ip_hdr(skb);
	/* DSA may have padded a short frame before it reaches the conduit.
	 * IDM must not include that Ethernet padding in its TCP checksum.
	 */
	return iph->version == 4 && iph->ihl >= 5 &&
		skb->len - network == ntohs(iph->tot_len) &&
		transport == network + iph->ihl * 4 &&
		iph->protocol == IPPROTO_TCP;
}

static netdev_tx_t zx279133_start_xmit_common(struct sk_buff *skb,
					      struct net_device *hw_ndev,
					      struct net_device *ndev)
{
	struct zx279133_eth *eth = netdev_priv(hw_ndev);
	unsigned int queue = skb_get_queue_mapping(skb);
	struct zx279133_tx_ring *tx;
	struct netdev_queue *txq;
	struct zx279133_idm_desc *desc;
	struct zx279133_tx_slot *slot;
	dma_addr_t dma;
	u16 producer;
	u8 tx_port;
	bool arm_reclaim;
	bool hw_csum = false;
	bool sw_csum = false;

	if (unlikely(queue >= ARRAY_SIZE(eth->tx) || queue >= ndev->real_num_tx_queues)) {
		zx279133_stats_tx_dropped(eth, ndev);
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}
	tx = &eth->tx[queue];
	txq = netdev_get_tx_queue(ndev, queue);
	spin_lock_bh(&eth->tx_lock);
	if (unlikely(READ_ONCE(eth->tx_stopping))) {
		spin_unlock_bh(&eth->tx_lock);
		return NETDEV_TX_BUSY;
	}
	if (unlikely(tx->pending >= ZX279133_IDM_TX_DEPTH - 1))
		zx279133_idm_tx_reclaim_queue_locked(eth, queue);
	if (unlikely(tx->pending >= ZX279133_IDM_TX_DEPTH - 1)) {
		netif_stop_subqueue(ndev, queue);
		txq_trans_update(ndev, txq);
		zx279133_idm_tx_flush_queue_locked(eth, queue);
		spin_unlock_bh(&eth->tx_lock);
		return NETDEV_TX_BUSY;
	}
	spin_unlock_bh(&eth->tx_lock);

	if (skb_linearize(skb))
		goto drop;
	if (skb->ip_summed == CHECKSUM_PARTIAL) {
		hw_csum = zx279133_tx_hw_csum &&
			skb->len >= ETH_ZLEN &&
			zx279133_tx_csum_supported(skb);
		if (!hw_csum) {
			if (skb_checksum_help(skb))
				goto drop;
			sw_csum = true;
		}
	}
	if (skb_put_padto(skb, ETH_ZLEN)) {
		spin_lock_bh(&eth->tx_lock);
		zx279133_idm_tx_flush_queue_locked(eth, queue);
		spin_unlock_bh(&eth->tx_lock);
		zx279133_stats_tx_dropped(eth, ndev);
		return NETDEV_TX_OK;
	}
	if (eth->native_four_uni && ndev != hw_ndev) {
		struct zx279133_native_port *port = zx279133_native_find_port(eth, ndev);

		if (!zx279133_native_route_admitted(eth, port) ||
		    !READ_ONCE(port->active) || !READ_ONCE(port->ready))
			goto drop;
		tx_port = port->ppu;
	} else
	tx_port = ndev != hw_ndev ?
		(eth->native_lan2_ppu3_egress ? 3 : ZX279133_LAN_TX_PORT) :
		zx279133_tx_port;

	dma = dma_map_single(eth->dev, skb->data, skb->len, DMA_TO_DEVICE);
	if (dma_mapping_error(eth->dev, dma))
		goto drop;

	spin_lock_bh(&eth->tx_lock);
	if (eth->native_four_uni && ndev != hw_ndev) {
		struct zx279133_native_port *port = zx279133_native_find_port(eth, ndev);

		if (!zx279133_native_route_admitted(eth, port) ||
		    !READ_ONCE(port->active) || !READ_ONCE(port->ready)) {
			spin_unlock_bh(&eth->tx_lock);
			dma_unmap_single(eth->dev, dma, skb->len, DMA_TO_DEVICE);
			goto drop;
		}
	}
	if (unlikely(READ_ONCE(eth->tx_stopping))) {
		spin_unlock_bh(&eth->tx_lock);
		dma_unmap_single(eth->dev, dma, skb->len, DMA_TO_DEVICE);
		return NETDEV_TX_BUSY;
	}
	if (unlikely(tx->pending >= ZX279133_IDM_TX_DEPTH - 1))
		zx279133_idm_tx_reclaim_queue_locked(eth, queue);
	if (unlikely(tx->pending >= ZX279133_IDM_TX_DEPTH - 1)) {
		netif_stop_subqueue(ndev, queue);
		txq_trans_update(ndev, txq);
		zx279133_idm_tx_flush_queue_locked(eth, queue);
		spin_unlock_bh(&eth->tx_lock);
		dma_unmap_single(eth->dev, dma, skb->len, DMA_TO_DEVICE);
		zx279133_stats_tx_dropped(eth, ndev);
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}

	producer = tx->producer;
	desc = eth->tx_descs + (ZX279133_IDM_CPU_TX_FIRST + queue) *
		ZX279133_IDM_TX_DEPTH + producer;
	slot = &tx->slots[producer];
	memset(desc, 0, sizeof(*desc));
	desc->address = cpu_to_le32(lower_32_bits(dma));
	{
		u32 length_flags = (skb->len << 1) |
				   (zx279133_tx_selector & 0xff) << 24 |
				   (zx279133_tx_word4_bit23 ? BIT(23) : 0);
		u32 metadata0 = ZX279133_IDM_TX_CONTROL |
				(tx_port & 0xff) << 16;

		if (hw_csum) {
			length_flags |= BIT(15);
			metadata0 |= (skb_network_offset(skb) * 2) & 0x7f;
			metadata0 |= ((skb_transport_offset(skb) * 2) & 0x7f) << 8;
		}
		desc->length_flags = cpu_to_le32(length_flags);
		desc->metadata[0] = cpu_to_le32(metadata0);
	}
	desc->metadata[4] = cpu_to_le32(zx279133_tx_pon_control);
	/* Keep the actual BQL owner alive through completion or drain. */
	dev_hold(ndev);
	slot->skb = skb;
	slot->ndev = ndev;
	slot->dma = dma;
	slot->len = skb->len;
	slot->dma_mapped = true;
	if (hw_csum)
		eth->tx_hw_csum_packets++;
	else if (sw_csum)
		eth->tx_sw_csum_packets++;
	arm_reclaim = !tx->pending;
	tx->producer = (tx->producer + 1) &
				   (ZX279133_IDM_TX_DEPTH - 1);
	tx->pending++;
	tx->notify_pending++;
	if (tx->pending >= ZX279133_IDM_TX_DEPTH - 1) {
		netif_stop_subqueue(ndev, queue);
		txq_trans_update(ndev, txq);
	}
	if (__netdev_tx_sent_queue(txq, skb->len, netdev_xmit_more()))
		zx279133_idm_tx_flush_queue_locked(eth, queue);
	spin_unlock_bh(&eth->tx_lock);

	if (arm_reclaim)
		mod_delayed_work(system_wq, &eth->tx_reclaim_work,
				 msecs_to_jiffies(ZX279133_TX_RECLAIM_DELAY_MS));

	return NETDEV_TX_OK;

drop:
	spin_lock_bh(&eth->tx_lock);
	zx279133_idm_tx_flush_queue_locked(eth, queue);
	spin_unlock_bh(&eth->tx_lock);
	zx279133_stats_tx_dropped(eth, ndev);
	dev_kfree_skb_any(skb);
	return NETDEV_TX_OK;
}

static netdev_tx_t zx279133_start_xmit(struct sk_buff *skb,
				       struct net_device *ndev)
{
	return zx279133_start_xmit_common(skb, ndev, ndev);
}

int zx279133_xdp_enqueue(struct zx279133_eth *eth, struct xdp_frame *xdpf)
{
	struct zx279133_tx_ring *tx = &eth->tx[0];
	struct zx279133_idm_desc *desc;
	struct zx279133_tx_slot *slot;
	dma_addr_t dma;
	u16 producer;
	bool arm_reclaim;
	bool dma_mapped;

	if (unlikely(xdp_frame_has_frags(xdpf) || xdpf->len < ETH_HLEN ||
		     xdpf->len > ZX279133_IDM_RX_FRAME_LIMIT))
		return -EOPNOTSUPP;
	if (unlikely(!READ_ONCE(eth->tx_prepared) ||
		     READ_ONCE(eth->tx_stopping)))
		return -ENETDOWN;

	if (xdpf->mem_type == MEM_TYPE_PAGE_POOL &&
	    (netmem_get_pp(virt_to_netmem(xdpf->data)) == eth->rx_page_pool ||
	     netmem_get_pp(virt_to_netmem(xdpf->data)) == eth->lan_rx_page_pool)) {
		struct page *page = virt_to_page(xdpf->data);
		dma_addr_t page_dma = page_pool_get_dma_addr(page);
		unsigned int offset = offset_in_page(xdpf->data);

		dma_sync_single_range_for_device(eth->dev, page_dma, offset,
						 xdpf->len, DMA_BIDIRECTIONAL);
		dma = page_dma + offset;
		dma_mapped = false;
	} else {
		dma = dma_map_single(eth->dev, xdpf->data, xdpf->len,
				     DMA_TO_DEVICE);
		if (dma_mapping_error(eth->dev, dma))
			return -ENOMEM;
		dma_mapped = true;
	}

	spin_lock_bh(&eth->tx_lock);
	if (unlikely(tx->pending >= ZX279133_IDM_TX_DEPTH - 1))
		zx279133_idm_tx_reclaim_queue_locked(eth, 0);
	if (unlikely(tx->pending >= ZX279133_IDM_TX_DEPTH - 1)) {
		spin_unlock_bh(&eth->tx_lock);
		if (dma_mapped)
			dma_unmap_single(eth->dev, dma, xdpf->len,
					 DMA_TO_DEVICE);
		return -ENOSPC;
	}

	producer = tx->producer;
	desc = eth->tx_descs + ZX279133_IDM_CPU_TX_FIRST *
		ZX279133_IDM_TX_DEPTH + producer;
	slot = &tx->slots[producer];
	memset(desc, 0, sizeof(*desc));
	desc->address = cpu_to_le32(lower_32_bits(dma));
	desc->length_flags = cpu_to_le32((xdpf->len << 1) |
					 (zx279133_tx_selector & 0xff) << 24 |
					 (zx279133_tx_word4_bit23 ? BIT(23) : 0));
	desc->metadata[0] = cpu_to_le32(ZX279133_IDM_TX_CONTROL |
					       (zx279133_tx_port & 0xff) << 16);
	desc->metadata[4] = cpu_to_le32(zx279133_tx_pon_control);
	slot->xdpf = xdpf;
	slot->ndev = eth->ndev;
	slot->dma = dma;
	slot->len = xdpf->len;
	slot->dma_mapped = dma_mapped;
	arm_reclaim = !tx->pending;
	tx->producer = (tx->producer + 1) &
				   (ZX279133_IDM_TX_DEPTH - 1);
	tx->pending++;
	tx->notify_pending++;
	spin_unlock_bh(&eth->tx_lock);

	if (arm_reclaim)
		mod_delayed_work(system_wq, &eth->tx_reclaim_work,
				 msecs_to_jiffies(ZX279133_TX_RECLAIM_DELAY_MS));

	return 0;
}

int zx279133_xsk_rx_enqueue(struct zx279133_eth *eth, struct xdp_buff *xdp)
{
	struct zx279133_tx_ring *tx = &eth->tx[0];
	struct zx279133_idm_desc *desc;
	struct zx279133_tx_slot *slot;
	void *dma_data = xdp->data_hard_start + XDP_PACKET_HEADROOM;
	dma_addr_t dma;
	long dma_offset;
	u32 len;
	u16 producer;
	bool arm_reclaim;

	len = xdp->data_end - xdp->data;
	if (unlikely(xdp_buff_has_frags(xdp) || len < ETH_HLEN ||
		     len > ZX279133_IDM_RX_FRAME_LIMIT))
		return -EOPNOTSUPP;
	if (unlikely(!READ_ONCE(eth->tx_prepared) ||
		     READ_ONCE(eth->tx_stopping)))
		return -ENETDOWN;

	dma_offset = xdp->data - dma_data;
	dma = xsk_buff_xdp_get_dma(xdp) + dma_offset;
	if (unlikely(upper_32_bits(dma)))
		return -ERANGE;
	xsk_buff_raw_dma_sync_for_device(eth->xsk_pool, dma, len);

	spin_lock_bh(&eth->tx_lock);
	if (unlikely(tx->pending >= ZX279133_IDM_TX_DEPTH - 1))
		zx279133_idm_tx_reclaim_queue_locked(eth, 0);
	if (unlikely(tx->pending >= ZX279133_IDM_TX_DEPTH - 1)) {
		spin_unlock_bh(&eth->tx_lock);
		return -ENOSPC;
	}

	producer = tx->producer;
	desc = eth->tx_descs + ZX279133_IDM_CPU_TX_FIRST *
		ZX279133_IDM_TX_DEPTH + producer;
	slot = &tx->slots[producer];
	memset(desc, 0, sizeof(*desc));
	desc->address = cpu_to_le32(lower_32_bits(dma));
	desc->length_flags = cpu_to_le32((len << 1) |
					 (zx279133_tx_selector & 0xff) << 24 |
					 (zx279133_tx_word4_bit23 ? BIT(23) : 0));
	desc->metadata[0] = cpu_to_le32(ZX279133_IDM_TX_CONTROL |
					       (zx279133_tx_port & 0xff) << 16);
	desc->metadata[4] = cpu_to_le32(zx279133_tx_pon_control);
	slot->xsk_rx = xdp;
	slot->ndev = eth->ndev;
	slot->dma = dma;
	slot->len = len;
	arm_reclaim = !tx->pending;
	tx->producer = (tx->producer + 1) &
				   (ZX279133_IDM_TX_DEPTH - 1);
	tx->pending++;
	tx->notify_pending++;
	spin_unlock_bh(&eth->tx_lock);

	if (arm_reclaim)
		mod_delayed_work(system_wq, &eth->tx_reclaim_work,
				 msecs_to_jiffies(ZX279133_TX_RECLAIM_DELAY_MS));

	return 0;
}

void zx279133_xsk_tx(struct zx279133_eth *eth)
{
	struct zx279133_tx_ring *tx = &eth->tx[0];
	struct xsk_buff_pool *pool = READ_ONCE(eth->xsk_pool);
	unsigned int dropped = 0;
	bool ring_full = false;
	bool queued = false;

	if (!pool || !READ_ONCE(eth->tx_prepared) ||
	    READ_ONCE(eth->tx_stopping))
		return;

	spin_lock_bh(&eth->tx_lock);
	zx279133_idm_tx_reclaim_queue_locked(eth, 0);
	while (tx->pending < ZX279133_IDM_TX_DEPTH - 1) {
		struct zx279133_idm_desc *desc;
		struct zx279133_tx_slot *slot;
		struct xdp_desc xdp_desc;
		dma_addr_t dma;
		u16 producer;

		if (!xsk_tx_peek_desc(pool, &xdp_desc))
			break;
		if (unlikely(!xsk_is_eop_desc(&xdp_desc) ||
			     xdp_desc.len < ETH_HLEN ||
			     xdp_desc.len > ZX279133_IDM_RX_FRAME_LIMIT)) {
			xsk_tx_release(pool);
			dropped++;
			continue;
		}

		dma = xsk_buff_raw_get_dma(pool, xdp_desc.addr);
		if (unlikely(upper_32_bits(dma))) {
			xsk_tx_release(pool);
			dropped++;
			continue;
		}
		xsk_buff_raw_dma_sync_for_device(pool, dma, xdp_desc.len);

		producer = tx->producer;
		desc = eth->tx_descs + ZX279133_IDM_CPU_TX_FIRST *
			ZX279133_IDM_TX_DEPTH + producer;
		slot = &tx->slots[producer];
		memset(desc, 0, sizeof(*desc));
		desc->address = cpu_to_le32(lower_32_bits(dma));
		desc->length_flags =
			cpu_to_le32((xdp_desc.len << 1) |
				    (zx279133_tx_selector & 0xff) << 24 |
				    (zx279133_tx_word4_bit23 ? BIT(23) : 0));
		desc->metadata[0] =
			cpu_to_le32(ZX279133_IDM_TX_CONTROL |
				    (zx279133_tx_port & 0xff) << 16);
		desc->metadata[4] = cpu_to_le32(zx279133_tx_pon_control);
		slot->ndev = eth->ndev;
		slot->dma = dma;
		slot->len = xdp_desc.len;
		slot->xsk_tx = true;
		tx->producer = (tx->producer + 1) &
					   (ZX279133_IDM_TX_DEPTH - 1);
		tx->pending++;
		tx->notify_pending++;
		xsk_tx_release(pool);
		queued = true;
	}
	ring_full = tx->pending >= ZX279133_IDM_TX_DEPTH - 1;
	if (queued)
		zx279133_idm_tx_flush_queue_locked(eth, 0);
	spin_unlock_bh(&eth->tx_lock);

	if (dropped) {
		xsk_tx_completed(pool, dropped);
		while (dropped--)
			zx279133_stats_tx_dropped(eth, eth->ndev);
	}
	if (xsk_uses_need_wakeup(pool)) {
		if (ring_full)
			xsk_clear_tx_need_wakeup(pool);
		else
			xsk_set_tx_need_wakeup(pool);
	}
	if (queued)
		mod_delayed_work(system_wq, &eth->tx_reclaim_work,
				 msecs_to_jiffies(ZX279133_TX_RECLAIM_DELAY_MS));
}

void zx279133_xdp_flush(struct zx279133_eth *eth)
{
	spin_lock_bh(&eth->tx_lock);
	zx279133_idm_tx_flush_locked(eth);
	spin_unlock_bh(&eth->tx_lock);
}

static int zx279133_xdp_xmit(struct net_device *ndev, int n,
			     struct xdp_frame **frames, u32 flags)
{
	struct zx279133_eth *eth = netdev_priv(ndev);
	int nxmit = 0;
	int ret = 0;

	if (unlikely(flags & ~XDP_XMIT_FLAGS_MASK))
		return -EINVAL;
	if (unlikely(!netif_running(ndev)))
		return -ENETDOWN;

	while (nxmit < n) {
		ret = zx279133_xdp_enqueue(eth, frames[nxmit]);
		if (ret)
			break;
		nxmit++;
	}
	if (flags & XDP_XMIT_FLUSH)
		zx279133_xdp_flush(eth);

	return nxmit ?: ret;
}

/* Caller holds datapath_lock across suspend, configuration and resume. */
static void zx279133_datapath_suspend(struct zx279133_eth *eth)
{
	bool tx_quiesced;

	netif_device_detach(eth->ndev);
	if (eth->native_four_uni) {
		zx279133_native_device_state(eth, false);
		zx279133_native_links(eth, false);
	}
	if (eth->lan_ndev)
		netif_device_detach(eth->lan_ndev);
	if (eth->lan2_phylink && eth->lan_ndev && netif_running(eth->lan_ndev) &&
	    (eth->datapath_users & ZX279133_DATAPATH_USER_LAN))
		phylink_stop(eth->lan2_phylink);
	zx279133_shared_rx_stop(eth);
	tx_quiesced = zx279133_shared_tx_pause(eth);
	if (eth->datapath_users & ZX279133_DATAPATH_USER_WAN)
		phylink_stop(eth->phylink);
	zx279133_shared_idm_release(eth, eth->ndev, tx_quiesced);
}

static int zx279133_datapath_resume(struct zx279133_eth *eth, bool require_hash)
{
	int ret;

	if (eth->native_four_uni && READ_ONCE(eth->native_faulted))
		return -EIO;

	ret = zx279133_hardware_prepare(eth);
	if (!ret && eth->native_four_uni)
		ret = zx279133_native_reinit(eth);
	if (!ret && require_hash && !eth->rx_hash_active)
		ret = -EOPNOTSUPP;
	if (!ret)
		ret = zx279133_shared_idm_prepare(eth);
	if (ret) {
		if (READ_ONCE(eth->hardware_prepared))
			zx279133_hardware_unprepare(eth);
		return ret;
	}
	if (eth->datapath_users & ZX279133_DATAPATH_USER_WAN)
		phylink_start(eth->phylink);
	zx279133_shared_rx_start(eth);
	if (eth->lan2_phylink && eth->lan_ndev && netif_running(eth->lan_ndev) &&
	    (eth->datapath_users & ZX279133_DATAPATH_USER_LAN))
		phylink_start(eth->lan2_phylink);
	if (eth->native_four_uni)
		zx279133_native_links(eth, true);
	zx279133_shared_tx_resume(eth);
	netif_device_attach(eth->ndev);
	if (eth->native_four_uni)
		zx279133_native_device_state(eth, true);
	if (eth->lan_ndev)
		netif_device_attach(eth->lan_ndev);
	return 0;
}

static int zx279133_xsk_pool_cycle(struct zx279133_eth *eth,
				   struct xsk_buff_pool *pool)
{
	struct xsk_buff_pool *old_pool = READ_ONCE(eth->xsk_pool);
	bool idle = false;
	int restore;
	int ret;

	if (eth->native_four_uni && READ_ONCE(eth->native_faulted))
		return -EIO;
	if (pool == old_pool)
		return 0;
	if (pool && eth->native_four_uni) {
		unsigned int i;

		for (i = 0; i < ZX279133_NATIVE_PORTS; i++) {
			struct net_device *child = rcu_access_pointer(eth->native_ports[i].ndev);

			if (child && xsk_pool_get_rx_frame_size(pool) < child->mtu + ETH_HLEN + VLAN_HLEN)
				return -EINVAL;
		}
	}
	if (pool && xsk_pool_get_rx_frame_size(pool) <
		    eth->ndev->mtu + ETH_HLEN + VLAN_HLEN)
		return -EINVAL;
	if (pool) {
		xsk_pool_set_rxq_info(pool, &eth->xsk_rxq);
		ret = xsk_pool_dma_map(pool, eth->dev, DMA_ATTR_SKIP_CPU_SYNC);
		if (ret)
			return ret;
	}

	mutex_lock(&eth->datapath_lock);
	if (eth->native_four_uni && READ_ONCE(eth->native_faulted)) {
		mutex_unlock(&eth->datapath_lock);
		/* Only the unused new mapping may be released here. */
		if (pool)
			xsk_pool_dma_unmap(pool, DMA_ATTR_SKIP_CPU_SYNC);
		return -EIO;
	}
	if (!eth->datapath_users) {
		WRITE_ONCE(eth->xsk_pool, pool);
		idle = true;
		mutex_unlock(&eth->datapath_lock);
		goto out_unmap_old;
	}

	zx279133_datapath_suspend(eth);
	WRITE_ONCE(eth->xsk_pool, pool);
	ret = zx279133_datapath_resume(eth, false);
	if (!ret) {
		mutex_unlock(&eth->datapath_lock);
		goto out_unmap_old;
	}

	WRITE_ONCE(eth->xsk_pool, old_pool);
	restore = zx279133_datapath_resume(eth, false);
	if (restore) {
		netdev_err(eth->ndev,
			   "failed to restore datapath after XSK pool setup: %d\n",
			   restore);
	}
	mutex_unlock(&eth->datapath_lock);
	if (pool)
		xsk_pool_dma_unmap(pool, DMA_ATTR_SKIP_CPU_SYNC);
	return ret;

out_unmap_old:
	if (old_pool)
		xsk_pool_dma_unmap(old_pool, DMA_ATTR_SKIP_CPU_SYNC);
	if (pool && xsk_uses_need_wakeup(pool)) {
		if (idle)
			xsk_set_rx_need_wakeup(pool);
		xsk_set_tx_need_wakeup(pool);
	}
	return 0;
}

static int zx279133_xdp(struct net_device *ndev, struct netdev_bpf *bpf)
{
	struct zx279133_eth *eth = netdev_priv(ndev);
	struct bpf_prog *old_prog;

	switch (bpf->command) {
	case XDP_SETUP_PROG:
		break;
	case XDP_SETUP_XSK_POOL:
		if (bpf->xsk.queue_id)
			return -EINVAL;
		return zx279133_xsk_pool_cycle(eth, bpf->xsk.pool);
	default:
		return -EOPNOTSUPP;
	}

	old_prog = rcu_replace_pointer(eth->xdp_prog, bpf->prog,
				       lockdep_rtnl_is_held());
	if (old_prog)
		bpf_prog_put(old_prog);

	return 0;
}

static int zx279133_xsk_wakeup(struct net_device *ndev, u32 queue_id,
			       u32 flags)
{
	struct zx279133_eth *eth = netdev_priv(ndev);

	if (queue_id || !READ_ONCE(eth->xsk_pool))
		return -EINVAL;
	if (!READ_ONCE(eth->rx_running) || !READ_ONCE(eth->napi_enabled))
		return -ENETDOWN;
	if (!napi_if_scheduled_mark_missed(&eth->napi))
		napi_schedule(&eth->napi);

	return 0;
}

static void zx279133_tx_timeout_common(struct zx279133_eth *eth,
				       struct net_device *ndev,
				       unsigned int txqueue)
{
	struct zx279133_tx_ring *tx;
	u16 done_before = 0, done_after = 0;
	u16 pending_before = 0, pending_after = 0;
	u16 producer = 0, consumer = 0, notify = 0;
	unsigned int reclaimed = 0;
	u32 int_mask = 0;
	bool prepared, stopping;

	if (txqueue >= ZX279133_CPU_TX_QUEUES)
		return;
	tx = &eth->tx[txqueue];

	spin_lock_bh(&eth->tx_lock);
	if (!tx->pending) {
		spin_unlock_bh(&eth->tx_lock);
		return;
	}
	eth->tx_timeouts++;
	prepared = READ_ONCE(eth->hardware_prepared);
	stopping = READ_ONCE(eth->tx_stopping);
	if (prepared && !stopping) {
		void __iomem *idm = eth->base + ZX279133_IDM_BASE;

		done_before = readl(idm +
				    zx279133_idm_tx_done_reg(ZX279133_IDM_CPU_TX_FIRST + txqueue)) &
			      0xffff;
		pending_before = tx->pending;
		producer = tx->producer;
		consumer = tx->consumer;
		notify = tx->notify_pending;
		int_mask = readl(idm + ZX279133_IDM_INT_MASK);
		zx279133_idm_tx_flush_queue_locked(eth, txqueue);
		reclaimed = zx279133_idm_tx_reclaim_queue_locked(eth, txqueue);
		done_after = tx->done;
		pending_after = tx->pending;
		if (reclaimed)
			eth->tx_timeout_recoveries++;
		else if (pending_after)
			eth->tx_timeout_stalls++;
	}
	spin_unlock_bh(&eth->tx_lock);

	zx279133_stats_tx_error(eth, ndev);
	/* Both logical devices share each physical ring. Keep either watchdog
	 * from immediately retriggering after the common recovery attempt.
	 */
	txq_trans_update(eth->ndev, netdev_get_tx_queue(eth->ndev, txqueue));
	if (eth->lan_ndev)
		txq_trans_update(eth->lan_ndev,
				 netdev_get_tx_queue(eth->lan_ndev, txqueue));

	if (!prepared || stopping) {
		netdev_warn(ndev,
			    "TX timeout while datapath unavailable (prepared=%u stopping=%u)\n",
			    prepared, stopping);
		return;
	}

	if (reclaimed || !pending_after) {
		netdev_warn(ndev,
			    "TX timeout recovered: reclaimed=%u pending=%u->%u done=%#x->%#x prod=%u cons=%u notify=%u mask=%#x\n",
			    reclaimed, pending_before, pending_after,
			    done_before, done_after, producer, consumer, notify,
			    int_mask);
		return;
	}

	netdev_err(ndev,
		   "TX timeout stalled: pending=%u done=%#x prod=%u cons=%u notify=%u mask=%#x\n",
		   pending_after, done_after, producer, consumer, notify,
		   int_mask);
}

static void zx279133_tx_timeout(struct net_device *ndev,
				unsigned int txqueue)
{
	zx279133_tx_timeout_common(netdev_priv(ndev), ndev, txqueue);
}

static int zx279133_set_mac_address(struct net_device *ndev, void *p)
{
	struct zx279133_eth *eth = netdev_priv(ndev);
	struct sockaddr *addr = p;
	int ret;

	ret = eth_prepare_mac_addr_change(ndev, p);
	if (ret)
		return ret;
	if (netif_running(ndev) && READ_ONCE(eth->hardware_prepared)) {
		zx279133_program_spa_cpu_mac(eth, addr->sa_data);
		ret = zx279133_program_wanid_cpu_mac(eth, addr->sa_data);
		if (ret)
			return ret;
	}
	eth_commit_mac_addr_change(ndev, p);
	return 0;
}

static int zx279133_change_mtu(struct net_device *ndev, int new_mtu)
{
	struct zx279133_eth *eth = netdev_priv(ndev);
	struct xsk_buff_pool *pool = READ_ONCE(eth->xsk_pool);

	if (pool && xsk_pool_get_rx_frame_size(pool) <
		    new_mtu + ETH_HLEN + VLAN_HLEN)
		return -EINVAL;
	WRITE_ONCE(ndev->mtu, new_mtu);
	return 0;
}

static void
zx279133_fill_stats64(struct net_device *ndev,
		      const struct zx279133_netdev_stats *sw_stats,
		      struct rtnl_link_stats64 *stats)
{
	dev_get_tstats64(ndev, stats);
	stats->rx_errors += atomic64_read(&sw_stats->rx_errors);
	stats->tx_errors += atomic64_read(&sw_stats->tx_errors);
	stats->rx_dropped += atomic64_read(&sw_stats->rx_dropped);
	stats->tx_dropped += atomic64_read(&sw_stats->tx_dropped);
	stats->rx_length_errors += atomic64_read(&sw_stats->rx_length_errors);
}

/* The 32-bit octet counters wrap after ~13.7 s at 2.5 Gbit/s. */
#define ZX279133_XMAC_STATS_INTERVAL	(2 * HZ)

static const u32 zx279133_xmac_stat_regs[ZX279133_XMAC_STATS] = {
	[ZX279133_XMAC_RX_FRAMES] = ZX279133_XMAC_STAT_RX_FRAMES,
	[ZX279133_XMAC_RX_OCTETS] = ZX279133_XMAC_STAT_RX_OCTETS,
	[ZX279133_XMAC_TX_FRAMES] = ZX279133_XMAC_STAT_TX_FRAMES,
	[ZX279133_XMAC_TX_OCTETS] = ZX279133_XMAC_STAT_TX_OCTETS,
};

static u32 zx279133_xmac_stat_read(struct zx279133_eth *eth, unsigned int i)
{
	return readl(eth->base + ZX279133_XMAC1_BASE +
		     zx279133_xmac_stat_regs[i]);
}

static void zx279133_xmac_stats_update(struct zx279133_eth *eth)
{
	unsigned int i;
	u32 now;

	lockdep_assert_held(&eth->xmac_stats_lock);
	if (!eth->xmac_stats_live)
		return;

	for (i = 0; i < ZX279133_XMAC_STATS; i++) {
		now = zx279133_xmac_stat_read(eth, i);
		eth->xmac_stats[i] += (u32)(now - eth->xmac_stats_last[i]);
		eth->xmac_stats_last[i] = now;
	}
}

/*
 * Start counting from the current hardware values: called once the XMAC is
 * clocked, and after an XMAC reset that may have cleared the counters.
 */
void zx279133_xmac_stats_start(struct zx279133_eth *eth)
{
	unsigned long flags;
	unsigned int i;

	spin_lock_irqsave(&eth->xmac_stats_lock, flags);
	zx279133_xmac_stats_update(eth);
	for (i = 0; i < ZX279133_XMAC_STATS; i++)
		eth->xmac_stats_last[i] = zx279133_xmac_stat_read(eth, i);
	eth->xmac_stats_live = true;
	spin_unlock_irqrestore(&eth->xmac_stats_lock, flags);

	mod_delayed_work(system_wq, &eth->xmac_stats_work,
			 ZX279133_XMAC_STATS_INTERVAL);
}

/*
 * Fold in what the hardware counted so far and stop reading it, before an
 * XMAC reset or before its clocks go off.  Returns whether it was counting.
 */
bool zx279133_xmac_stats_stop(struct zx279133_eth *eth)
{
	unsigned long flags;
	bool live;

	spin_lock_irqsave(&eth->xmac_stats_lock, flags);
	live = eth->xmac_stats_live;
	zx279133_xmac_stats_update(eth);
	eth->xmac_stats_live = false;
	spin_unlock_irqrestore(&eth->xmac_stats_lock, flags);

	return live;
}

void zx279133_xmac_stats_work(struct work_struct *work)
{
	struct zx279133_eth *eth =
		container_of(to_delayed_work(work), struct zx279133_eth,
			     xmac_stats_work);
	unsigned long flags;
	bool live;

	spin_lock_irqsave(&eth->xmac_stats_lock, flags);
	zx279133_xmac_stats_update(eth);
	live = eth->xmac_stats_live;
	spin_unlock_irqrestore(&eth->xmac_stats_lock, flags);

	if (live)
		schedule_delayed_work(&eth->xmac_stats_work,
				      ZX279133_XMAC_STATS_INTERVAL);
}

static void zx279133_get_stats64(struct net_device *ndev,
				 struct rtnl_link_stats64 *stats)
{
	struct zx279133_eth *eth = netdev_priv(ndev);
	unsigned long flags;

	zx279133_fill_stats64(ndev, &eth->stats, stats);

	/*
	 * Offloaded flows never reach the CPU, so take packets and bytes from
	 * the XMAC, which sees every WAN frame; errors and drops stay software.
	 */
	spin_lock_irqsave(&eth->xmac_stats_lock, flags);
	zx279133_xmac_stats_update(eth);
	stats->rx_packets = eth->xmac_stats[ZX279133_XMAC_RX_FRAMES];
	stats->rx_bytes = eth->xmac_stats[ZX279133_XMAC_RX_OCTETS];
	stats->tx_packets = eth->xmac_stats[ZX279133_XMAC_TX_FRAMES];
	stats->tx_bytes = eth->xmac_stats[ZX279133_XMAC_TX_OCTETS];
	spin_unlock_irqrestore(&eth->xmac_stats_lock, flags);
}

static void zx279133_get_drvinfo(struct net_device *ndev,
				 struct ethtool_drvinfo *info)
{
	strscpy(info->driver, KBUILD_MODNAME, sizeof(info->driver));
	strscpy(info->bus_info, dev_name(ndev->dev.parent),
		sizeof(info->bus_info));
}

static int zx279133_get_link_ksettings(struct net_device *ndev,
				       struct ethtool_link_ksettings *cmd)
{
	struct zx279133_eth *eth = netdev_priv(ndev);

	return phylink_ethtool_ksettings_get(eth->phylink, cmd);
}

static int zx279133_set_link_ksettings(struct net_device *ndev,
				       const struct ethtool_link_ksettings *cmd)
{
	struct zx279133_eth *eth = netdev_priv(ndev);

	return phylink_ethtool_ksettings_set(eth->phylink, cmd);
}

static int zx279133_nway_reset(struct net_device *ndev)
{
	struct zx279133_eth *eth = netdev_priv(ndev);

	return phylink_ethtool_nway_reset(eth->phylink);
}

static void zx279133_get_pauseparam(struct net_device *ndev,
				    struct ethtool_pauseparam *pause)
{
	struct zx279133_eth *eth = netdev_priv(ndev);

	phylink_ethtool_get_pauseparam(eth->phylink, pause);
}

static int zx279133_set_pauseparam(struct net_device *ndev,
				   struct ethtool_pauseparam *pause)
{
	struct zx279133_eth *eth = netdev_priv(ndev);

	return phylink_ethtool_set_pauseparam(eth->phylink, pause);
}

enum zx279133_ethtool_stat {
	ZX279133_STAT_RX_PACKETS,
	ZX279133_STAT_TX_PACKETS,
	ZX279133_STAT_RX_BYTES,
	ZX279133_STAT_TX_BYTES,
	ZX279133_STAT_RX_ERRORS,
	ZX279133_STAT_TX_ERRORS,
	ZX279133_STAT_RX_DROPPED,
	ZX279133_STAT_TX_DROPPED,
	ZX279133_STAT_RX_LENGTH,
	ZX279133_STAT_XMAC_TX_FRAMES,
	ZX279133_STAT_XMAC_TX_GOOD,
	ZX279133_STAT_SOPC_READY,
	ZX279133_STAT_SOPC_SEND,
	ZX279133_STAT_NPPT_XMAC_ERR,
	ZX279133_STAT_SMCT_DONE,
	ZX279133_STAT_SSCH5,
	ZX279133_STAT_SOPC_RR5,
	ZX279133_STAT_SOPC_TO_SMAC5,
	ZX279133_STAT_SOPC_REQ_SMAC5,
	ZX279133_STAT_IDM_TX_DONE,
	ZX279133_STAT_TX_PENDING,
	ZX279133_STAT_TX_DOORBELL_WRITES,
	ZX279133_STAT_TX_DOORBELL_DESCS,
	ZX279133_STAT_TX_RECLAIM_POLLS,
	ZX279133_STAT_TX_RECLAIM_WORK_RUNS,
	ZX279133_STAT_TX_RECLAIM_WORK_PACKETS,
	ZX279133_STAT_TX_TIMEOUTS,
	ZX279133_STAT_TX_TIMEOUT_RECOVERIES,
	ZX279133_STAT_TX_TIMEOUT_STALLS,
	ZX279133_STAT_TX0_SUBMITTED,
	ZX279133_STAT_TX0_COMPLETED,
	ZX279133_STAT_TX1_SUBMITTED,
	ZX279133_STAT_TX1_COMPLETED,
	ZX279133_STAT_TX_HW_CSUM_PACKETS,
	ZX279133_STAT_TX_SW_CSUM_PACKETS,
	ZX279133_STAT_RX_IRQ_COUNT,
	ZX279133_STAT_IDM_LOCAL_IRQ_COUNT,
	ZX279133_STAT_RX_NAPI_POLLS,
	ZX279133_STAT_RX_NAPI_WORK,
	ZX279133_STAT_RX_NAPI_BUDGET_EXHAUSTIONS,
	ZX279133_STAT_RX_DESC_NOT_READY,
	ZX279133_STAT_RX_INVALID_DMA,
	ZX279133_STAT_RX_PAGE_LOOKUP_MISSES,
	ZX279133_STAT_RX_JUMBO_DROPS,
	ZX279133_STAT_RX_DESCRIPTOR_FLAG_DROPS,
	ZX279133_STAT_RX_PAGE_ALLOC_FAILURES,
	ZX279133_STAT_RX_COPY_FALLBACKS,
	ZX279133_STAT_RX_SKB_ALLOC_FAILURES,
	ZX279133_STAT_RX_HW_CSUM_PACKETS,
	ZX279133_STAT_RX_HW_HASH_PACKETS,
	ZX279133_STAT_RX_REFILL_POST_FAILURES,
	ZX279133_STAT_RX_REFILL_SHORTFALLS,
	ZX279133_STAT_RX_REFILL_PUBLISHED,
	ZX279133_STAT_RX_RELEASE_PUBLISHED,
	ZX279133_STAT_RX_PAGE_MAP_COUNT,
	ZX279133_STAT_RX_PAGE_MAP_HIGH_WATER,
	ZX279133_STAT_RX_REFILL_DEFICIT,
	ZX279133_STAT_RX_REFILL_DEFICIT_HIGH_WATER,
	ZX279133_STAT_RX_REFILL_RECOVERY_ATTEMPTS,
	ZX279133_STAT_RX_REFILL_RECOVERY_PAGES,
	ZX279133_STAT_RX_REFILL_RECOVERY_FAILURES,
	ZX279133_STAT_RX_REFILL_RETRY_WORK_RUNS,
	ZX279133_STAT_XDP_PASS,
	ZX279133_STAT_XDP_DROP,
	ZX279133_STAT_XDP_TX,
	ZX279133_STAT_XDP_REDIRECT,
	ZX279133_STAT_XDP_ABORTED,
	ZX279133_STAT_COUNT,
};

static const char zx279133_gstrings_stats[ZX279133_STAT_COUNT][ETH_GSTRING_LEN] = {
	"cpu_rx_packets",
	"cpu_tx_packets",
	"cpu_rx_bytes",
	"cpu_tx_bytes",
	"rx_errors",
	"tx_errors",
	"rx_dropped",
	"tx_dropped",
	"rx_length_errors",
	"xmac_tx_frames",
	"xmac_tx_good_frames",
	"sopc_ready",
	"sopc_send",
	"nppt_xmac_err",
	"smct_done",
	"ssch5",
	"sopc_rr5",
	"sopc_to_smac5",
	"sopc_req_smac5",
	"idm_tx_done",
	"tx_pending",
	"tx_doorbell_writes",
	"tx_doorbell_descs",
	"tx_reclaim_polls",
	"tx_reclaim_work_runs",
	"tx_reclaim_work_packets",
	"tx_timeouts",
	"tx_timeout_recoveries",
	"tx_timeout_stalls",
	"tx_queue_0_submitted",
	"tx_queue_0_completed",
	"tx_queue_1_submitted",
	"tx_queue_1_completed",
	"tx_hw_csum_packets",
	"tx_sw_csum_packets",
	"rx_irq_count",
	"idm_local_irq_count",
	"rx_napi_polls",
	"rx_napi_work",
	"rx_napi_budget_exhaustions",
	"rx_desc_not_ready",
	"rx_invalid_dma",
	"rx_page_lookup_misses",
	"rx_jumbo_drops",
	"rx_descriptor_flag_drops",
	"rx_page_alloc_failures",
	"rx_copy_fallbacks",
	"rx_skb_alloc_failures",
	"rx_hw_csum_packets",
	"rx_hw_hash_packets",
	"rx_refill_post_failures",
	"rx_refill_shortfalls",
	"rx_refill_published",
	"rx_release_published",
	"rx_page_map_count",
	"rx_page_map_high_water",
	"rx_refill_deficit",
	"rx_refill_deficit_high_water",
	"rx_refill_recovery_attempts",
	"rx_refill_recovery_pages",
	"rx_refill_recovery_failures",
	"rx_refill_retry_work_runs",
	"xdp_pass",
	"xdp_drop",
	"xdp_tx",
	"xdp_redirect",
	"xdp_aborted",
};

static u32 zx279133_hw_stat(struct zx279133_eth *eth, unsigned int offset)
{
	if (!READ_ONCE(eth->hardware_prepared))
		return 0;
	return readl(eth->base + offset);
}

static int zx279133_get_sset_count(struct net_device *ndev, int sset)
{
	if (sset == ETH_SS_STATS)
		return ZX279133_STAT_COUNT + ZX279133_IDM_CPU_RX_QUEUES + 16;
	return -EOPNOTSUPP;
}

static void zx279133_get_strings(struct net_device *ndev, u32 sset, u8 *data)
{
	unsigned int i;

	if (sset != ETH_SS_STATS)
		return;
	memcpy(data, zx279133_gstrings_stats, sizeof(zx279133_gstrings_stats));
	data += sizeof(zx279133_gstrings_stats);
	for (i = 0; i < ZX279133_IDM_CPU_RX_QUEUES; i++)
		ethtool_sprintf(&data, "rx_hw_queue_%u_descs", i);
	for (i = 0; i < 2; i++) {
		ethtool_sprintf(&data, "rx_napi_%u_polls", i);
		ethtool_sprintf(&data, "rx_napi_%u_cpu0", i);
		ethtool_sprintf(&data, "rx_napi_%u_cpu1", i);
		ethtool_sprintf(&data, "rx_napi_%u_overlaps", i);
		ethtool_sprintf(&data, "rx_napi_%u_foreign_pages", i);
		ethtool_sprintf(&data, "rx_napi_%u_lan_descs", i);
		ethtool_sprintf(&data, "rx_napi_%u_wan_descs", i);
	}
	ethtool_puts(&data, "rx_hash_active");
	ethtool_puts(&data, "rx_hash_loads");
}

static void zx279133_get_ethtool_stats(struct net_device *ndev,
				       struct ethtool_stats *stats, u64 *data)
{
	struct rtnl_link_stats64 sw_stats = {};
	struct zx279133_eth *eth = netdev_priv(ndev);
	u64 rx_data[ZX279133_STAT_COUNT + ZX279133_IDM_CPU_RX_QUEUES] = {};
	unsigned int group;
	unsigned int start;
	unsigned int i;

	zx279133_fill_stats64(ndev, &eth->stats, &sw_stats);
	data[ZX279133_STAT_RX_PACKETS] = sw_stats.rx_packets;
	data[ZX279133_STAT_TX_PACKETS] = sw_stats.tx_packets;
	data[ZX279133_STAT_RX_BYTES] = sw_stats.rx_bytes;
	data[ZX279133_STAT_TX_BYTES] = sw_stats.tx_bytes;
	data[ZX279133_STAT_RX_ERRORS] = sw_stats.rx_errors;
	data[ZX279133_STAT_TX_ERRORS] = sw_stats.tx_errors;
	data[ZX279133_STAT_RX_DROPPED] = sw_stats.rx_dropped;
	data[ZX279133_STAT_TX_DROPPED] = sw_stats.tx_dropped;
	data[ZX279133_STAT_RX_LENGTH] = sw_stats.rx_length_errors;
	data[ZX279133_STAT_XMAC_TX_FRAMES] =
		zx279133_hw_stat(eth, ZX279133_XMAC1_BASE +
				 ZX279133_XMAC_STAT_TX_FRAMES);
	data[ZX279133_STAT_XMAC_TX_GOOD] =
		zx279133_hw_stat(eth, ZX279133_XMAC1_BASE +
				 ZX279133_XMAC_STAT_TX_GOOD);
	data[ZX279133_STAT_SOPC_READY] =
		zx279133_hw_stat(eth, ZX279133_XMAC1_SOPC_READY);
	data[ZX279133_STAT_SOPC_SEND] =
		zx279133_hw_stat(eth, ZX279133_XMAC1_SOPC_SEND_ENABLE);
	data[ZX279133_STAT_NPPT_XMAC_ERR] =
		zx279133_hw_stat(eth, ZX279133_NPPT_XMAC_ERR);
	data[ZX279133_STAT_SMCT_DONE] =
		zx279133_hw_stat(eth, ZX279133_SMCT_DONE);
	data[ZX279133_STAT_SSCH5] = zx279133_hw_stat(eth, ZX279133_SSCH5);
	data[ZX279133_STAT_SOPC_RR5] = zx279133_hw_stat(eth, ZX279133_SOPC_RR5);
	data[ZX279133_STAT_SOPC_TO_SMAC5] =
		zx279133_hw_stat(eth, ZX279133_SOPC_TO_SMAC5);
	data[ZX279133_STAT_SOPC_REQ_SMAC5] =
		zx279133_hw_stat(eth, ZX279133_SOPC_REQ_SMAC5);
	spin_lock_bh(&eth->tx_lock);
	data[ZX279133_STAT_IDM_TX_DONE] =
		eth->tx_prepared && READ_ONCE(eth->hardware_prepared) ?
		readl(eth->base + ZX279133_IDM_BASE +
		      zx279133_idm_tx_done_reg(ZX279133_IDM_CPU_TX_FIRST)) & 0xffff : 0;
	data[ZX279133_STAT_TX_PENDING] = zx279133_idm_tx_pending(eth);
	data[ZX279133_STAT_TX_DOORBELL_WRITES] = eth->tx_doorbell_writes;
	data[ZX279133_STAT_TX_DOORBELL_DESCS] = eth->tx_doorbell_descs;
	data[ZX279133_STAT_TX_RECLAIM_POLLS] = eth->tx_reclaim_polls;
	data[ZX279133_STAT_TX_RECLAIM_WORK_RUNS] =
		eth->tx_reclaim_work_runs;
	data[ZX279133_STAT_TX_RECLAIM_WORK_PACKETS] =
		eth->tx_reclaim_work_packets;
	data[ZX279133_STAT_TX_TIMEOUTS] = eth->tx_timeouts;
	data[ZX279133_STAT_TX_TIMEOUT_RECOVERIES] =
		eth->tx_timeout_recoveries;
	data[ZX279133_STAT_TX_TIMEOUT_STALLS] = eth->tx_timeout_stalls;
	data[ZX279133_STAT_TX0_SUBMITTED] = eth->tx[0].submitted;
	data[ZX279133_STAT_TX0_COMPLETED] = eth->tx[0].completed;
	data[ZX279133_STAT_TX1_SUBMITTED] = eth->tx[1].submitted;
	data[ZX279133_STAT_TX1_COMPLETED] = eth->tx[1].completed;
	data[ZX279133_STAT_TX_HW_CSUM_PACKETS] = eth->tx_hw_csum_packets;
	data[ZX279133_STAT_TX_SW_CSUM_PACKETS] = eth->tx_sw_csum_packets;
	spin_unlock_bh(&eth->tx_lock);
	data[ZX279133_STAT_RX_IRQ_COUNT] = atomic64_read(&eth->rx_irq_count);
	data[ZX279133_STAT_IDM_LOCAL_IRQ_COUNT] =
		atomic64_read(&eth->idm_local_irq_count);
	memset(data + ZX279133_STAT_RX_NAPI_POLLS, 0,
	       sizeof(u64) * (ZX279133_STAT_COUNT + ZX279133_IDM_CPU_RX_QUEUES -
			      ZX279133_STAT_RX_NAPI_POLLS));
	for (group = 0; group < 2; group++) {
		struct zx279133_rx_stats *stats = &eth->rx_stats[group];

		do {
			start = u64_stats_fetch_begin(&stats->syncp);
			rx_data[ZX279133_STAT_RX_NAPI_POLLS] =
				u64_stats_read(&stats->rx_napi_polls);
			rx_data[ZX279133_STAT_RX_NAPI_WORK] =
				u64_stats_read(&stats->rx_napi_work);
			for (i = 0; i < ZX279133_IDM_CPU_RX_QUEUES; i++)
				rx_data[ZX279133_STAT_COUNT + i] =
					u64_stats_read(&stats->rx_queue_descs[i]);
			rx_data[ZX279133_STAT_RX_NAPI_BUDGET_EXHAUSTIONS] =
				u64_stats_read(&stats->rx_napi_budget_exhaustions);
			rx_data[ZX279133_STAT_RX_DESC_NOT_READY] =
				u64_stats_read(&stats->rx_desc_not_ready);
			rx_data[ZX279133_STAT_RX_INVALID_DMA] =
				u64_stats_read(&stats->rx_invalid_dma);
			rx_data[ZX279133_STAT_RX_PAGE_LOOKUP_MISSES] =
				u64_stats_read(&stats->rx_page_lookup_misses);
			rx_data[ZX279133_STAT_RX_JUMBO_DROPS] =
				u64_stats_read(&stats->rx_jumbo_drops);
			rx_data[ZX279133_STAT_RX_DESCRIPTOR_FLAG_DROPS] =
				u64_stats_read(&stats->rx_descriptor_flag_drops);
			rx_data[ZX279133_STAT_RX_PAGE_ALLOC_FAILURES] =
				u64_stats_read(&stats->rx_page_alloc_failures);
			rx_data[ZX279133_STAT_RX_COPY_FALLBACKS] =
				u64_stats_read(&stats->rx_copy_fallbacks);
			rx_data[ZX279133_STAT_RX_SKB_ALLOC_FAILURES] =
				u64_stats_read(&stats->rx_skb_alloc_failures);
			rx_data[ZX279133_STAT_RX_HW_CSUM_PACKETS] =
				u64_stats_read(&stats->rx_hw_csum_packets);
			rx_data[ZX279133_STAT_RX_HW_HASH_PACKETS] =
				u64_stats_read(&stats->rx_hw_hash_packets);
			rx_data[ZX279133_STAT_RX_REFILL_POST_FAILURES] =
				u64_stats_read(&stats->rx_refill_post_failures);
			rx_data[ZX279133_STAT_RX_REFILL_SHORTFALLS] =
				u64_stats_read(&stats->rx_refill_shortfalls);
			rx_data[ZX279133_STAT_RX_REFILL_PUBLISHED] =
				u64_stats_read(&stats->rx_refill_published);
			rx_data[ZX279133_STAT_RX_RELEASE_PUBLISHED] =
				u64_stats_read(&stats->rx_release_published);
			rx_data[ZX279133_STAT_RX_REFILL_RECOVERY_ATTEMPTS] =
				u64_stats_read(&stats->rx_refill_recovery_attempts);
			rx_data[ZX279133_STAT_RX_REFILL_RECOVERY_PAGES] =
				u64_stats_read(&stats->rx_refill_recovery_pages);
			rx_data[ZX279133_STAT_RX_REFILL_RECOVERY_FAILURES] =
				u64_stats_read(&stats->rx_refill_recovery_failures);
			rx_data[ZX279133_STAT_XDP_PASS] =
				u64_stats_read(&stats->xdp_pass);
			rx_data[ZX279133_STAT_XDP_DROP] =
				u64_stats_read(&stats->xdp_drop);
			rx_data[ZX279133_STAT_XDP_TX] =
				u64_stats_read(&stats->xdp_tx);
			rx_data[ZX279133_STAT_XDP_REDIRECT] =
				u64_stats_read(&stats->xdp_redirect);
			rx_data[ZX279133_STAT_XDP_ABORTED] =
				u64_stats_read(&stats->xdp_aborted);
			rx_data[0] = u64_stats_read(&stats->rx_napi_polls);
			rx_data[1] = u64_stats_read(&stats->cpu_polls[0]);
			rx_data[2] = u64_stats_read(&stats->cpu_polls[1]);
			rx_data[3] = u64_stats_read(&stats->overlaps);
			rx_data[4] = u64_stats_read(&stats->foreign_pages);
			rx_data[5] = 0;
			rx_data[6] = 0;
			for (i = 0; i < ZX279133_IDM_CPU_RX_QUEUES; i++)
				rx_data[5 + (i >= ZX279133_LAN_RX_QUEUE_COUNT)] +=
					u64_stats_read(&stats->rx_queue_descs[i]);
		} while (u64_stats_fetch_retry(&stats->syncp, start));
		for (i = ZX279133_STAT_RX_NAPI_POLLS;
		     i < ZX279133_STAT_COUNT + ZX279133_IDM_CPU_RX_QUEUES; i++)
			data[i] += rx_data[i];
		for (i = 0; i < 7; i++)
			data[ZX279133_STAT_COUNT + ZX279133_IDM_CPU_RX_QUEUES +
			     7 * group + i] = rx_data[i];
	}
	data[ZX279133_STAT_COUNT + ZX279133_IDM_CPU_RX_QUEUES + 14] =
		READ_ONCE(eth->rx_hash_active);
	data[ZX279133_STAT_COUNT + ZX279133_IDM_CPU_RX_QUEUES + 15] =
		READ_ONCE(eth->rx_hash_loads);
	data[ZX279133_STAT_RX_PAGE_MAP_COUNT] =
		READ_ONCE(eth->rx_page_map_count);
	data[ZX279133_STAT_RX_PAGE_MAP_HIGH_WATER] =
		READ_ONCE(eth->rx_page_map_high_water);
	data[ZX279133_STAT_RX_REFILL_DEFICIT] =
		READ_ONCE(eth->rx_refill_deficit);
	data[ZX279133_STAT_RX_REFILL_DEFICIT_HIGH_WATER] =
		READ_ONCE(eth->rx_refill_deficit_high_water);
	data[ZX279133_STAT_RX_REFILL_RETRY_WORK_RUNS] =
		atomic64_read(&eth->rx_refill_retry_work_runs);
}

static void
zx279133_get_ringparam(struct net_device *ndev,
			struct ethtool_ringparam *ring,
			struct kernel_ethtool_ringparam *kernel_ring,
			struct netlink_ext_ack *extack)
{
	ring->rx_max_pending = ZX279133_IDM_RX_RING_SIZE;
	ring->tx_max_pending = ZX279133_IDM_TX_DEPTH;
	ring->rx_pending = ZX279133_IDM_RX_RING_SIZE;
	ring->tx_pending = ZX279133_IDM_TX_DEPTH;
	kernel_ring->rx_buf_len = ZX279133_RX_PAGE_SIZE;
}

static int zx279133_get_eee(struct net_device *ndev, struct ethtool_keee *eee)
{
	struct zx279133_eth *eth = netdev_priv(ndev);

	return phylink_ethtool_get_eee(eth->phylink, eee);
}

static int zx279133_set_eee(struct net_device *ndev, struct ethtool_keee *eee)
{
	struct zx279133_eth *eth = netdev_priv(ndev);
	struct ethtool_keee old = { };
	struct ethtool_keee updated = { };
	int ret;

	ret = phylink_ethtool_get_eee(eth->phylink, &old);
	if (ret)
		return ret;
	ret = phylink_ethtool_set_eee(eth->phylink, eee);
	if (ret)
		return ret;
	ret = phylink_ethtool_get_eee(eth->phylink, &updated);
	if (ret)
		return ret;

	if (netif_running(ndev) &&
	    (old.eee_enabled != updated.eee_enabled ||
	     old.tx_lpi_enabled != updated.tx_lpi_enabled ||
	     old.tx_lpi_timer != updated.tx_lpi_timer ||
	     !linkmode_equal(old.advertised, updated.advertised))) {
		/* ZX279051 keeps carrier asserted across an EEE AN restart. */
		phylink_stop(eth->phylink);
		phylink_start(eth->phylink);
	}

	return 0;
}

static int zx279133_get_rxfh_common(struct zx279133_eth *eth, unsigned int port,
				    struct ethtool_rxfh_param *rxfh)
{
	unsigned int i;

	if (rxfh->rss_context)
		return -EOPNOTSUPP;
	mutex_lock(&eth->datapath_lock);
	if (!eth->rx_hash_active) {
		mutex_unlock(&eth->datapath_lock);
		return -EOPNOTSUPP;
	}
	rxfh->hfunc = ETH_RSS_HASH_XOR;
	/* Report Linux delivery queues, including the shared-UMEM fallback. */
	if (rxfh->indir)
		for (i = 0; i < 8; i++)
			rxfh->indir[i] = eth->xsk_pool ? 0 : (eth->rx_rss_map[port] >> i) & 1;
	mutex_unlock(&eth->datapath_lock);
	return 0;
}

static int zx279133_set_rxfh_common(struct zx279133_eth *eth, unsigned int port,
				    struct ethtool_rxfh_param *rxfh,
				    struct netlink_ext_ack *extack)
{
	u8 old, map;
	unsigned int i;
	int ret = 0, restore;

	if (rxfh->rss_context || rxfh->rss_delete || rxfh->key ||
	    (rxfh->input_xfrm && rxfh->input_xfrm != RXH_XFRM_NO_CHANGE) ||
	    (rxfh->hfunc && rxfh->hfunc != ETH_RSS_HASH_XOR)) {
		NL_SET_ERR_MSG_MOD(extack, "Only the keyless XOR default context is supported");
		return -EOPNOTSUPP;
	}
	mutex_lock(&eth->datapath_lock);
	if (!eth->rx_hash_active) {
		NL_SET_ERR_MSG_MOD(extack, "The calibrated RX hash must be active");
		ret = -EOPNOTSUPP;
		goto out;
	}
	if (eth->xsk_pool) {
		NL_SET_ERR_MSG_MOD(extack, "Detach the shared AF_XDP UMEM before changing RSS");
		ret = -EBUSY;
		goto out;
	}
	old = eth->rx_rss_map[port];
	map = old;
	if (rxfh->indir) {
		map = 0;
		for (i = 0; i < 8; i++) {
			if (rxfh->indir[i] >= ZX279133_CPU_RX_QUEUES) {
				ret = -EINVAL;
				goto out;
			}
			map |= rxfh->indir[i] << i;
		}
	}
	if (map == old)
		goto out;
	if (zx279133_flow_offload_active(eth)) {
		NL_SET_ERR_MSG_MOD(extack, "Remove hardware-offloaded flows before changing RSS");
		ret = -EBUSY;
		goto out;
	}

	zx279133_datapath_suspend(eth);
	eth->rx_rss_map[port] = map;
	ret = zx279133_datapath_resume(eth, true);
	if (!ret)
		goto out;
	eth->rx_rss_map[port] = old;
	/* An uncalibrated but valid firmware can still restore native RX. */
	restore = zx279133_datapath_resume(eth, false);
	if (restore)
		netdev_err(eth->ndev, "failed to restore datapath after RSS setup: %d\n",
			   restore);
	else if (!eth->rx_hash_active)
		NL_SET_ERR_MSG_MOD(extack, "RSS setup failed; restored native RX without hashing");
out:
	mutex_unlock(&eth->datapath_lock);
	return ret;
}

static int zx279133_get_rxfh_fields_common(struct zx279133_eth *eth,
					   struct ethtool_rxfh_fields *fields)
{
	if (fields->rss_context)
		return -EOPNOTSUPP;
	fields->data = 0;
	switch (fields->flow_type) {
	case TCP_V6_FLOW:
	case UDP_V6_FLOW:
		if (!READ_ONCE(eth->rx_hash_ipv6_active))
			return 0;
		fallthrough;
	case TCP_V4_FLOW:
	case UDP_V4_FLOW:
		if (READ_ONCE(eth->rx_hash_active))
			fields->data = RXH_IP_SRC | RXH_IP_DST | RXH_L3_PROTO |
				       RXH_L4_B_0_1 | RXH_L4_B_2_3;
		return 0;
	case SCTP_V4_FLOW:
	case AH_ESP_V4_FLOW:
	case AH_V4_FLOW:
	case ESP_V4_FLOW:
	case IPV4_FLOW:
	case SCTP_V6_FLOW:
	case AH_ESP_V6_FLOW:
	case AH_V6_FLOW:
	case ESP_V6_FLOW:
	case IPV6_FLOW:
	case ETHER_FLOW:
		return 0;
	default:
		return -EINVAL;
	}
}

static u32 zx279133_get_rxfh_indir_size(struct net_device *ndev)
{
	return 8;
}

static int zx279133_get_rxfh(struct net_device *ndev,
			     struct ethtool_rxfh_param *rxfh)
{
	return zx279133_get_rxfh_common(netdev_priv(ndev), 0, rxfh);
}

static int zx279133_set_rxfh(struct net_device *ndev,
			     struct ethtool_rxfh_param *rxfh,
			     struct netlink_ext_ack *extack)
{
	return zx279133_set_rxfh_common(netdev_priv(ndev), 0, rxfh, extack);
}

static int zx279133_get_rxfh_fields(struct net_device *ndev,
				    struct ethtool_rxfh_fields *fields)
{
	return zx279133_get_rxfh_fields_common(netdev_priv(ndev), fields);
}

static int zx279133_get_rxnfc(struct net_device *ndev,
			      struct ethtool_rxnfc *info, u32 *rules)
{
	if (info->cmd != ETHTOOL_GRXRINGS)
		return -EOPNOTSUPP;
	info->data = ndev->real_num_rx_queues;
	return 0;
}

static void zx279133_get_channels(struct net_device *ndev,
				  struct ethtool_channels *channels)
{
	channels->max_rx = ZX279133_CPU_RX_QUEUES;
	channels->max_tx = ZX279133_CPU_TX_QUEUES;
	channels->rx_count = ndev->real_num_rx_queues;
	channels->tx_count = ndev->real_num_tx_queues;
}

const struct ethtool_ops zx279133_ethtool_ops = {
	.get_drvinfo		= zx279133_get_drvinfo,
	.get_link		= ethtool_op_get_link,
	.get_ts_info		= zx279133_get_ts_info,
	.get_link_ksettings	= zx279133_get_link_ksettings,
	.set_link_ksettings	= zx279133_set_link_ksettings,
	.nway_reset		= zx279133_nway_reset,
	.get_pauseparam		= zx279133_get_pauseparam,
	.set_pauseparam		= zx279133_set_pauseparam,
	.get_ringparam		= zx279133_get_ringparam,
	.get_channels		= zx279133_get_channels,
	.get_rxnfc		= zx279133_get_rxnfc,
	.get_rxfh_indir_size	= zx279133_get_rxfh_indir_size,
	.get_rxfh		= zx279133_get_rxfh,
	.set_rxfh		= zx279133_set_rxfh,
	.get_rxfh_fields	= zx279133_get_rxfh_fields,
	.get_eee		= zx279133_get_eee,
	.set_eee		= zx279133_set_eee,
	.get_sset_count		= zx279133_get_sset_count,
	.get_strings		= zx279133_get_strings,
	.get_ethtool_stats	= zx279133_get_ethtool_stats,
};

/*
 * RX admission is owned by the fixed NPPT/PPU port-flow image, not an XMAC
 * address filter. It delivers broadcast, foreign unicast, and arbitrary
 * multicast frames to IDM, so IFF_UNICAST_FLT must remain clear. The unicast
 * list still matters to the flow offload: only frames sent to an ONU MAC slot
 * are forwarded in hardware, so ndo_set_rx_mode copies the list there. It
 * runs under the address list spinlock, so the slots are written from a work
 * item that can take datapath_lock.
 */
void zx279133_rx_mode_work(struct work_struct *work)
{
	struct zx279133_eth *eth = container_of(work, struct zx279133_eth,
						rx_mode_work);

	mutex_lock(&eth->datapath_lock);
	if (eth->hardware_prepared)
		zx279133_program_spa_uc_macs(eth);
	mutex_unlock(&eth->datapath_lock);
}

static void zx279133_set_rx_mode(struct net_device *ndev)
{
	struct zx279133_eth *eth = netdev_priv(ndev);

	schedule_work(&eth->rx_mode_work);
}

static int zx279133_setup_tc(struct net_device *ndev,
			    enum tc_setup_type type, void *type_data)
{
	return zx279133_flow_offload_setup_tc(netdev_priv(ndev), ndev, type,
					     type_data);
}

static int zx279133_eth_ioctl(struct net_device *ndev,
			      struct ifreq *ifr, int cmd)
{
	struct zx279133_eth *eth = netdev_priv(ndev);

	return phylink_mii_ioctl(eth->phylink, ifr, cmd);
}

const struct net_device_ops zx279133_netdev_ops = {
	.ndo_open		= zx279133_open,
	.ndo_stop		= zx279133_stop,
	.ndo_start_xmit		= zx279133_start_xmit,
	.ndo_tx_timeout		= zx279133_tx_timeout,
	.ndo_set_mac_address	= zx279133_set_mac_address,
	.ndo_set_rx_mode	= zx279133_set_rx_mode,
	.ndo_validate_addr	= eth_validate_addr,
	.ndo_change_mtu		= zx279133_change_mtu,
	.ndo_get_stats64	= zx279133_get_stats64,
	.ndo_eth_ioctl		= zx279133_eth_ioctl,
	.ndo_setup_tc		= zx279133_setup_tc,
	.ndo_bpf		= zx279133_xdp,
	.ndo_xdp_xmit		= zx279133_xdp_xmit,
	.ndo_xsk_wakeup		= zx279133_xsk_wakeup,
};

static struct zx279133_eth *
zx279133_lan_service_to_eth(struct zx279133_lan_service *service);

static int zx279133_lan_datapath_get(struct zx279133_lan_service *service);
static void zx279133_lan_datapath_put(struct zx279133_lan_service *service);

static int
zx279133_lan_netdev_setup(struct zx279133_lan_service *service,
			  struct net_device *ndev)
{
	struct zx279133_eth *eth = zx279133_lan_service_to_eth(service);
	int ret = 0;

	if (eth->native_four_uni)
		return zx279133_native_setup(eth, ndev);

	mutex_lock(&eth->datapath_lock);
	if (eth->lan_ndev && eth->lan_ndev != ndev) {
		ret = -EBUSY;
		goto out_unlock;
	}
	if (eth->native_lan2_smac) {
		struct phylink *pl;
		struct device_node *phy_np;
		u32 phy_addr;

		phy_np = of_parse_phandle(ndev->dev.parent->of_node, "phy-handle", 0);
		if (!phy_np) {
			ret = -EINVAL;
			goto out_unlock;
		}
		ret = of_property_read_u32(phy_np, "reg", &phy_addr);
		of_node_put(phy_np);
		if (ret || phy_addr != 0x0c) {
			ret = -EINVAL;
			goto out_unlock;
		}

		eth->lan2_phylink_config.dev = &ndev->dev;
		eth->lan2_phylink_config.type = PHYLINK_NETDEV;
		eth->lan2_phylink_config.mac_capabilities = MAC_1000FD | MAC_100FD | MAC_10FD;
		__set_bit(PHY_INTERFACE_MODE_INTERNAL,
			  eth->lan2_phylink_config.supported_interfaces);
		pl = phylink_create(&eth->lan2_phylink_config,
				    dev_fwnode(ndev->dev.parent),
				    PHY_INTERFACE_MODE_INTERNAL,
				    &zx279133_native_lan2_ops);
		if (IS_ERR(pl)) {
			ret = PTR_ERR(pl);
			goto out_unlock;
		}
		ret = phylink_fwnode_phy_connect(pl, dev_fwnode(ndev->dev.parent), 0);
		if (ret) {
			phylink_destroy(pl);
			goto out_unlock;
		}
		eth->lan2_phylink = pl;
	}
	eth->lan_ndev = ndev;
	ndev->watchdog_timeo = eth->ndev->watchdog_timeo;
	ndev->min_mtu = eth->ndev->min_mtu;
	ndev->max_mtu = ZX279133_LAN_MAX_MTU;
	ndev->features = eth->ndev->features;
	ndev->hw_features = eth->ndev->hw_features;
	ndev->vlan_features = eth->ndev->vlan_features;
	eth_hw_addr_set(ndev, eth->ndev->dev_addr);
	netif_carrier_off(ndev);

out_unlock:
	mutex_unlock(&eth->datapath_lock);
	return ret;
}

static void
zx279133_lan_netdev_teardown(struct zx279133_lan_service *service,
			     struct net_device *ndev)
{
	struct zx279133_eth *eth = zx279133_lan_service_to_eth(service);

	if (eth->native_four_uni) {
		zx279133_native_teardown(eth, ndev);
		return;
	}

	mutex_lock(&eth->datapath_lock);
	if (eth->lan_ndev == ndev) {
		if (eth->lan2_phylink) {
			phylink_disconnect_phy(eth->lan2_phylink);
			phylink_destroy(eth->lan2_phylink);
			eth->lan2_phylink = NULL;
		}
		eth->lan_ndev = NULL;
	}
	mutex_unlock(&eth->datapath_lock);
}

static int
zx279133_lan_netdev_open(struct zx279133_lan_service *service,
			 struct net_device *ndev)
{
	struct zx279133_eth *eth = zx279133_lan_service_to_eth(service);
	int ret = 0;

	if (eth->native_four_uni)
		return zx279133_native_open(eth, ndev);

	if (eth->native_lan2_smac) {
		/* Native child owns the LAN user; refuse an existing DSA owner. */
		ret = zx279133_lan_datapath_get(service);
		if (ret)
			return ret;
	}
	mutex_lock(&eth->datapath_lock);
	if (eth->native_lan2_smac)
		eth->lan_datapath_ready = true;
	if (!(eth->datapath_users & ZX279133_DATAPATH_USER_LAN) ||
	    !eth->lan_datapath_ready ||
	    !READ_ONCE(eth->hardware_prepared)) {
		ret = -ENETDOWN;
		goto out_unlock;
	}

	if (eth->lan2_phylink)
		phylink_start(eth->lan2_phylink);
	else
		netif_carrier_on(ndev);
	netif_tx_start_all_queues(ndev);

out_unlock:
	mutex_unlock(&eth->datapath_lock);
	if (ret && eth->native_lan2_smac)
		zx279133_lan_datapath_put(service);
	return ret;
}

static int
zx279133_lan_netdev_stop(struct zx279133_lan_service *service,
			 struct net_device *ndev)
{
	struct zx279133_eth *eth = zx279133_lan_service_to_eth(service);
	bool tx_quiesced;

	if (eth->native_four_uni)
		return zx279133_native_stop(eth, ndev);

	mutex_lock(&eth->datapath_lock);
	if (eth->datapath_users & ZX279133_DATAPATH_USER_LAN) {
		tx_quiesced = zx279133_shared_tx_pause(eth);
		if (!tx_quiesced)
			netdev_warn(ndev, "shared TX did not quiesce at LAN stop\n");
		zx279133_shared_tx_resume(eth);
	}
	if (eth->lan2_phylink)
		phylink_stop(eth->lan2_phylink);
	netif_tx_stop_all_queues(ndev);
	netif_carrier_off(ndev);
	if (eth->native_lan2_smac)
		eth->lan_datapath_ready = false;
	mutex_unlock(&eth->datapath_lock);
	if (eth->native_lan2_smac)
		zx279133_lan_datapath_put(service);

	return 0;
}

static int
zx279133_lan_netdev_change_mtu(struct zx279133_lan_service *service,
			       struct net_device *ndev, int new_mtu)
{
	struct zx279133_eth *eth = zx279133_lan_service_to_eth(service);
	struct xsk_buff_pool *pool = READ_ONCE(eth->xsk_pool);

	if (pool && xsk_pool_get_rx_frame_size(pool) < new_mtu + ETH_HLEN + VLAN_HLEN)
		return -EINVAL;
	if (new_mtu < ETH_MIN_MTU || new_mtu > ZX279133_LAN_MAX_MTU)
		return -EINVAL;

	WRITE_ONCE(ndev->mtu, new_mtu);
	return 0;
}

static int
zx279133_lan_netdev_setup_tc(struct zx279133_lan_service *service,
			     struct net_device *ndev,
			     enum tc_setup_type type, void *type_data)
{
	struct zx279133_eth *eth = zx279133_lan_service_to_eth(service);

	return zx279133_flow_offload_setup_tc(eth, ndev, type, type_data);
}

static netdev_tx_t
zx279133_lan_netdev_xmit(struct zx279133_lan_service *service,
			 struct sk_buff *skb, struct net_device *ndev)
{
	struct zx279133_eth *eth = zx279133_lan_service_to_eth(service);
	netdev_tx_t ret;

	if (!(READ_ONCE(eth->datapath_users) & ZX279133_DATAPATH_USER_LAN) ||
	    !READ_ONCE(eth->lan_datapath_ready) ||
	    !READ_ONCE(eth->hardware_prepared))
		return NETDEV_TX_BUSY;

	if (eth->native_four_uni) {
		struct zx279133_native_port *port = zx279133_native_find_port(eth, ndev);

		if (!port || !READ_ONCE(port->active) || !READ_ONCE(port->ready) || READ_ONCE(eth->native_faulted)) {
			zx279133_stats_tx_dropped(eth, ndev);
			dev_kfree_skb_any(skb);
			return NETDEV_TX_OK;
		}
	} else if (eth->native_lan2_smac && !READ_ONCE(eth->native_lan2_ready)) {
		/* A PHY carrier notification is not proof the SOPC gate opened. */
		zx279133_stats_tx_dropped(eth, ndev);
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}

	skb->dev = eth->ndev;
	ret = zx279133_start_xmit_common(skb, eth->ndev, ndev);
	if (ret == NETDEV_TX_BUSY)
		skb->dev = ndev;

	return ret;
}

static void
zx279133_lan_netdev_tx_timeout(struct zx279133_lan_service *service,
			       struct net_device *ndev, unsigned int txqueue)
{
	struct zx279133_eth *eth = zx279133_lan_service_to_eth(service);

	zx279133_tx_timeout_common(eth, ndev, txqueue);
}

static void
zx279133_lan_netdev_get_stats64(struct zx279133_lan_service *service,
				struct net_device *ndev,
			       struct rtnl_link_stats64 *stats)
{
	struct zx279133_lan_netdev_priv *priv = netdev_priv(ndev);

	zx279133_fill_stats64(ndev, &priv->stats, stats);
}

static struct zx279133_eth *
zx279133_lan_service_to_eth(struct zx279133_lan_service *service)
{
	return container_of(service, struct zx279133_eth, lan_service);
}

static int zx279133_lan_datapath_get(struct zx279133_lan_service *service)
{
	struct zx279133_eth *eth = zx279133_lan_service_to_eth(service);
	bool first_user;
	int ret = 0;

	mutex_lock(&eth->datapath_lock);
	if (eth->native_four_uni && eth->native_faulted) {
		ret = -EIO;
		goto out_unlock;
	}
	if (eth->native_four_uni && eth->native_users) {
		if (eth->native_users >= ZX279133_NATIVE_PORTS) {
			ret = -EBUSY;
			goto out_unlock;
		}
		eth->native_users++;
		goto out_unlock;
	}
	if (eth->datapath_users & ZX279133_DATAPATH_USER_LAN) {
		ret = -EBUSY;
		goto out_unlock;
	}
	first_user = !eth->datapath_users;
	if (first_user) {
		ret = zx279133_hardware_prepare(eth);
		if (ret)
			goto out_unlock;

		ret = pm_runtime_resume_and_get(eth->xpcs_mdiodev->bus->parent);
		if (ret < 0)
			goto err_hardware_unprepare;
		eth->xpcs_runtime_held = true;

		ret = zx279133_shared_idm_prepare(eth);
		if (ret)
			goto err_hardware_unprepare;
		zx279133_shared_rx_start(eth);
	}
	eth->datapath_users |= ZX279133_DATAPATH_USER_LAN;
	if (eth->native_four_uni)
		eth->native_users = 1;
	mutex_unlock(&eth->datapath_lock);

	return 0;

err_hardware_unprepare:
	zx279133_hardware_unprepare(eth);
	if (eth->xpcs_runtime_held && !(eth->native_four_uni && READ_ONCE(eth->native_faulted))) {
		pm_runtime_put(eth->xpcs_mdiodev->bus->parent);
		eth->xpcs_runtime_held = false;
	}
out_unlock:
	mutex_unlock(&eth->datapath_lock);
	return ret;
}

static void
zx279133_lan_datapath_set_ready(struct zx279133_lan_service *service,
				bool ready)
{
	struct zx279133_eth *eth = zx279133_lan_service_to_eth(service);

	mutex_lock(&eth->datapath_lock);
	eth->lan_datapath_ready = ready;
	if (eth->lan_ndev && netif_running(eth->lan_ndev)) {
		if (!ready) {
			netif_tx_disable(eth->lan_ndev);
			netif_carrier_off(eth->lan_ndev);
		} else if ((eth->datapath_users & ZX279133_DATAPATH_USER_LAN) &&
			   eth->hardware_prepared) {
			if (!eth->lan2_phylink)
				netif_carrier_on(eth->lan_ndev);
			netif_tx_wake_all_queues(eth->lan_ndev);
		}
	}
	mutex_unlock(&eth->datapath_lock);
}

static int
zx279133_lan_datapath_quiesce(struct zx279133_lan_service *service)
{
	struct zx279133_eth *eth = zx279133_lan_service_to_eth(service);
	bool tx_quiesced;
	int ret = 0;

	mutex_lock(&eth->datapath_lock);
	if (!(eth->datapath_users & ZX279133_DATAPATH_USER_LAN))
		goto out_unlock;
	eth->lan_datapath_ready = false;
	if (eth->lan_ndev && netif_running(eth->lan_ndev))
		netif_tx_disable(eth->lan_ndev);
	tx_quiesced = zx279133_shared_tx_pause(eth);
	if (!tx_quiesced) {
		netdev_err(eth->lan_ndev,
			   "shared TX did not quiesce before LAN teardown\n");
		ret = -ETIMEDOUT;
		goto out_unlock;
	}
	zx279133_shared_tx_resume(eth);

out_unlock:
	mutex_unlock(&eth->datapath_lock);
	return ret;
}

static void zx279133_lan_datapath_put(struct zx279133_lan_service *service)
{
	struct zx279133_eth *eth = zx279133_lan_service_to_eth(service);
	bool last_user;
	bool tx_quiesced;

	mutex_lock(&eth->datapath_lock);
	if (eth->native_four_uni && eth->native_faulted)
		goto out_unlock;
	if (eth->native_four_uni && eth->native_users > 1) {
		eth->native_users--;
		zx279133_shared_tx_resume(eth);
		goto out_unlock;
	}
	if (eth->native_four_uni)
		eth->native_users = 0;
	if (!(eth->datapath_users & ZX279133_DATAPATH_USER_LAN))
		goto out_unlock;
	last_user = eth->datapath_users == ZX279133_DATAPATH_USER_LAN;
	if (last_user)
		zx279133_shared_rx_stop(eth);
	tx_quiesced = zx279133_shared_tx_pause(eth);
	eth->datapath_users &= ~ZX279133_DATAPATH_USER_LAN;
	if (last_user) {
		zx279133_shared_idm_release(eth, eth->native_four_uni ? eth->ndev : eth->lan_ndev, tx_quiesced);
		if (eth->xpcs_runtime_held && !(eth->native_four_uni && READ_ONCE(eth->native_faulted))) {
			pm_runtime_put(eth->xpcs_mdiodev->bus->parent);
			eth->xpcs_runtime_held = false;
		}
	} else {
		if (!tx_quiesced)
			netdev_warn(eth->native_four_uni ? eth->ndev : eth->lan_ndev,
				    "shared TX did not quiesce while WAN remains active\n");
		zx279133_shared_tx_resume(eth);
	}

out_unlock:
	mutex_unlock(&eth->datapath_lock);
}

static void
zx279133_lan_set_dsa_active(struct zx279133_lan_service *service, bool active)
{
	struct zx279133_eth *eth = zx279133_lan_service_to_eth(service);

	if (eth->native_four_uni && active) {
		dev_err(eth->dev, "DSA is not supported in native four-UNI mode\n");
		return;
	}
	WRITE_ONCE(eth->lan_dsa_active, active);
}

static u32 zx279133_lan_nppt_read(struct zx279133_lan_service *service,
				  u32 offset)
{
	struct zx279133_eth *eth = zx279133_lan_service_to_eth(service);

	return readl(eth->base + offset);
}

static void zx279133_lan_nppt_write(struct zx279133_lan_service *service,
				    u32 offset, u32 value)
{
	struct zx279133_eth *eth = zx279133_lan_service_to_eth(service);

	writel(value, eth->base + offset);
}

static void zx279133_lan_xmac_lock(struct zx279133_lan_service *service)
{
	struct zx279133_eth *eth = zx279133_lan_service_to_eth(service);

	mutex_lock(&eth->xmac_lock);
}

static void zx279133_lan_xmac_unlock(struct zx279133_lan_service *service)
{
	struct zx279133_eth *eth = zx279133_lan_service_to_eth(service);

	mutex_unlock(&eth->xmac_lock);
}

static int zx279133_lan_get_rxfh(struct zx279133_lan_service *service,
				 struct ethtool_rxfh_param *rxfh)
{
	return zx279133_get_rxfh_common(zx279133_lan_service_to_eth(service), 1, rxfh);
}

static int zx279133_lan_set_rxfh(struct zx279133_lan_service *service,
				 struct ethtool_rxfh_param *rxfh,
				 struct netlink_ext_ack *extack)
{
	if (zx279133_lan_service_to_eth(service)->native_four_uni)
		return -EOPNOTSUPP;
	return zx279133_set_rxfh_common(zx279133_lan_service_to_eth(service), 1,
				      rxfh, extack);
}

static int zx279133_lan_get_rxfh_fields(struct zx279133_lan_service *service,
					struct ethtool_rxfh_fields *fields)
{
	return zx279133_get_rxfh_fields_common(zx279133_lan_service_to_eth(service),
					      fields);
}

static int zx279133_lan_port_wan_set(struct zx279133_lan_service *service,
				     u16 vid, bool wan)
{
	return zx279133_lan_vport_wan_set(zx279133_lan_service_to_eth(service),
					  vid, wan);
}

/* Included by zx279133-netdev.c; callers serialize lifecycle with RTNL. */
static struct zx279133_native_port *
zx279133_native_find_port(struct zx279133_eth *eth, struct net_device *ndev)
{
	unsigned int i;

	for (i = 0; i < ZX279133_NATIVE_PORTS; i++)
		if (rcu_access_pointer(eth->native_ports[i].ndev) == ndev)
			return &eth->native_ports[i];
	return NULL;
}


/* Callers hold RTNL or RCU while resolving the registered netdev owner.
 * A valid PPU number alone is not ownership of that route slot.
 */
struct zx279133_native_port *
zx279133_native_port_by_ndev(struct zx279133_eth *eth, struct net_device *ndev)
{
	struct zx279133_native_port *port;

	if (!ndev || !eth->native_four_uni ||
	    !READ_ONCE(eth->native_probe_complete) ||
	    READ_ONCE(eth->native_faulted))
		return NULL;
	port = zx279133_native_find_port(eth, ndev);
	return zx279133_native_route_admitted(eth, port) ? port : NULL;
}

void zx279133_native_wake_queue(struct zx279133_eth *eth, unsigned int queue)
{
	unsigned int i;

	if (!eth->native_four_uni || READ_ONCE(eth->tx_stopping))
		return;
	rcu_read_lock();
	for (i = 0; i < ZX279133_NATIVE_PORTS; i++) {
		struct zx279133_native_port *port = &eth->native_ports[i];
		struct net_device *ndev = rcu_dereference(port->ndev);

		if (ndev && READ_ONCE(port->active) && READ_ONCE(port->ready) &&
		    netif_running(ndev) && queue < ndev->real_num_tx_queues &&
		    __netif_subqueue_stopped(ndev, queue))
			netif_wake_subqueue(ndev, queue);
	}
	rcu_read_unlock();
}

static void zx279133_native_queues(struct zx279133_eth *eth, bool wake)
{
	unsigned int i;

	for (i = 0; i < ZX279133_NATIVE_PORTS; i++) {
		struct zx279133_native_port *port = &eth->native_ports[i];
		struct net_device *ndev = rcu_access_pointer(port->ndev);

		if (!ndev || !netif_running(ndev))
			continue;
		if (!wake)
			netif_tx_disable(ndev);
		else if (READ_ONCE(port->active) && READ_ONCE(port->ready))
			netif_tx_wake_all_queues(ndev);
	}
}

static void zx279133_native_links(struct zx279133_eth *eth, bool start)
{
	unsigned int i;

	for (i = 0; i < ZX279133_NATIVE_PORTS; i++) {
		struct zx279133_native_port *port = &eth->native_ports[i];

		if (!port->phylink || !READ_ONCE(port->active))
			continue;
		if (start)
			phylink_start(port->phylink);
		else
			phylink_stop(port->phylink);
	}
}

static void zx279133_native_device_state(struct zx279133_eth *eth, bool attach)
{
	unsigned int i;

	for (i = 0; i < ZX279133_NATIVE_PORTS; i++) {
		struct net_device *ndev = rcu_access_pointer(eth->native_ports[i].ndev);

		if (!ndev)
			continue;
		if (attach)
			netif_device_attach(ndev);
		else
			netif_device_detach(ndev);
	}
}

static int zx279133_native_setup(struct zx279133_eth *eth, struct net_device *ndev)
{
	struct device_node *node = ndev->dev.parent->of_node, *phy, *bus, *expected;
	struct zx279133_native_port *port;
	u32 smac, ppu, spa, phy_addr;
	phy_interface_t interface;
	const struct phylink_mac_ops *ops;
	bool external;
	unsigned int slot;
	unsigned int i;
	int ret;

	if (READ_ONCE(eth->native_faulted))
		return -EIO;
	if (!eth->native_lan2_smac || !eth->skip_rtl8372n_lan_bringup ||
	    READ_ONCE(eth->lan_dsa_active))
		return -EINVAL;
	external = of_property_present(node, "zte,xmac-index");
	if (external && of_property_present(node, "zte,smac-index"))
		return -EINVAL;
	if (of_property_read_u32(node, external ? "zte,xmac-index" : "zte,smac-index", &smac) ||
	    of_property_read_u32(node, "zte,ppu-port", &ppu) ||
	    of_property_read_u32(node, "zte,rx-spa", &spa) ||
	    zx279133_native_route_slot(external ? ZX279133_NATIVE_MAC_XMAC : ZX279133_NATIVE_MAC_SMAC,
				      smac, ppu, spa, &slot) ||
	    !(eth->native_required_mask & BIT(slot)))
		return -EINVAL;
	phy = of_parse_phandle(node, "phy-handle", 0);
	if (!phy)
		return -EINVAL;
	bus = of_get_parent(phy);
	expected = of_parse_phandle(eth->dev->of_node, "zte,native-mdio-handle", 0);
	if (!bus || !expected || bus != expected ||
	    !of_device_is_compatible(bus, "zte,zx279133-mdio")) {
		of_node_put(expected);
		of_node_put(bus);
		of_node_put(phy);
		return -EINVAL;
	}
	of_node_put(expected);
	of_node_put(bus);
	if (external && !of_device_is_compatible(phy, "ethernet-phy-id001c.c849")) {
		of_node_put(phy);
		return -EINVAL;
	}
	ret = of_property_read_u32(phy, "reg", &phy_addr);
	of_node_put(phy);
	if (ret || phy_addr > 31 || (external && phy_addr != 1) || (!external && phy_addr != 0x0a + smac))
		return -EINVAL;

	mutex_lock(&eth->datapath_lock);
	port = &eth->native_ports[slot];
	if (rcu_access_pointer(port->ndev)) {
		ret = -EBUSY;
		goto out;
	}
	for (i = 0; i < ZX279133_NATIVE_PORTS; i++)
		if (rcu_access_pointer(eth->native_ports[i].ndev) &&
		    (eth->native_ports[i].spa == spa || eth->native_ports[i].ppu == ppu)) {
			ret = -EINVAL;
			goto out;
		}
	port->eth = eth;
	port->kind = external ? ZX279133_NATIVE_MAC_XMAC : ZX279133_NATIVE_MAC_SMAC;
	port->smac = smac;
	port->ppu = ppu;
	port->spa = spa;
	port->phy_addr = phy_addr;
	memset(&port->config, 0, sizeof(port->config));
	port->config.dev = &ndev->dev;
	port->config.type = PHYLINK_NETDEV;
	port->config.mac_capabilities = MAC_1000FD | MAC_100FD | MAC_10FD;
	if (external) {
		ret = zx279133_native_xpcs_bind(port, ndev->dev.parent);
		if (ret)
			goto out;
		interface = port->xpcs.interface;
		ops = &zx279133_native_xmac_ops;
		port->config.mac_capabilities |= MAC_2500FD;
		__set_bit(PHY_INTERFACE_MODE_SGMII, port->config.supported_interfaces);
		__set_bit(PHY_INTERFACE_MODE_2500BASEX, port->config.supported_interfaces);
	} else {
		interface = PHY_INTERFACE_MODE_INTERNAL;
		ops = &zx279133_native_port_ops;
		__set_bit(PHY_INTERFACE_MODE_INTERNAL, port->config.supported_interfaces);
	}
	port->phylink = phylink_create(&port->config, dev_fwnode(ndev->dev.parent),
				       interface, ops);
	if (IS_ERR(port->phylink)) {
		ret = PTR_ERR(port->phylink);
		port->phylink = NULL;
		if (external)
			zx279133_native_xpcs_release(port);
		goto out;
	}
	if (external)
		ret = zx279133_connect_phy_interfaces(port->phylink, &port->config, node);
	else
		ret = phylink_fwnode_phy_connect(port->phylink, dev_fwnode(ndev->dev.parent), 0);
	if (ret) {
		phylink_destroy(port->phylink);
		port->phylink = NULL;
		if (external)
			zx279133_native_xpcs_release(port);
		goto out;
	}
	ndev->watchdog_timeo = eth->ndev->watchdog_timeo;
	ndev->min_mtu = eth->ndev->min_mtu;
	ndev->max_mtu = ZX279133_LAN_MAX_MTU;
	/* Child packet metadata and RSS cannot borrow the parent's hardware policy. */
	ndev->features = eth->ndev->features & ~(NETIF_F_RXCSUM | NETIF_F_RXHASH);
	ndev->hw_features = eth->ndev->hw_features & ~(NETIF_F_RXCSUM | NETIF_F_RXHASH);
	ndev->vlan_features = eth->ndev->vlan_features & ~(NETIF_F_RXCSUM | NETIF_F_RXHASH);
	eth_hw_addr_set(ndev, eth->ndev->dev_addr);
	netif_carrier_off(ndev);
	dev_hold(ndev);
	rcu_assign_pointer(port->ndev, ndev);
	ret = 0;
out:
	mutex_unlock(&eth->datapath_lock);
	return ret;
}

/* Diagnostic only: same vendor registers as R753; no configuration writes,
 * PHY state-machine start, producer publication, delay, or Uni MMIO access.
 * Every call holds the attached external PHY mutex. Negative reads are logged,
 * never substituted for an existing native error code.
 */
static void zx279133_native_phy_resume_snapshot(struct phy_device *phydev,
                                               const char *phase, int core_rc)
{
    static const u16 regs[] = {0x697a, 0x75f3, 0x6a04, 0x6f10, 0x6f11, 0x75b5};
    const char *name = dev_name(&phydev->mdio.dev);
    unsigned int i;
    int value;

    lockdep_assert_held(&phydev->lock);
    if (phydev->phy_id != 0x001cc849 ||
        (strcmp(name, "14f01000.mdio:01") && strcmp(name, "14f02000.mdio:01")))
        return;
    phydev_info(phydev, "R862_PHY_RESUME_BEGIN phase=%s core_rc=%d interface=%d suspended=%d\n",
                phase, core_rc, phydev->interface, phydev->suspended);
    value = phy_read(phydev, MII_BMCR);
    phydev_info(phydev, "R862_PHY_RESUME_REG phase=%s mmd=0 reg=0000 value=%d\n", phase, value);
    for (i = 0; i < ARRAY_SIZE(regs); i++) {
        value = phy_read_mmd(phydev, MDIO_MMD_VEND1, regs[i]);
        phydev_info(phydev, "R862_PHY_RESUME_REG phase=%s mmd=30 reg=%04x value=%d\n",
                    phase, regs[i], value);
    }
    /* Same source registers as rtlgen_read_status/rtl822xb_update_interface.
     * BMSR link is latch-low: retain both reads, do not call the state machine
     * or turn a negative diagnostic read into successful status. Paged PHY
     * access restores the selected page; no PHY configuration is changed.
     */
    phydev_info(phydev, "R882_PHY_CACHED phase=%s link=%d speed=%d duplex=%d autoneg=%d complete=%d\n",
                phase, phydev->link, phydev->speed, phydev->duplex,
                phydev->autoneg, phydev->autoneg_complete);
    value = phy_read(phydev, MII_BMSR);
    phydev_info(phydev, "R882_PHY_DATA phase=%s space=c22 reg=0001 read=1 value=%d\n", phase, value);
    value = phy_read(phydev, MII_BMSR);
    phydev_info(phydev, "R882_PHY_DATA phase=%s space=c22 reg=0001 read=2 value=%d\n", phase, value);
    value = phy_read(phydev, MII_LPA);
    phydev_info(phydev, "R882_PHY_DATA phase=%s space=c22 reg=0005 read=1 value=%d\n", phase, value);
    value = phy_read(phydev, MII_CTRL1000);
    phydev_info(phydev, "R882_PHY_DATA phase=%s space=c22 reg=0009 read=1 value=%d\n", phase, value);
    value = phy_read(phydev, MII_STAT1000);
    phydev_info(phydev, "R882_PHY_DATA phase=%s space=c22 reg=000a read=1 value=%d\n", phase, value);
    value = phy_read_paged(phydev, 0xa43, 0x12);
    phydev_info(phydev, "R882_PHY_DATA phase=%s space=page0a43 reg=0012 read=1 value=%d\n", phase, value);
    value = phy_read_mmd(phydev, MDIO_MMD_VEND1, 0x7580);
    phydev_info(phydev, "R882_PHY_DATA phase=%s space=mmd30 reg=7580 read=1 value=%d\n", phase, value);
    phydev_info(phydev, "R862_PHY_RESUME_END phase=%s core_rc=%d\n", phase, core_rc);
}

/* Experimental prerequisite for this board's suspended external PHY.
 * Resume completion only proves BMCR.PDOWN cleared; it does not prove that
 * copper negotiation or the transmitter's selected SerDes mode is ready.
 * Retain latch-low semantics and propagate the first MDIO errno. The bounded
 * 100 x 100ms negotiation budget follows phy_poll_aneg_done(), not a change
 * to the Uni PLL/CDR timeout. No producer, PHY configuration, cached state,
 * or Uni MMIO is changed here. This is same-interface hot-reopen only.
 */
static int zx279133_native_phy_copper_ready(struct phy_device *phydev)
{
    unsigned int i;
    int first = 0, status = 0, mode = 0, ret = -ETIMEDOUT;

    lockdep_assert_held(&phydev->lock);
    for (i = 0; i < 100; i++) {
        first = phy_read(phydev, MII_BMSR);
        if (first < 0) { ret = first; break; }
        status = phy_read(phydev, MII_BMSR);
        if (status < 0) { ret = status; break; }
        mode = phy_read_mmd(phydev, MDIO_MMD_VEND1, 0x7580);
        if (mode < 0) { ret = mode; break; }
        if ((status & BMSR_LSTATUS) &&
            (phydev->autoneg != AUTONEG_ENABLE || (status & BMSR_ANEGCOMPLETE)) &&
            (((mode & 0x3f) == 0x16 && phydev->interface == PHY_INTERFACE_MODE_2500BASEX) ||
             ((mode & 0x3f) == 0x02 && phydev->interface == PHY_INTERFACE_MODE_SGMII))) {
            ret = 0;
            break;
        }
        if (i != 99)
            msleep(100);
    }
    phydev_info(phydev, "R891_COPPER_PREREQUISITE rc=%d samples=%u bmsr1=%d bmsr2=%d serdes=%d interface=%d\n",
                ret, i < 100 ? i + 1 : i, first, status, mode, phydev->interface);
    return ret;
}

static int zx279133_native_open(struct zx279133_eth *eth, struct net_device *ndev)
{
	struct zx279133_native_port *port = zx279133_native_find_port(eth, ndev);
	bool phy_resumed = false;
	int ret;

	if (!port)
		return -ENODEV;
	if (!READ_ONCE(eth->native_probe_complete) || READ_ONCE(eth->native_faulted))
		return -EIO;
	if (READ_ONCE(port->active))
		return -EBUSY;
	ret = zx279133_native_topology_ready(eth);
	if (ret)
		return ret;
	/* phylink_stop() suspends the external transmitter. Its matching
	 * phy_start() runs only after MAC initial configuration, too late for
	 * Uni SerDes CDR acquisition here. Resume without starting the PHY
	 * state machine or enabling any native TX/RX producer.
	 */
	if (port->kind == ZX279133_NATIVE_MAC_XMAC) {
		if (!ndev->phydev || ndev->phydev->attached_dev != ndev)
			return -ENODEV;
		mutex_lock(&ndev->phydev->lock);
		zx279133_native_phy_resume_snapshot(ndev->phydev, "pre-resume", 0);
		ret = 0;
		if (ndev->phydev->suspended) {
			ret = __phy_resume(ndev->phydev);
			netdev_info(ndev, "R849_EXTERNAL_PHY_RESUME rc=%d suspended=%d\n",
				    ret, ndev->phydev->suspended);
			phy_resumed = !ret;
		}
		zx279133_native_phy_resume_snapshot(ndev->phydev, "post-resume", ret);
		if (!ret && phy_resumed && ndev->phydev->phy_id == 0x001cc849 &&
		    !strcmp(dev_name(&ndev->phydev->mdio.dev), "14f01000.mdio:01"))
			ret = zx279133_native_phy_copper_ready(ndev->phydev);
		mutex_unlock(&ndev->phydev->lock);
		if (ret)
			goto out_phy_restore;
	}
	ret = zx279133_lan_datapath_get(&eth->lan_service);
	if (ret)
		goto out_phy_restore;
	mutex_lock(&eth->datapath_lock);
	mutex_lock(&eth->xmac_lock);
	ret = zx279133_native_port_init(port);
	mutex_unlock(&eth->xmac_lock);
	if (!ret) {
		WRITE_ONCE(port->active, true);
		WRITE_ONCE(eth->lan_datapath_ready, true);
		phylink_start(port->phylink);
		netif_tx_start_all_queues(ndev);
	}
	mutex_unlock(&eth->datapath_lock);
	if (ret)
		zx279133_lan_datapath_put(&eth->lan_service);
out_phy_restore:
	if (ret && phy_resumed) {
		int suspend_ret;

		/* Preserve the original open failure and re-suspend only the
		 * external PHY that this attempt resumed. Never clear a fault.
		 */
		mutex_lock(&ndev->phydev->lock);
		zx279133_native_phy_resume_snapshot(ndev->phydev, "pre-restore", ret);
		suspend_ret = phy_suspend(ndev->phydev);
		mutex_unlock(&ndev->phydev->lock);
		netdev_info(ndev, "R849_EXTERNAL_PHY_RESTORE rc=%d suspended=%d open_rc=%d\n",
			    suspend_ret, ndev->phydev->suspended, ret);
	}
	return ret;
}

static int zx279133_native_stop(struct zx279133_eth *eth, struct net_device *ndev)
{
	struct zx279133_native_port *port = zx279133_native_find_port(eth, ndev);
	bool drained;
	int stop_ret = 0;

	if (!port || !READ_ONCE(port->active))
		return 0;
	netif_tx_disable(ndev);
	WRITE_ONCE(port->active, false);
	phylink_stop(port->phylink);
	synchronize_net();
	mutex_lock(&eth->datapath_lock);
	drained = zx279133_shared_tx_pause(eth);
	if (!drained) {
		/* Do not free outstanding DMA owners after an unproven quiesce. */
		eth->native_faulted = true;
		netdev_err(ndev, "native UNI TX drain failed; all TX remains stopped\n");
	}
	if (drained && port->kind == ZX279133_NATIVE_MAC_XMAC) {
		mutex_lock(&eth->xmac_lock);
		stop_ret = zx279133_native_xpcs_stop(port);
		mutex_unlock(&eth->xmac_lock);
	}
	mutex_unlock(&eth->datapath_lock);
	zx279133_lan_datapath_put(&eth->lan_service);
	return drained ? stop_ret : -ETIMEDOUT;
}

static void zx279133_native_teardown(struct zx279133_eth *eth, struct net_device *ndev)
{
	struct zx279133_native_port *port = zx279133_native_find_port(eth, ndev);

	if (!port)
		return;
	/* devm unregister runs ndo_stop before this action; failed probe never opened. */
	WARN_ON_ONCE(READ_ONCE(port->active));
	mutex_lock(&eth->datapath_lock);
	rcu_assign_pointer(port->ndev, NULL);
	mutex_unlock(&eth->datapath_lock);
	synchronize_net();
	phylink_disconnect_phy(port->phylink);
	phylink_destroy(port->phylink);
	port->phylink = NULL;
	if (port->kind == ZX279133_NATIVE_MAC_XMAC)
		WARN_ON_ONCE(zx279133_native_xpcs_release(port));
	dev_put(ndev);
}

static int zx279133_native_reinit(struct zx279133_eth *eth)
{
	unsigned int i;
	int ret = 0;

	mutex_lock(&eth->xmac_lock);
	for (i = 0; i < ZX279133_NATIVE_PORTS; i++) {
		struct zx279133_native_port *port = &eth->native_ports[i];

		if (!READ_ONCE(port->active))
			continue;
		ret = zx279133_native_port_init(port);
		if (ret)
			break;
	}
	if (ret && !READ_ONCE(eth->native_faulted))
		for (i = 0; i < ZX279133_NATIVE_PORTS; i++)
			if (READ_ONCE(eth->native_ports[i].active))
				zx279133_native_port_disable(&eth->native_ports[i]);
	mutex_unlock(&eth->xmac_lock);
	return ret;
}

struct net_device *zx279133_native_rx_get(struct zx279133_eth *eth, unsigned int spa)
{
	struct net_device *result = NULL;
	unsigned int i;

	if (!eth->native_four_uni || spa < 1 || spa > ZX279133_NATIVE_PORTS ||
	    READ_ONCE(eth->native_faulted))
		return NULL;
	rcu_read_lock();
	for (i = 0; i < ZX279133_NATIVE_PORTS; i++) {
		struct zx279133_native_port *port = &eth->native_ports[i];
		struct net_device *ndev = rcu_dereference(port->ndev);

		if (ndev && zx279133_native_route_admitted(eth, port) &&
		    port->spa == spa && READ_ONCE(port->active) &&
		    READ_ONCE(port->ready) && netif_running(ndev)) {
			dev_hold(ndev);
			result = ndev;
			break;
		}
	}
	rcu_read_unlock();
	return result;
}

void zx279133_native_reset_queue(struct zx279133_eth *eth, unsigned int queue)
{
	unsigned int i;

	if (!eth->native_four_uni)
		return;
	rcu_read_lock();
	for (i = 0; i < ZX279133_NATIVE_PORTS; i++) {
		struct net_device *ndev = rcu_dereference(eth->native_ports[i].ndev);

		if (ndev && queue < ndev->real_num_tx_queues)
			netdev_tx_reset_queue(netdev_get_tx_queue(ndev, queue));
	}
	rcu_read_unlock();
}

static int
zx279133_lan_get_link_ksettings(struct zx279133_lan_service *service,
                              struct net_device *ndev,
                              struct ethtool_link_ksettings *cmd)
{
	struct zx279133_eth *eth = zx279133_lan_service_to_eth(service);
	struct phylink *pl;

	/* ethtool holds RTNL, which also protects native port teardown. */
	if (eth->native_four_uni) {
		struct zx279133_native_port *port;

		port = zx279133_native_port_by_ndev(eth, ndev);
		if (!port)
			return -ENODEV;
		pl = port->phylink;
	} else {
		pl = eth->lan2_phylink;
	}
	if (!pl)
		return -EOPNOTSUPP;
	return phylink_ethtool_ksettings_get(pl, cmd);
}

const struct zx279133_lan_service_ops zx279133_lan_service_ops = {
	.get_link_ksettings = zx279133_lan_get_link_ksettings,
	.get_rxfh = zx279133_lan_get_rxfh,
	.set_rxfh = zx279133_lan_set_rxfh,
	.get_rxfh_fields = zx279133_lan_get_rxfh_fields,
	.nppt_read = zx279133_lan_nppt_read,
	.nppt_write = zx279133_lan_nppt_write,
	.xmac_lock = zx279133_lan_xmac_lock,
	.xmac_unlock = zx279133_lan_xmac_unlock,
	.datapath_get = zx279133_lan_datapath_get,
	.datapath_set_ready = zx279133_lan_datapath_set_ready,
	.datapath_quiesce = zx279133_lan_datapath_quiesce,
	.datapath_put = zx279133_lan_datapath_put,
	.set_dsa_active = zx279133_lan_set_dsa_active,
	.netdev_setup = zx279133_lan_netdev_setup,
	.netdev_teardown = zx279133_lan_netdev_teardown,
	.netdev_open = zx279133_lan_netdev_open,
	.netdev_stop = zx279133_lan_netdev_stop,
	.netdev_xmit = zx279133_lan_netdev_xmit,
	.netdev_tx_timeout = zx279133_lan_netdev_tx_timeout,
	.netdev_get_stats64 = zx279133_lan_netdev_get_stats64,
	.netdev_change_mtu = zx279133_lan_netdev_change_mtu,
	.netdev_setup_tc = zx279133_lan_netdev_setup_tc,
	.port_wan_set = zx279133_lan_port_wan_set,
};
