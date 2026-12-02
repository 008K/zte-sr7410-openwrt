// SPDX-License-Identifier: GPL-2.0-only

#include <linux/atomic.h>
#include <linux/dma-mapping.h>
#include <linux/bpf_trace.h>
#include <linux/dsa/8021q.h>
#include <linux/etherdevice.h>
#include <linux/filter.h>
#include <linux/if_arp.h>
#include <linux/if_vlan.h>
#include <linux/io.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/interrupt.h>
#include <linux/prefetch.h>
#include <linux/slab.h>
#include <linux/tcp.h>
#include <linux/udp.h>
#include <linux/unaligned.h>

#include <net/ip.h>
#include <net/page_pool/helpers.h>
#include <net/xdp.h>
#include <net/xdp_sock_drv.h>

#include "zx279133.h"

void zx279133_idm_set_masked(struct zx279133_eth *eth, u32 mask, bool masked)
{
	void __iomem *idm = eth->base + ZX279133_IDM_BASE;
	u32 value = readl(idm + ZX279133_IDM_INT_MASK);

	if (masked)
		value |= mask;
	else
		value &= ~mask;
	writel(value, idm + ZX279133_IDM_INT_MASK);
}

static u32 zx279133_idm_rx_count(struct zx279133_eth *eth,
				 unsigned int queue)
{
	void __iomem *idm = eth->base + ZX279133_IDM_BASE;
	u32 first, second;

	first = readl(idm + 4 * ((queue >> 1) + 49));
	second = readl(idm + 4 * ((queue >> 1) + 53));
	if (queue & 1)
		return (second & GENMASK(31, 16)) | (first >> 16);
	return (second << 16) | (first & GENMASK(15, 0));
}

static u32 zx279133_idm_rx_page_key(dma_addr_t dma)
{
	return lower_32_bits(dma);
}

static unsigned int zx279133_idm_rx_page_slot(u32 key)
{
	return hash_32(key, ZX279133_IDM_RX_PAGE_MAP_BITS);
}

static void zx279133_idm_rx_prefetch_payload(struct page *page)
{
	u8 *data = page_address(page) + ZX279133_IDM_RX_PAYLOAD_OFFSET;

	prefetch(data);
	prefetch(data + L1_CACHE_BYTES);
	prefetch(data + 2 * L1_CACHE_BYTES);
}

static struct page_pool *zx279133_rx_page_pool(struct page *page)
{
	return netmem_get_pp(page_to_netmem(page));
}

static void zx279133_rx_recycle_page(struct page *page)
{
	page_pool_put_full_page(zx279133_rx_page_pool(page), page, false);
}

static int zx279133_idm_rx_track_page(struct zx279133_eth *eth,
				      struct page *page)
{
	dma_addr_t dma = page_pool_get_dma_addr(page) +
			 ZX279133_IDM_RX_PAYLOAD_OFFSET;
	u32 key;
	unsigned int slot;
	unsigned int i;

	if (upper_32_bits(dma))
		return -ERANGE;
	if (WARN_ON(eth->rx_page_map_count >= ZX279133_IDM_RX_BUFFER_COUNT))
		return -ENOSPC;

	key = zx279133_idm_rx_page_key(dma);
	slot = zx279133_idm_rx_page_slot(key);
	for (i = 0; i < ZX279133_IDM_RX_PAGE_MAP_SIZE; i++) {
		struct zx279133_rx_page_entry *entry = &eth->rx_page_map[slot];

		if (!entry->page) {
			entry->key = key;
			entry->page = page;
			entry->xsk = false;
			eth->rx_page_map_count++;
			if (eth->rx_page_map_count > eth->rx_page_map_high_water)
				eth->rx_page_map_high_water = eth->rx_page_map_count;
			return 0;
		}
		if (WARN_ON(entry->key == key))
			return -EBUSY;
		slot = (slot + 1) & (ZX279133_IDM_RX_PAGE_MAP_SIZE - 1);
	}

	return -ENOSPC;
}

static void zx279133_idm_rx_remove_page(struct zx279133_eth *eth,
					unsigned int hole)
{
	const unsigned int mask = ZX279133_IDM_RX_PAGE_MAP_SIZE - 1;
	unsigned int scan = (hole + 1) & mask;

	while (eth->rx_page_map[scan].page) {
		u32 key = eth->rx_page_map[scan].key;
		unsigned int ideal = zx279133_idm_rx_page_slot(key);

		if (((scan - ideal) & mask) >= ((scan - hole) & mask)) {
			eth->rx_page_map[hole] = eth->rx_page_map[scan];
			hole = scan;
		}
		scan = (scan + 1) & mask;
	}
	eth->rx_page_map[hole].page = NULL;
	eth->rx_page_map[hole].key = 0;
	eth->rx_page_map[hole].xsk = false;
	eth->rx_page_map_count--;
}

static int zx279133_idm_rx_track_xsk(struct zx279133_eth *eth,
				     struct xdp_buff *xdp)
{
	dma_addr_t dma = xsk_buff_xdp_get_dma(xdp);
	u32 key;
	unsigned int slot;
	unsigned int i;

	if (upper_32_bits(dma))
		return -ERANGE;
	if (WARN_ON(eth->rx_page_map_count >= ZX279133_IDM_RX_BUFFER_COUNT))
		return -ENOSPC;

	key = zx279133_idm_rx_page_key(dma);
	slot = zx279133_idm_rx_page_slot(key);
	for (i = 0; i < ZX279133_IDM_RX_PAGE_MAP_SIZE; i++) {
		struct zx279133_rx_page_entry *entry = &eth->rx_page_map[slot];

		if (!entry->page) {
			entry->key = key;
			entry->xdp = xdp;
			entry->xsk = true;
			eth->rx_page_map_count++;
			if (eth->rx_page_map_count > eth->rx_page_map_high_water)
				eth->rx_page_map_high_water = eth->rx_page_map_count;
			return 0;
		}
		if (WARN_ON(entry->key == key))
			return -EBUSY;
		slot = (slot + 1) & (ZX279133_IDM_RX_PAGE_MAP_SIZE - 1);
	}

	return -ENOSPC;
}

static int __zx279133_idm_rx_post_page(struct zx279133_eth *eth,
				       struct page *page)
{
	dma_addr_t dma = page_pool_get_dma_addr(page) +
			 ZX279133_IDM_RX_PAYLOAD_OFFSET;
	int ret;

	ret = zx279133_idm_rx_track_page(eth, page);
	if (ret)
		return ret;
	WRITE_ONCE(eth->rx_normal_bp[eth->rx_bp_prod],
		   cpu_to_be32(lower_32_bits(dma)));
	eth->rx_bp_prod = (eth->rx_bp_prod + 1) &
			  (ZX279133_IDM_BP_RING_SIZE - 1);
	return 0;
}

static int __zx279133_idm_rx_post_xsk(struct zx279133_eth *eth,
				      struct xdp_buff *xdp)
{
	dma_addr_t dma = xsk_buff_xdp_get_dma(xdp);
	int ret;

	ret = zx279133_idm_rx_track_xsk(eth, xdp);
	if (ret)
		return ret;
	WRITE_ONCE(eth->rx_normal_bp[eth->rx_bp_prod],
		   cpu_to_be32(lower_32_bits(dma)));
	eth->rx_bp_prod = (eth->rx_bp_prod + 1) &
			  (ZX279133_IDM_BP_RING_SIZE - 1);
	return 0;
}

static int zx279133_idm_rx_post_page(struct zx279133_eth *eth,
				     struct page *page)
{
	int ret;

	spin_lock_bh(&eth->rx_buffer_lock);
	ret = __zx279133_idm_rx_post_page(eth, page);
	if (!ret)
		eth->rx_refill_pending++;
	spin_unlock_bh(&eth->rx_buffer_lock);
	return ret;
}

static int zx279133_idm_rx_post_xsk(struct zx279133_eth *eth,
				    struct xdp_buff *xdp)
{
	int ret;

	spin_lock_bh(&eth->rx_buffer_lock);
	ret = __zx279133_idm_rx_post_xsk(eth, xdp);
	if (!ret)
		eth->rx_refill_pending++;
	spin_unlock_bh(&eth->rx_buffer_lock);
	return ret;
}

static unsigned int zx279133_idm_rx_flush_refill(struct zx279133_eth *eth)
{
	unsigned int count;

	spin_lock_bh(&eth->rx_buffer_lock);
	count = eth->rx_refill_pending;
	if (count) {
		dma_wmb();
		writel(count, eth->base + ZX279133_IDM_BASE + ZX279133_IDM_BP_REFILL);
		eth->rx_refill_pending = 0;
	}
	spin_unlock_bh(&eth->rx_buffer_lock);
	return count;
}

static void
zx279133_idm_rx_sync_xsk_for_device(struct zx279133_eth *eth, struct xdp_buff *xdp)
{
	struct xsk_buff_pool *pool = eth->xsk_pool;
	dma_addr_t dma = xsk_buff_xdp_get_dma(xdp);
	u32 size = xsk_pool_get_rx_frame_size(pool);

	xsk_buff_raw_dma_sync_for_device(pool, dma, size);
}

static bool
__zx279133_idm_rx_take_buffer(struct zx279133_eth *eth, dma_addr_t dma,
			      struct zx279133_rx_page_entry *buffer)
{
	u32 key;
	unsigned int slot;
	unsigned int i;

	key = zx279133_idm_rx_page_key(dma);
	slot = zx279133_idm_rx_page_slot(key);
	for (i = 0; i < ZX279133_IDM_RX_PAGE_MAP_SIZE; i++) {
		struct zx279133_rx_page_entry *entry = &eth->rx_page_map[slot];

		if (!entry->page)
			return false;
		if (entry->key == key) {
			*buffer = *entry;
			zx279133_idm_rx_remove_page(eth, slot);
			if (buffer->xsk) {
				if (dma == xsk_buff_xdp_get_dma(buffer->xdp))
					return true;
				xsk_buff_free(buffer->xdp);
			} else if (dma == page_pool_get_dma_addr(buffer->page) +
					  ZX279133_IDM_RX_PAYLOAD_OFFSET) {
				return true;
			} else {
				zx279133_rx_recycle_page(buffer->page);
			}
			/* The buffer is released; the caller must not use it. */
			WARN_ON_ONCE(1);
			memset(buffer, 0, sizeof(*buffer));
			return false;
		}
		slot = (slot + 1) & (ZX279133_IDM_RX_PAGE_MAP_SIZE - 1);
	}

	return false;
}

static bool zx279133_idm_rx_take_buffer(struct zx279133_eth *eth,
					dma_addr_t dma,
					struct zx279133_rx_page_entry *buffer)
{
	bool found;

	spin_lock_bh(&eth->rx_buffer_lock);
	found = __zx279133_idm_rx_take_buffer(eth, dma, buffer);
	spin_unlock_bh(&eth->rx_buffer_lock);
	return found;
}

unsigned int zx279133_idm_tx_reclaim_locked(struct zx279133_eth *eth);

static void zx279133_idm_rx_put_vlan(struct sk_buff *skb, u16 vid)
{
	__vlan_hwaccel_put_tag(skb, htons(ETH_P_8021Q), vid);
}

/*
 * The source port the PPU reports in descriptor word 1. For a LAN frame the
 * entry program (PC 10) reports the logical port, which is the frame's
 * RTL8372N transport VID, and has removed the tag itself; 0 otherwise.
 */
static u16 zx279133_idm_rx_lan_vport(u32 word1)
{
	u16 port = (word1 >> 16) & 0x3f;

	return port >= ZX279133_LAN_TRANSPORT_VID_MIN &&
	       port <= ZX279133_LAN_TRANSPORT_VID_MAX ? port : 0;
}

/* Whether word 1 names the port of a frame the PPU parsed for this side. */
static bool zx279133_idm_rx_parsed(const struct zx279133_eth *eth,
				   u32 word1, bool lan_source)
{
	u16 port = (word1 >> 16) & 0x3f;

	if (eth->native_four_uni)
		return !lan_source && zx279133_native_ppu_is_wan(eth, port);
	if (lan_source)
		return port == ZX279133_LAN_TX_PORT ||
		       zx279133_idm_rx_lan_vport(word1);
	return port == zx279133_tx_port;
}

static u16 zx279133_idm_rx_restore_lan_l2(struct sk_buff *skb, u32 metadata0)
{
	u16 l3_prefix = metadata0 >> 16;
	u16 protocol;

	if ((l3_prefix & 0xf000) == 0x4000) {
		protocol = ETH_P_IP;
	} else if ((l3_prefix & 0xf000) == 0x6000) {
		protocol = ETH_P_IPV6;
	} else if (l3_prefix == ARPHRD_ETHER &&
		   get_unaligned_be16(skb->data + 2 * ETH_ALEN) == ETH_P_IP &&
		   skb->data[2 * ETH_ALEN + 2] == ETH_ALEN &&
		   skb->data[2 * ETH_ALEN + 3] == 4) {
		protocol = ETH_P_ARP;
	} else {
		return 0;
	}

	skb_put(skb, VLAN_HLEN);
	memmove(skb->data + 2 * ETH_ALEN + VLAN_HLEN,
		skb->data + 2 * ETH_ALEN,
		skb->len - 2 * ETH_ALEN - VLAN_HLEN);
	put_unaligned_be16(protocol, skb->data + 2 * ETH_ALEN);
	put_unaligned_be16(l3_prefix,
			   skb->data + 2 * ETH_ALEN + sizeof(protocol));

	return VLAN_HLEN;
}

/* Diagnostic admission only: never changes the RX source classification.
 * Match the reserved raw fixture, rather than spend the finite log budget
 * on the PC's unrelated DHCP/IPv6 traffic before the test starts.
 */
/* Observation-only: recognize the physically bound USB NIC without spoofing
 * the management NIC's existing diagnostic MAC. No payload or route changes. */
static bool zx279133_native_usb_rx_fixture(struct sk_buff *skb, u32 metadata0)
{
 static const u8 usb[ETH_ALEN] = { 0xd0, 0x98, 0xb1, 0x00, 0x32, 0xe3 };
 const u8 *data = skb->data;
 unsigned int headlen = skb_headlen(skb);
 u16 protocol, prefix = metadata0 >> 16;

 if (headlen < ETH_HLEN || memcmp(data + ETH_ALEN, usb, ETH_ALEN))
  return false;
 protocol = get_unaligned_be16(data + 2 * ETH_ALEN);
 if (protocol == ETH_P_ARP && headlen >= 42)
  return get_unaligned_be32(data + 28) == 0xa9fe24d4 &&
         get_unaligned_be32(data + 38) == 0xc0a80501;
 if (prefix == ARPHRD_ETHER && protocol == ETH_P_IP &&
     headlen >= 38 && data[14] == ETH_ALEN && data[15] == 4)
  return get_unaligned_be32(data + 24) == 0xa9fe24d4 &&
         get_unaligned_be32(data + 34) == 0xc0a80501;
 if (protocol == ETH_P_IP && headlen >= 34)
  return get_unaligned_be32(data + 26) == 0xa9fe24d4 &&
         get_unaligned_be32(data + 30) == 0xc0a80501;
 if ((prefix & 0xf000) == 0x4000 && headlen >= 30)
  return get_unaligned_be32(data + 22) == 0xa9fe24d4 &&
         get_unaligned_be32(data + 26) == 0xc0a80501;
 return false;
}

static bool zx279133_native_rx_fixture(struct sk_buff *skb, u32 metadata0)
{
	static const u8 fixture_mac[ETH_ALEN] = { 0x04, 0x92, 0x26, 0x0d, 0x6e, 0x6b };
	const u8 *data = skb->data;
	unsigned int headlen = skb_headlen(skb);
	u16 protocol, prefix = metadata0 >> 16;

	if (zx279133_native_usb_rx_fixture(skb, metadata0))
		return true;

	/* Reserved paired test only. This changes log admission, never ingress
	 * classification, packet bytes, queue selection or descriptor retirement.
	 */
	if (headlen >= ETH_HLEN) {
		static const u8 peer_mac[ETH_ALEN] = { 0xdc, 0xd8, 0x7b, 0x55, 0x9d, 0x09 };
		static const u8 wan_mac[ETH_ALEN] = { 0xe4, 0x4e, 0x12, 0xaf, 0x18, 0x6b };
		bool wan_test = !memcmp(data + ETH_ALEN, peer_mac, ETH_ALEN) &&
				!memcmp(data, wan_mac, ETH_ALEN);

		if (wan_test) {
			protocol = get_unaligned_be16(data + 2 * ETH_ALEN);
			if (protocol == ETH_P_ARP && headlen >= 42)
				return get_unaligned_be32(data + 28) == 0xc00002e1 &&
				       get_unaligned_be32(data + 38) == 0xc00002e2;
			if (prefix == ARPHRD_ETHER && protocol == ETH_P_IP &&
			    headlen >= 38 && data[14] == ETH_ALEN && data[15] == 4)
				return get_unaligned_be32(data + 24) == 0xc00002e1 &&
				       get_unaligned_be32(data + 34) == 0xc00002e2;
			if (protocol == ETH_P_IP && headlen >= 34)
				return get_unaligned_be32(data + 26) == 0xc00002e1 &&
				       get_unaligned_be32(data + 30) == 0xc00002e2;
			if ((prefix & 0xf000) == 0x4000 && headlen >= 30)
				return get_unaligned_be32(data + 22) == 0xc00002e1 &&
				       get_unaligned_be32(data + 26) == 0xc00002e2;
			return protocol != ETH_P_IPV6 && (prefix & 0xf000) != 0x6000;
		}
	}

	if (headlen < ETH_HLEN ||
	    memcmp(data + ETH_ALEN, fixture_mac, ETH_ALEN))
		return false;
	protocol = get_unaligned_be16(data + 2 * ETH_ALEN);
	if (protocol == ETH_P_ARP && headlen >= 42)
		return get_unaligned_be32(data + 28) == 0xc0a805de &&
		       get_unaligned_be32(data + 38) == 0xc0a80501;
	if (prefix == ARPHRD_ETHER && protocol == ETH_P_IP &&
	    headlen >= 38 && data[14] == ETH_ALEN && data[15] == 4)
		return get_unaligned_be32(data + 24) == 0xc0a805de &&
		       get_unaligned_be32(data + 34) == 0xc0a80501;
	if (protocol == ETH_P_IP && headlen >= 34)
		return get_unaligned_be32(data + 26) == 0xc0a805de &&
		       get_unaligned_be32(data + 30) == 0xc0a80501;
	if ((prefix & 0xf000) == 0x4000 && headlen >= 30)
		return get_unaligned_be32(data + 22) == 0xc0a805de &&
		       get_unaligned_be32(data + 26) == 0xc0a80501;
	if (protocol == ETH_P_IPV6 || (prefix & 0xf000) == 0x6000)
		return false;
	/* An unknown stripped layout still needs evidence, not silent guessing. */
	return true;
}

static atomic_t zx279133_native_rx_diagnostics = ATOMIC_INIT(0);
static atomic_t zx279133_native_usb_rx_diagnostics = ATOMIC_INIT(0);

static void zx279133_native_rx_trace(struct zx279133_eth *eth,
	unsigned int queue, u16 index, u32 word1, u32 metadata[4],
	bool lan_source, bool native_lan, unsigned int restored,
	const u8 *before, unsigned int before_len, struct sk_buff *skb)
{
	int slot;
	unsigned int raw_head = min_t(unsigned int, before_len, 64);
	unsigned int raw_tail = before_len - raw_head;
	unsigned int after_len = min_t(unsigned int, skb_headlen(skb), 128);
	unsigned int after_head = min_t(unsigned int, after_len, 64);
	unsigned int after_tail = after_len - after_head;
	static const u8 usb[ETH_ALEN] = { 0xd0, 0x98, 0xb1, 0x00, 0x32, 0xe3 };
	atomic_t *budget = before_len >= ETH_HLEN &&
		!memcmp(before + ETH_ALEN, usb, ETH_ALEN) ?
		&zx279133_native_usb_rx_diagnostics : &zx279133_native_rx_diagnostics;

	do {
		slot = atomic_read(budget);
		if (slot >= 16)
			return;
	} while (atomic_cmpxchg(budget, slot, slot + 1) != slot);
	dev_info(eth->dev,
		 "native RX fixture %d/16 q=%u idx=%u word1=%#x ppu=%u meta=%08x/%08x/%08x/%08x lan=%u admitted=%u restore=%u raw0=%*phN raw1=%*phN after0=%*phN after1=%*phN\n",
		 slot + 1, queue, index, word1, (word1 >> 16) & 0x3f,
		 metadata[0], metadata[1], metadata[2], metadata[3],
		 lan_source, native_lan, restored, (int)raw_head, before,
		 (int)raw_tail, before + raw_head, (int)after_head, skb->data,
		 (int)after_tail, skb->data + after_head);
}

static bool zx279133_idm_rx_preserve_dsa_vlan(struct vlan_ethhdr *vhdr)
{
	u16 transport_vid = ZX279133_LAN_VID;
	u16 ingress_vid;
	u16 tci;

	if (!eth_type_vlan(vhdr->h_vlan_proto))
		return false;

	tci = ntohs(vhdr->h_vlan_TCI);
	ingress_vid = tci & VLAN_VID_MASK;
	if (vid_is_dsa_8021q(ingress_vid))
		return true;

	/* Preserve customer VLANs. Normalize only the old private VID format. */
	if (ingress_vid != ZX279133_LAN_INGRESS_VID &&
	    (ingress_vid < ZX279133_LAN_TRANSPORT_VID_MIN ||
	     ingress_vid > ZX279133_LAN_TRANSPORT_VID_MAX))
		return true;

	if (ingress_vid >= ZX279133_LAN_TRANSPORT_VID_MIN)
		transport_vid = ingress_vid;
	tci = (tci & ~VLAN_VID_MASK) | transport_vid;
	vhdr->h_vlan_TCI = htons(tci);

	return true;
}

static void zx279133_idm_rx_sync_for_device(struct zx279133_eth *eth,
					    struct page *page, u16 len)
{
	dma_addr_t dma = page_pool_get_dma_addr(page);

	dma_sync_single_range_for_device(eth->dev, dma,
					 ZX279133_IDM_RX_PAYLOAD_OFFSET, len,
					 DMA_BIDIRECTIONAL);
}

/* XMAC IPC rejects checksum errors before IDM. Its protocol metadata alone
 * does not report checksum validity. Trust only the tested unfragmented
 * TCP/UDP formats; tunnels, extension headers and XDP-modified packets keep
 * software validation. The MAC error filter remains enabled when RXCSUM is
 * off, which disables only the stack's use of this validation result.
 */
static bool zx279133_idm_rx_l4_valid(struct sk_buff *skb)
{
	__be16 proto = ((struct ethhdr *)skb->data)->h_proto;
	unsigned int offset = ETH_HLEN;
	unsigned int payload_len;
	u8 ip_proto;

	if (eth_type_vlan(proto)) {
		const struct vlan_ethhdr *vhdr = (void *)skb->data;

		if (skb->len < sizeof(*vhdr))
			return false;
		proto = vhdr->h_vlan_encapsulated_proto;
		offset += VLAN_HLEN;
	}
	if (proto == htons(ETH_P_IP)) {
		const struct iphdr *iph = (void *)(skb->data + offset);

		if (skb->len < offset + sizeof(*iph) || iph->version != 4 ||
		    iph->ihl != 5 || (iph->frag_off & htons(IP_MF | IP_OFFSET)) ||
		    ntohs(iph->tot_len) < sizeof(*iph) ||
		    ntohs(iph->tot_len) > skb->len - offset)
			return false;
		payload_len = ntohs(iph->tot_len) - sizeof(*iph);
		ip_proto = iph->protocol;
		offset += sizeof(*iph);
	} else if (proto == htons(ETH_P_IPV6)) {
		const struct ipv6hdr *ip6h = (void *)(skb->data + offset);

		if (skb->len < offset + sizeof(*ip6h) || ip6h->version != 6)
			return false;
		payload_len = ntohs(ip6h->payload_len);
		ip_proto = ip6h->nexthdr;
		offset += sizeof(*ip6h);
		if (payload_len > skb->len - offset)
			return false;
	} else {
		return false;
	}
	if (ip_proto == IPPROTO_TCP) {
		const struct tcphdr *th = (void *)(skb->data + offset);

		return payload_len >= sizeof(*th) && th->doff >= 5 &&
		       th->doff * 4 <= payload_len;
	}
	if (ip_proto == IPPROTO_UDP) {
		const struct udphdr *uh = (void *)(skb->data + offset);

		return payload_len >= sizeof(*uh) && uh->check &&
		       ntohs(uh->len) == payload_len;
	}
	return false;
}

static int zx279133_idm_rx_process_queue(struct zx279133_eth *eth,
					 struct napi_struct *napi,
					 unsigned int queue, u16 count,
					 bool *xdp_tx, bool *xdp_redirect)
{
	bool secondary = napi == &eth->lan_napi;
	struct zx279133_rx_stats *stats = &eth->rx_stats[secondary];
	struct page_pool *pool = secondary ? eth->lan_rx_page_pool : eth->rx_page_pool;
	struct net_device *ndev = eth->ndev;
	void __iomem *idm = eth->base + ZX279133_IDM_BASE;
	u16 refill = 0;
	u16 rx_work = 0;

	while (rx_work < count) {
		struct zx279133_idm_desc *desc;
		struct zx279133_rx_page_entry buffer = {};
		struct page *replacement = NULL;
		struct page *page = NULL;
		struct sk_buff *skb = NULL;
		void *data;
		dma_addr_t dma;
		u32 word1;
		u16 desc_index = eth->rx_cons[queue];
		u16 refill_before = refill;
		u16 len;
		bool lan_source;
		bool valid_dma;
		bool xdp_ran = false;

		desc = eth->rx_descs + queue * ZX279133_IDM_RX_RING_SIZE +
			desc_index;
		dma = le32_to_cpu(READ_ONCE(desc->address));
		if (!dma) {
			u64_stats_inc(&stats->rx_desc_not_ready);
			break;
		}
		eth->rx_cons[queue] = (eth->rx_cons[queue] + 1) &
					      (ZX279133_IDM_RX_RING_SIZE - 1);
		dma_rmb();
		valid_dma = eth->xsk_pool ||
			    (dma >= ZX279133_IDM_RX_PAYLOAD_OFFSET &&
			     IS_ALIGNED(dma - ZX279133_IDM_RX_PAYLOAD_OFFSET,
					PAGE_SIZE));
		if (likely(valid_dma)) {
			u32 key = zx279133_idm_rx_page_key(dma);

			prefetch(&eth->rx_page_map[zx279133_idm_rx_page_slot(key)]);
		}
		word1 = le32_to_cpu(READ_ONCE(desc->length_flags));
		len = word1 & GENMASK(13, 0);
		if (unlikely(!valid_dma)) {
			u64_stats_inc(&stats->rx_invalid_dma);
		} else if (!zx279133_idm_rx_take_buffer(eth, dma, &buffer)) {
			u64_stats_inc(&stats->rx_page_lookup_misses);
		}

		if (!buffer.page) {
			zx279133_stats_rx_error(eth, ndev);
			if (net_ratelimit())
				netdev_warn(ndev,
					    "RX queue %u descriptor %u has unknown DMA %pad (word1 %#x, tracked %u)\n",
					    queue, desc_index, &dma, word1,
					    eth->rx_page_map_count);
			goto release_desc;
		}
		if (!buffer.xsk) {
			page = buffer.page;
			if (zx279133_rx_page_pool(page) != pool)
				u64_stats_inc(&stats->foreign_pages);
		}

		if (word1 & BIT(14)) {
			u64_stats_inc(&stats->rx_jumbo_drops);
			zx279133_stats_rx_dropped(eth, ndev);
			zx279133_stats_rx_error(eth, ndev);
			goto reuse_buffer;
		}
		if (word1 & BIT(15)) {
			u64_stats_inc(&stats->rx_descriptor_flag_drops);
			zx279133_stats_rx_dropped(eth, ndev);
			goto reuse_buffer;
		}
		if (len < ETH_HLEN || len > ZX279133_IDM_RX_FRAME_LIMIT) {
			zx279133_stats_rx_error(eth, ndev);
			zx279133_stats_rx_length_error(eth, ndev);
			goto reuse_buffer;
		}
		/*
		 * A LAN port switched to WAN-type hands its frames for the CPU
		 * to the WAN queues, whole, with its transport VID in word 1.
		 * Native mixed-port boards do not use RTL8372N transport VIDs;
		 * queue < 8 is always the LAN PPU path (PC 10) and queue >= 8
		 * is always the WAN PPU path (PC 554).
		 */
		lan_source = queue < ZX279133_LAN_RX_QUEUE_COUNT ||
			     (!eth->native_four_uni &&
			      zx279133_idm_rx_lan_vport(word1));

		if (buffer.xsk) {
			struct xdp_buff *replacement_xsk;
			struct xdp_buff *xdp = buffer.xdp;
			struct bpf_prog *xdp_prog = NULL;
			u32 act = XDP_PASS;

			replacement_xsk = xsk_buff_alloc(eth->xsk_pool);
			if (replacement_xsk) {
				if (zx279133_idm_rx_post_xsk(eth, replacement_xsk)) {
					u64_stats_inc(&stats->rx_refill_post_failures);
					xsk_buff_free(replacement_xsk);
					replacement_xsk = NULL;
				} else {
					refill++;
				}
			} else {
				u64_stats_inc(&stats->rx_page_alloc_failures);
			}

			xsk_buff_set_size(xdp, len);
			xsk_buff_dma_sync_for_cpu(xdp);
			data = xdp->data;
			if (!lan_source)
				xdp_prog = rcu_dereference_bh(eth->xdp_prog);
			if (xdp_prog) {
				xdp_ran = true;
				act = bpf_prog_run_xdp(xdp_prog, xdp);
			}

			switch (act) {
			case XDP_PASS:
				if (xdp_prog)
					u64_stats_inc(&stats->xdp_pass);
				data = xdp->data;
				len = xdp->data_end - xdp->data;
				break;
			case XDP_TX:
				if (!zx279133_xsk_rx_enqueue(eth, xdp)) {
					u64_stats_inc(&stats->xdp_tx);
					*xdp_tx = true;
					goto release_desc;
				}
				u64_stats_inc(&stats->xdp_aborted);
				trace_xdp_exception(ndev, xdp_prog, act);
				goto xsk_recycle;
			case XDP_REDIRECT:
				if (!xdp_do_redirect(ndev, xdp, xdp_prog)) {
					u64_stats_inc(&stats->xdp_redirect);
					*xdp_redirect = true;
					goto release_desc;
				}
				u64_stats_inc(&stats->xdp_aborted);
				trace_xdp_exception(ndev, xdp_prog, act);
				goto xsk_recycle;
			case XDP_ABORTED:
				u64_stats_inc(&stats->xdp_aborted);
				trace_xdp_exception(ndev, xdp_prog, act);
				goto xsk_recycle;
			case XDP_DROP:
				u64_stats_inc(&stats->xdp_drop);
				goto xsk_recycle;
			default:
				u64_stats_inc(&stats->xdp_aborted);
				bpf_warn_invalid_xdp_action(ndev, xdp_prog, act);
				trace_xdp_exception(ndev, xdp_prog, act);
				goto xsk_recycle;
			}

			skb = napi_alloc_skb(napi, len + VLAN_HLEN + NET_IP_ALIGN);
			if (skb) {
				skb_reserve(skb, NET_IP_ALIGN);
				memcpy(skb_put(skb, len), data, len);
			} else {
				u64_stats_inc(&stats->rx_skb_alloc_failures);
				zx279133_stats_rx_dropped(eth, ndev);
			}

xsk_recycle:
			if (replacement_xsk) {
				xsk_buff_free(xdp);
			} else {
				zx279133_idm_rx_sync_xsk_for_device(eth, xdp);
				if (zx279133_idm_rx_post_xsk(eth, xdp)) {
					u64_stats_inc(&stats->rx_refill_post_failures);
					xsk_buff_free(xdp);
					zx279133_stats_rx_error(eth, ndev);
				} else {
					refill++;
				}
			}
			goto deliver_skb;
		}

		replacement = page_pool_dev_alloc_pages(pool);
		if (!replacement) {
			u64_stats_inc(&stats->rx_page_alloc_failures);
		} else if (zx279133_idm_rx_post_page(eth, replacement)) {
			u64_stats_inc(&stats->rx_refill_post_failures);
			zx279133_rx_recycle_page(replacement);
			replacement = NULL;
		}
		if (replacement) {
			refill++;
		}
		page_pool_dma_sync_for_cpu(zx279133_rx_page_pool(page), page, 0, len);
		zx279133_idm_rx_prefetch_payload(page);
		data = page_address(page) + ZX279133_IDM_RX_PAYLOAD_OFFSET;

		if (!lan_source &&
		    (!eth->native_four_uni ||
		     ((word1 >> 16) & 0x3f) == zx279133_tx_port)) {
			struct bpf_prog *xdp_prog =
				rcu_dereference_bh(eth->xdp_prog);

			if (xdp_prog) {
				struct xdp_buff xdp;
				u32 act;

				xdp_init_buff(&xdp, ZX279133_RX_PAGE_SIZE,
					      &eth->xdp_rxq[(queue & 7) >> 2]);
				xdp_prepare_buff(&xdp, page_address(page),
						 ZX279133_IDM_RX_PAYLOAD_OFFSET,
						 len, false);
				xdp_ran = true;
				act = bpf_prog_run_xdp(xdp_prog, &xdp);
				switch (act) {
				case XDP_PASS:
					u64_stats_inc(&stats->xdp_pass);
					data = xdp.data;
					len = xdp.data_end - xdp.data;
					break;
				case XDP_TX: {
					struct xdp_frame *xdpf;

					xdpf = xdp_convert_buff_to_frame(&xdp);
					if (xdpf && !zx279133_xdp_enqueue(eth, xdpf)) {
						u64_stats_inc(&stats->xdp_tx);
						*xdp_tx = true;
						goto release_desc;
					}
					u64_stats_inc(&stats->xdp_aborted);
					trace_xdp_exception(ndev, xdp_prog, act);
					if (xdpf) {
						xdp_return_frame(xdpf);
						goto release_desc;
					}
					goto xdp_recycle;
				}
				case XDP_REDIRECT:
					if (!xdp_do_redirect(ndev, &xdp, xdp_prog)) {
						u64_stats_inc(&stats->xdp_redirect);
						*xdp_redirect = true;
						goto release_desc;
					}
					u64_stats_inc(&stats->xdp_aborted);
					trace_xdp_exception(ndev, xdp_prog, act);
					goto xdp_recycle;
				case XDP_ABORTED:
					u64_stats_inc(&stats->xdp_aborted);
					trace_xdp_exception(ndev, xdp_prog, act);
					goto xdp_recycle;
				case XDP_DROP:
					u64_stats_inc(&stats->xdp_drop);
					goto xdp_recycle;
				default:
					u64_stats_inc(&stats->xdp_aborted);
					bpf_warn_invalid_xdp_action(ndev, xdp_prog,
								    act);
					trace_xdp_exception(ndev, xdp_prog, act);
					goto xdp_recycle;
				}
			}
		}

		if (replacement) {
			skb = napi_build_skb(page_address(page),
					     ZX279133_RX_PAGE_SIZE);
			if (!skb) {
				u64_stats_inc(&stats->rx_skb_alloc_failures);
				zx279133_stats_rx_dropped(eth, ndev);
				zx279133_rx_recycle_page(page);
				goto release_desc;
			}
			skb_mark_for_recycle(skb);
			skb_reserve(skb, data - page_address(page));
			skb_put(skb, len);
		} else {
			u64_stats_inc(&stats->rx_copy_fallbacks);
			skb = napi_alloc_skb(napi, len + VLAN_HLEN + NET_IP_ALIGN);
			if (skb) {
				skb_reserve(skb, NET_IP_ALIGN);
				memcpy(skb_put(skb, len), data, len);
			} else {
				u64_stats_inc(&stats->rx_skb_alloc_failures);
				zx279133_stats_rx_dropped(eth, ndev);
			}
			zx279133_idm_rx_sync_for_device(eth, page, len);
			if (zx279133_idm_rx_post_page(eth, page)) {
				u64_stats_inc(&stats->rx_refill_post_failures);
				zx279133_rx_recycle_page(page);
				zx279133_stats_rx_error(eth, ndev);
			} else {
				refill++;
			}
		}

deliver_skb:
		if (skb) {
			struct net_device *rx_ndev = ndev;
			struct net_device *native_ndev = READ_ONCE(eth->lan_ndev);
			bool lan_dsa_active, native_lan, trace_fixture = false, native_held = false;
			u32 metadata[4];
			u8 before[128];
			unsigned int before_len = 0, restored = 0;
			int m;

			if (eth->native_four_uni) {
				u16 src_ppu = (word1 >> 16) & 0x3f;

				if (READ_ONCE(eth->native_lan2_smac)) {
					for (m = 0; m < 4; m++)
						metadata[m] = le32_to_cpu(READ_ONCE(desc->metadata[m]));
					trace_fixture = zx279133_native_rx_fixture(skb, metadata[0]);
					if (trace_fixture) {
						before_len = min_t(unsigned int, skb_headlen(skb), sizeof(before));
						memcpy(before, skb->data, before_len);
					}
				}
				if (queue < ZX279133_LAN_RX_QUEUE_COUNT) {
					restored = zx279133_idm_rx_restore_lan_l2(
						skb, le32_to_cpu(READ_ONCE(desc->metadata[0])));
					len += restored;
				}
				if (src_ppu >= 1 && src_ppu <= zx279133_tx_port) {
					if (queue < ZX279133_LAN_RX_QUEUE_COUNT)
						atomic64_inc(&eth->native_rx_lanq[src_ppu]);
					else
						atomic64_inc(&eth->native_rx_wanq[src_ppu]);
				}
				if (src_ppu == zx279133_tx_port) {
					rx_ndev = eth->ndev;
					if (!netif_running(rx_ndev)) {
						zx279133_stats_rx_dropped(eth, rx_ndev);
						dev_kfree_skb_any(skb);
						goto release_desc;
					}
				} else if (src_ppu >= 1 && src_ppu <= ZX279133_NATIVE_PORTS) {
					native_ndev = zx279133_native_rx_get(eth, src_ppu);
					if (!native_ndev) {
						zx279133_stats_rx_dropped(eth, eth->ndev);
						dev_kfree_skb_any(skb);
						goto release_desc;
					}
					native_held = true;
					rx_ndev = native_ndev;
				} else if (!lan_source) {
					unsigned int primary =
						zx279133_native_primary_wan_ppu(eth);

					if (primary >= 1 && primary <= ZX279133_NATIVE_PORTS) {
						native_ndev = zx279133_native_rx_get(eth, primary);
						if (native_ndev) {
							native_held = true;
							rx_ndev = native_ndev;
						} else {
							rx_ndev = eth->ndev;
						}
					} else {
						rx_ndev = eth->ndev;
					}
				} else {
					zx279133_stats_rx_dropped(eth, eth->ndev);
					dev_kfree_skb_any(skb);
					goto release_desc;
				}
				native_lan = queue < ZX279133_LAN_RX_QUEUE_COUNT;
				if (trace_fixture)
					zx279133_native_rx_trace(eth, queue, desc_index, word1,
						metadata, lan_source, native_lan, restored,
						before, before_len, skb);
			} else {
				lan_dsa_active = READ_ONCE(eth->lan_dsa_active);
				native_lan = lan_source && !lan_dsa_active &&
					READ_ONCE(eth->native_lan2_smac) &&
					READ_ONCE(eth->lan_datapath_ready) &&
					READ_ONCE(eth->native_lan2_ready) &&
					native_ndev && netif_running(native_ndev);
				trace_fixture = false;
				if (READ_ONCE(eth->native_lan2_smac)) {
					for (m = 0; m < 4; m++)
						metadata[m] = le32_to_cpu(READ_ONCE(desc->metadata[m]));
					trace_fixture = zx279133_native_rx_fixture(skb, metadata[0]);
					if (trace_fixture) {
						before_len = min_t(unsigned int, skb_headlen(skb), sizeof(before));
						memcpy(before, skb->data, before_len);
					}
				}
				/* Factory CPU RX queues 0..7 belong to the external switch;
				 * queues 8..15 belong to the other CPU datapath group. Unlike the
				 * parsed descriptor fields, that split remains stable when CPU8
				 * strips the LAN transport VLAN before PPU.
				 */
				if (queue < ZX279133_LAN_RX_QUEUE_COUNT) {
					restored = zx279133_idm_rx_restore_lan_l2(
						skb, le32_to_cpu(READ_ONCE(desc->metadata[0])));
					len += restored;
				}
				if (trace_fixture)
					zx279133_native_rx_trace(eth, queue, desc_index, word1,
						metadata, lan_source, native_lan, restored,
						before, before_len, skb);
				if (native_lan) {
					/* A native UNI child is not an external DSA conduit. */
					rx_ndev = native_ndev;
				} else if (lan_source && !lan_dsa_active) {
					if (eth->lan_ndev)
						zx279133_stats_rx_dropped(eth, eth->lan_ndev);
					dev_kfree_skb_any(skb);
					goto release_desc;
				}

				if (lan_dsa_active && lan_source && eth->lan_ndev) {
					u16 transport_vid = zx279133_idm_rx_lan_vport(word1);
					bool dsa_header = false;

					/* The tag is gone: the port comes from word 1. */
					if (!transport_vid)
						transport_vid = ZX279133_LAN_VID;

					rx_ndev = eth->lan_ndev;
					if (len >= ETH_HLEN &&
					    ((struct ethhdr *)skb->data)->h_proto ==
					    htons(ETH_P_REALTEK))
						dsa_header = true;
					else if (len >= sizeof(struct vlan_ethhdr))
						dsa_header = zx279133_idm_rx_preserve_dsa_vlan(
							(struct vlan_ethhdr *)skb->data);
					/* Native Realtek and VLAN-based DSA headers are already
					 * complete. Only synthesize the legacy transport tag for
					 * a genuinely untagged legacy frame.
					 */
					if (!dsa_header)
						zx279133_idm_rx_put_vlan(skb, transport_vid);
				}
			}
			if (!native_lan && !xdp_ran && (rx_ndev->features & NETIF_F_RXCSUM) &&
			    zx279133_idm_rx_parsed(eth, word1, lan_source) &&
			    zx279133_idm_rx_l4_valid(skb)) {
				skb->ip_summed = CHECKSUM_UNNECESSARY;
				u64_stats_inc(&stats->rx_hw_csum_packets);
			}
			/* The terminal PPU program marks only parsed transport tuples.
			 * XDP may have changed that tuple before XDP_PASS delivery.
			 */
			if (!native_lan && !xdp_ran && eth->rx_hash_active &&
			    (rx_ndev->features & NETIF_F_RXHASH) &&
			    (le32_to_cpu(READ_ONCE(desc->metadata[3])) & BIT(31)) &&
			    zx279133_idm_rx_l4_valid(skb)) {
				skb_set_hash(skb, le32_to_cpu(READ_ONCE(desc->metadata[2])),
					     PKT_HASH_TYPE_L4);
				u64_stats_inc(&stats->rx_hw_hash_packets);
			}
			skb_record_rx_queue(skb, eth->xsk_pool ? 0 : (queue & 7) >> 2);
			skb->protocol = eth_type_trans(skb, rx_ndev);
			napi_gro_receive(napi, skb);
			dev_sw_netstats_rx_add(rx_ndev, len);
			if (native_held)
				dev_put(native_ndev);
		}
		goto release_desc;

xdp_recycle:
		if (replacement) {
			zx279133_rx_recycle_page(page);
			goto release_desc;
		}
		zx279133_idm_rx_sync_for_device(eth, page, len);

reuse_buffer:
		if (buffer.xsk) {
			if (zx279133_idm_rx_post_xsk(eth, buffer.xdp)) {
				u64_stats_inc(&stats->rx_refill_post_failures);
				xsk_buff_free(buffer.xdp);
				zx279133_stats_rx_error(eth, ndev);
			} else {
				refill++;
			}
			goto release_desc;
		}

		if (zx279133_idm_rx_post_page(eth, page)) {
			u64_stats_inc(&stats->rx_refill_post_failures);
			zx279133_rx_recycle_page(page);
			zx279133_stats_rx_error(eth, ndev);
		} else {
			refill++;
		}

release_desc:
		if (refill == refill_before) {
			spin_lock_bh(&eth->rx_buffer_lock);
			u64_stats_inc(&stats->rx_refill_shortfalls);
			if (WARN_ON_ONCE(eth->rx_refill_deficit >=
					 ZX279133_IDM_RX_BUFFER_COUNT)) {
				eth->rx_refill_deficit =
					ZX279133_IDM_RX_BUFFER_COUNT;
			} else {
				eth->rx_refill_deficit++;
				if (eth->rx_refill_deficit >
				    eth->rx_refill_deficit_high_water)
					eth->rx_refill_deficit_high_water =
						eth->rx_refill_deficit;
			}
			spin_unlock_bh(&eth->rx_buffer_lock);
		}
		WRITE_ONCE(desc->address, 0);
		rx_work++;
	}

	if (rx_work) {
		dma_wmb();
		writel(rx_work | (queue << 12), idm + ZX279133_IDM_RX_RELEASE);
		u64_stats_add(&stats->rx_release_published, rx_work);
		u64_stats_add(&stats->rx_queue_descs[queue], rx_work);
		u64_stats_add(&stats->rx_refill_published,
			      zx279133_idm_rx_flush_refill(eth));
	}

	return rx_work;
}

static int zx279133_idm_rx_alloc_post(struct zx279133_eth *eth)
{
	struct xdp_buff *xdp;
	struct page *page;
	int ret;

	if (eth->xsk_pool) {
		xdp = xsk_buff_alloc(eth->xsk_pool);
		if (!xdp)
			return -ENOMEM;
		ret = zx279133_idm_rx_post_xsk(eth, xdp);
		if (ret)
			xsk_buff_free(xdp);
		return ret;
	}

	page = page_pool_dev_alloc_pages(eth->rx_page_pool);
	if (!page)
		return -ENOMEM;
	ret = zx279133_idm_rx_post_page(eth, page);
	if (ret)
		zx279133_rx_recycle_page(page);
	return ret;
}

static unsigned int zx279133_idm_rx_recover_refill(struct zx279133_eth *eth)
{
	struct zx279133_rx_stats *stats = &eth->rx_stats[0];
	unsigned int recovered = 0;

	if (!READ_ONCE(eth->rx_refill_deficit))
		return 0;
	u64_stats_inc(&stats->rx_refill_recovery_attempts);
	while (recovered < ZX279133_RX_REFILL_RECOVERY_BATCH) {
		spin_lock_bh(&eth->rx_buffer_lock);
		if (!eth->rx_refill_deficit) {
			spin_unlock_bh(&eth->rx_buffer_lock);
			break;
		}
		if (eth->rx_page_map_count >= ZX279133_IDM_RX_BUFFER_COUNT) {
			spin_unlock_bh(&eth->rx_buffer_lock);
			u64_stats_inc(&stats->rx_refill_recovery_failures);
			break;
		}
		eth->rx_refill_deficit--;
		spin_unlock_bh(&eth->rx_buffer_lock);
		if (zx279133_idm_rx_alloc_post(eth)) {
			spin_lock_bh(&eth->rx_buffer_lock);
			eth->rx_refill_deficit++;
			spin_unlock_bh(&eth->rx_buffer_lock);
			u64_stats_inc(&stats->rx_page_alloc_failures);
			u64_stats_inc(&stats->rx_refill_recovery_failures);
			break;
		}
		recovered++;
	}
	u64_stats_add(&stats->rx_refill_published,
		      zx279133_idm_rx_flush_refill(eth));
	u64_stats_add(&stats->rx_refill_recovery_pages, recovered);
	if (eth->xsk_pool && xsk_uses_need_wakeup(eth->xsk_pool)) {
		if (READ_ONCE(eth->rx_refill_deficit))
			xsk_set_rx_need_wakeup(eth->xsk_pool);
		else
			xsk_clear_rx_need_wakeup(eth->xsk_pool);
	}
	return recovered;
}

void zx279133_idm_rx_refill_work(struct work_struct *work)
{
	struct zx279133_eth *eth =
		container_of(to_delayed_work(work), struct zx279133_eth,
			     rx_refill_work);

	if (!READ_ONCE(eth->rx_running) || !READ_ONCE(eth->napi_enabled) ||
	    !READ_ONCE(eth->rx_refill_deficit))
		return;

	atomic64_inc(&eth->rx_refill_retry_work_runs);
	napi_schedule(&eth->napi);
}

static const u8 zx279133_idm_rx_poll_order[ZX279133_IDM_CPU_RX_QUEUES] = {
	7, 15, 6, 14, 5, 13, 4, 12, 3, 11, 2, 10, 1, 9, 0, 8,
};

static int zx279133_idm_rx_poll_group(struct zx279133_eth *eth,
				      struct napi_struct *napi,
				      unsigned int group, int budget)
{
	struct zx279133_rx_stats *stats = &eth->rx_stats[group];
	bool xdp_redirect = false;
	bool xdp_tx = false;
	bool xsk = !!eth->xsk_pool;
	u32 mask = xsk ? ZX279133_IDM_NAPI_MASK :
		   group ? ZX279133_IDM_DIRECT_RX_MASK : ZX279133_IDM_LOCAL_MASK;
	unsigned int cpu = raw_smp_processor_id();
	u8 cursor = eth->rx_poll_cursor[group];
	int work = 0;
	int scanned;

	if (unlikely(!budget)) {
		spin_lock_bh(&eth->tx_lock);
		zx279133_idm_tx_reclaim_locked(eth);
		spin_unlock_bh(&eth->tx_lock);
		if (!group)
			zx279133_xsk_tx(eth);
		return 0;
	}

	u64_stats_update_begin(&stats->syncp);
	u64_stats_inc(&stats->rx_napi_polls);
	if (cpu < ARRAY_SIZE(stats->cpu_polls))
		u64_stats_inc(&stats->cpu_polls[cpu]);
	if (atomic_fetch_or(BIT(group), &eth->rx_poll_active) & BIT(!group))
		u64_stats_inc(&stats->overlaps);
	/* A common hardware supply can deliver a page from the other pool. */
	xdp_set_return_frame_no_direct();
	for (scanned = 0;
	     scanned < ARRAY_SIZE(zx279133_idm_rx_poll_order) && work < budget;
	     scanned++) {
		u8 queue = zx279133_idm_rx_poll_order[cursor];
		u32 packed;
		u16 count;

		cursor = (cursor + 1) &
			 (ARRAY_SIZE(zx279133_idm_rx_poll_order) - 1);
		if (!(mask & BIT(queue)))
			continue;
		packed = zx279133_idm_rx_count(eth, queue & 7);
		count = queue < 8 ? packed & 0xffff : packed >> 16;
		count = min_t(u16, count, budget - work);
		if (count)
			work += zx279133_idm_rx_process_queue(eth, napi, queue,
							      count, &xdp_tx,
							      &xdp_redirect);
	}
	eth->rx_poll_cursor[group] = cursor;
	if (xdp_tx)
		zx279133_xdp_flush(eth);
	if (xdp_redirect)
		xdp_do_flush();
	xdp_clear_return_frame_no_direct();

	spin_lock_bh(&eth->tx_lock);
	zx279133_idm_tx_reclaim_locked(eth);
	spin_unlock_bh(&eth->tx_lock);
	if (!group) {
		zx279133_xsk_tx(eth);
		zx279133_idm_rx_recover_refill(eth);
	}
	if (READ_ONCE(eth->rx_refill_deficit) &&
	    READ_ONCE(eth->rx_page_map_count) < ZX279133_IDM_RX_BUFFER_COUNT &&
	    READ_ONCE(eth->rx_running))
		mod_delayed_work(system_wq, &eth->rx_refill_work,
				 msecs_to_jiffies(ZX279133_RX_REFILL_RETRY_MS));

	u64_stats_add(&stats->rx_napi_work, work);
	if (work >= budget)
		u64_stats_inc(&stats->rx_napi_budget_exhaustions);
	atomic_andnot(BIT(group), &eth->rx_poll_active);
	u64_stats_update_end(&stats->syncp);
	if (work < budget && napi_complete_done(napi, work)) {
		unsigned long flags;

		spin_lock_irqsave(&eth->irq_lock, flags);
		if (eth->rx_running)
			zx279133_idm_set_masked(eth, mask, false);
		spin_unlock_irqrestore(&eth->irq_lock, flags);
	}
	return work;
}

int zx279133_idm_rx_poll(struct napi_struct *napi, int budget)
{
	struct zx279133_eth *eth = container_of(napi, struct zx279133_eth, napi);

	return zx279133_idm_rx_poll_group(eth, napi, 0, budget);
}

int zx279133_idm_lan_rx_poll(struct napi_struct *napi, int budget)
{
	struct zx279133_eth *eth = container_of(napi, struct zx279133_eth,
					       lan_napi);

	return zx279133_idm_rx_poll_group(eth, napi, 1, budget);
}

irqreturn_t zx279133_idm_rx_irq(int irq, void *data)
{
	struct zx279133_eth *eth = data;
	unsigned long flags;
	bool running;

	atomic64_inc(&eth->rx_irq_count);
	spin_lock_irqsave(&eth->irq_lock, flags);
	running = eth->rx_running;
	zx279133_idm_set_masked(eth, ZX279133_IDM_DIRECT_RX_MASK, true);
	spin_unlock_irqrestore(&eth->irq_lock, flags);

	if (running)
		napi_schedule_irqoff(eth->xsk_pool ? &eth->napi : &eth->lan_napi);

	return IRQ_HANDLED;
}

irqreturn_t zx279133_idm_local_irq(int irq, void *data)
{
	struct zx279133_eth *eth = data;
	unsigned long flags;
	bool running;

	atomic64_inc(&eth->idm_local_irq_count);
	spin_lock_irqsave(&eth->irq_lock, flags);
	running = eth->rx_running;
	zx279133_idm_set_masked(eth, ZX279133_IDM_LOCAL_MASK, true);
	spin_unlock_irqrestore(&eth->irq_lock, flags);

	if (running)
		napi_schedule_irqoff(&eth->napi);

	return IRQ_HANDLED;
}

static void zx279133_idm_rx_put_active_pages(struct zx279133_eth *eth)
{
	unsigned int i;

	for (i = 0; i < ZX279133_IDM_RX_PAGE_MAP_SIZE; i++) {
		struct zx279133_rx_page_entry *entry = &eth->rx_page_map[i];

		if (!entry->page)
			continue;
		if (entry->xsk)
			xsk_buff_free(entry->xdp);
		else
			zx279133_rx_recycle_page(entry->page);
		entry->page = NULL;
		entry->key = 0;
		entry->xsk = false;
	}
	eth->rx_page_map_count = 0;
}

int zx279133_idm_rx_prepare(struct zx279133_eth *eth)
{
	size_t desc_size = sizeof(struct zx279133_idm_desc) *
			   ZX279133_IDM_RX_QUEUES * ZX279133_IDM_RX_RING_SIZE;
	unsigned int i;
	int ret;

	if (WARN_ON(eth->rx_page_map_count))
		zx279133_idm_rx_put_active_pages(eth);
	memset(eth->rx_descs, 0, desc_size);
	memset(eth->rx_normal_bp, 0, ZX279133_IDM_FREE_RING_SIZE);
	memset(eth->rx_cons, 0, sizeof(eth->rx_cons));
	eth->rx_bp_prod = 0;
	memset(eth->rx_poll_cursor, 0, sizeof(eth->rx_poll_cursor));
	eth->rx_refill_pending = 0;
	eth->rx_refill_deficit = 0;

	for (i = 0; i < ZX279133_IDM_RX_BUFFER_COUNT; i++) {
		ret = zx279133_idm_rx_alloc_post(eth);
		if (!ret)
			continue;
		if (!eth->xsk_pool)
			goto err_put_pages;
		break;
	}

	zx279133_idm_rx_flush_refill(eth);
	eth->rx_refill_deficit = ZX279133_IDM_RX_BUFFER_COUNT - i;
	if (eth->rx_refill_deficit > eth->rx_refill_deficit_high_water)
		eth->rx_refill_deficit_high_water = eth->rx_refill_deficit;
	if (eth->xsk_pool && xsk_uses_need_wakeup(eth->xsk_pool)) {
		if (eth->rx_refill_deficit)
			xsk_set_rx_need_wakeup(eth->xsk_pool);
		else
			xsk_clear_rx_need_wakeup(eth->xsk_pool);
	}
	eth->rx_prepared = true;
	return 0;

err_put_pages:
	zx279133_idm_rx_put_active_pages(eth);
	return ret;
}

void zx279133_idm_rx_release(struct zx279133_eth *eth)
{
	cancel_delayed_work_sync(&eth->rx_refill_work);
	zx279133_idm_rx_put_active_pages(eth);
	eth->rx_prepared = false;
}

void zx279133_idm_tx_flush_queue_locked(struct zx279133_eth *eth,
					unsigned int queue)
{
	struct zx279133_tx_ring *tx = &eth->tx[queue];
	u32 count = tx->notify_pending;

	if (!count)
		return;
	/* Vendor idm_cpu_nb_tx_update() requires DSB ST before publication. */
	wmb();
	writel(count << ZX279133_IDM_TX_DOORBELL_COUNT_SHIFT,
	       eth->base + ZX279133_IDM_BASE +
	       zx279133_idm_tx_doorbell_reg(ZX279133_IDM_CPU_TX_FIRST + queue));
	tx->notify_pending = 0;
	tx->submitted += count;
	eth->tx_doorbell_writes++;
	eth->tx_doorbell_descs += count;
}

void zx279133_idm_tx_flush_locked(struct zx279133_eth *eth)
{
	int i;

	for (i = 0; i < ZX279133_CPU_TX_QUEUES; i++)
		zx279133_idm_tx_flush_queue_locked(eth, i);
}

struct zx279133_bql_batch {
	struct net_device *ndev;
	u32 bytes;
	u16 packets;
};

static void zx279133_bql_flush(struct zx279133_bql_batch *batch,
			      unsigned int queue)
{
	u16 refs = batch->packets;

	if (!refs)
		return;
	netdev_tx_completed_queue(netdev_get_tx_queue(batch->ndev, queue),
				  refs, batch->bytes);
	/* One reference was acquired for every successfully submitted SKB. */
	while (refs--)
		dev_put(batch->ndev);
	memset(batch, 0, sizeof(*batch));
}

static void zx279133_bql_add(struct zx279133_bql_batch *batch,
			    struct net_device *ndev, unsigned int queue,
			    u32 bytes)
{
	/* Consecutive-owner runs avoid any bound on the number of children. */
	if (batch->ndev && batch->ndev != ndev)
		zx279133_bql_flush(batch, queue);
	batch->ndev = ndev;
	batch->bytes += bytes;
	batch->packets++;
}

unsigned int zx279133_idm_tx_reclaim_queue_locked(struct zx279133_eth *eth,
						  unsigned int queue)
{
	struct zx279133_tx_ring *tx = &eth->tx[queue];
	u32 done_reg = zx279133_idm_tx_done_reg(ZX279133_IDM_CPU_TX_FIRST + queue);
	u16 done = readl(eth->base + ZX279133_IDM_BASE + done_reg) & 0xffff;
	u16 completed = done - tx->done;
	u16 reclaimed;
	struct zx279133_bql_batch batch = {};
	u16 xsk_completed = 0;

	eth->tx_reclaim_polls++;
	if (completed > tx->pending) {
		if (net_ratelimit())
			netdev_warn(eth->ndev,
				    "TX queue %u: invalid completion delta %u (pending %u)\n",
				    queue, completed, tx->pending);
		completed = tx->pending;
	}
	tx->done = done;
	reclaimed = completed;

	while (completed--) {
		struct zx279133_tx_slot *slot =
			&tx->slots[tx->consumer];

		if (slot->skb) {
			struct net_device *ndev = slot->ndev;

			if (slot->dma_mapped)
				dma_unmap_single(eth->dev, slot->dma, slot->len,
						 DMA_TO_DEVICE);
			if (WARN_ON_ONCE(!ndev)) {
				/* Missing owner is corruption, not a parent-owned SKB. */
				WRITE_ONCE(eth->tx_stopping, true);
				if (eth->native_four_uni)
					WRITE_ONCE(eth->native_faulted, true);
			} else {
				dev_sw_netstats_tx_add(ndev, 1, slot->len);
				zx279133_bql_add(&batch, ndev, queue, slot->len);
			}
			dev_consume_skb_any(slot->skb);
		} else if (slot->xdpf) {
			if (slot->dma_mapped)
				dma_unmap_single(eth->dev, slot->dma, slot->len,
						 DMA_TO_DEVICE);
			dev_sw_netstats_tx_add(eth->ndev, 1, slot->len);
			xdp_return_frame(slot->xdpf);
		} else if (slot->xsk_rx) {
			dev_sw_netstats_tx_add(eth->ndev, 1, slot->len);
			xsk_buff_free(slot->xsk_rx);
		} else if (slot->xsk_tx) {
			dev_sw_netstats_tx_add(eth->ndev, 1, slot->len);
			xsk_completed++;
		}
		memset(slot, 0, sizeof(*slot));
		tx->consumer = (tx->consumer + 1) &
					   (ZX279133_IDM_TX_DEPTH - 1);
		tx->pending--;
	}

	/* Each report belongs to the original (netdev, queue) pair. */
	zx279133_bql_flush(&batch, queue);
	tx->completed += reclaimed;
	if (xsk_completed)
		xsk_tx_completed(eth->xsk_pool, xsk_completed);

	if (!READ_ONCE(eth->tx_stopping) &&
	    tx->pending < ZX279133_IDM_TX_DEPTH - 1) {
		if (__netif_subqueue_stopped(eth->ndev, queue))
			netif_wake_subqueue(eth->ndev, queue);
		if ((READ_ONCE(eth->datapath_users) &
		     ZX279133_DATAPATH_USER_LAN) &&
		    READ_ONCE(eth->lan_datapath_ready) && eth->lan_ndev &&
		    netif_running(eth->lan_ndev) &&
		    __netif_subqueue_stopped(eth->lan_ndev, queue))
			netif_wake_subqueue(eth->lan_ndev, queue);
	}

	if (!READ_ONCE(eth->tx_stopping) && tx->pending < ZX279133_IDM_TX_DEPTH - 1)
		zx279133_native_wake_queue(eth, queue);
	return reclaimed;
}

unsigned int zx279133_idm_tx_reclaim_locked(struct zx279133_eth *eth)
{
	unsigned int reclaimed = 0;
	int i;

	for (i = 0; i < ZX279133_CPU_TX_QUEUES; i++)
		reclaimed += zx279133_idm_tx_reclaim_queue_locked(eth, i);
	return reclaimed;
}

void zx279133_idm_tx_reclaim_work(struct work_struct *work)
{
	struct zx279133_eth *eth =
		container_of(to_delayed_work(work), struct zx279133_eth,
			     tx_reclaim_work);
	unsigned int reclaimed = 0;
	bool rearm = false;

	spin_lock_bh(&eth->tx_lock);
	if (!READ_ONCE(eth->tx_stopping) && eth->tx_prepared &&
	    READ_ONCE(eth->hardware_prepared)) {
		eth->tx_reclaim_work_runs++;
		zx279133_idm_tx_flush_locked(eth);
		reclaimed = zx279133_idm_tx_reclaim_locked(eth);
		eth->tx_reclaim_work_packets += reclaimed;
		rearm = zx279133_idm_tx_pending(eth);
	}
	spin_unlock_bh(&eth->tx_lock);
	zx279133_xsk_tx(eth);

	if (rearm && !READ_ONCE(eth->tx_stopping))
		mod_delayed_work(system_wq, &eth->tx_reclaim_work,
				 msecs_to_jiffies(ZX279133_TX_RECLAIM_DELAY_MS));
}

bool zx279133_idm_tx_drain(struct zx279133_eth *eth)
{
	unsigned long timeout = jiffies + msecs_to_jiffies(100);

	do {
		spin_lock_bh(&eth->tx_lock);
		zx279133_idm_tx_flush_locked(eth);
		zx279133_idm_tx_reclaim_locked(eth);
		if (!zx279133_idm_tx_pending(eth)) {
			spin_unlock_bh(&eth->tx_lock);
			return true;
		}
		spin_unlock_bh(&eth->tx_lock);
		usleep_range(100, 200);
	} while (time_before(jiffies, timeout));

	return false;
}

static const u32 zx279133_idm_cfg_offsets[] = {
	0x0000, 0x0008, 0x000c, 0x0010,
	0x0014, 0x0018, 0x001c, 0x0020, 0x0024,
	0x0028, 0x002c, 0x0030, 0x0034, 0x0038,
	0x0054, 0x0058, 0x005c, 0x0060,
	0x0070, 0x0074,
	0x0090, 0x0094,
	0x00c0, 0x0124,
	0x03fc, 0x05c0,
	/* Buffer pools, free rings, and interrupt-group configuration. */
	0x0040, 0x0044, 0x0048, 0x004c, 0x0050,
	0x006c,
	0x0104, 0x0108, 0x0118, 0x011c, 0x0408,
	0x010c, 0x0110, 0x040c,
};

/*
 * Exact CPU133 vendor-Linux idm_init() register image, recovered from
 * plat_132.ko disassembly and kernel-2b5.elf data:
 *  - control word RMW: |= 0xf0000, (v & 0xf00fffff) | 0xf00000, |= 0x3000,
 *    then = (v & 0x8fffffff) | (uIDM_RX_CFG_DEPTH << 28)
 *  - fixed: 0x054..0x060 watermarks, 0x014..0x034 = 0x800080,
 *    0x038 = 50000, 0x010 = 128, 0x090 = 20, 0x094 = 1,
 *    0x3fc = 0x0f49, 0x074 = 0x210, 0x070 = RX depth - 1,
 *    0x0c0 = descriptor mode, 0x00c = TX config depth << 16, 0x124 = 0,
 *    and the CPU133-only 0x5c0 = 7.
 */

static void zx279133_idm_tx_configure(struct zx279133_eth *eth)
{
	void __iomem *idm = eth->base + ZX279133_IDM_BASE;
	u32 value;
	int i;

	for (i = 0; i < ARRAY_SIZE(zx279133_idm_cfg_offsets); i++)
		eth->idm_cfg_saved[i] = readl(idm + zx279133_idm_cfg_offsets[i]);

	value = eth->idm_cfg_saved[0];
	value |= 0x000f0000;
	value = (value & 0xf00fffff) | 0x00f00000;
	value |= 0x00003000;
	value = (value & 0x8fffffff) | (ZX279133_IDM_RX_CFG_DEPTH << 28);
	if (zx279133_idm_cfg_bit24)
		value |= BIT(24);
	writel(value, idm + 0x0000);

	writel(lower_32_bits(eth->rx_descs_dma), idm + 0x0008);
	writel(ZX279133_IDM_TX_CFG_DEPTH << 16, idm + 0x000c);
	writel(128, idm + 0x0010);
	for (i = 0x14; i <= 0x34; i += 4)
		writel(0x00800080, idm + i);
	writel(50000, idm + 0x0038);
	writel(0x06060606, idm + 0x0054);
	writel(0x00060606, idm + 0x0058);
	writel(0x07070707, idm + 0x005c);
	writel(0x07070707, idm + 0x0060);
	writel(ZX279133_IDM_RX_QUEUE_DESC_DEPTH - 1, idm + 0x0070);
	writel(0x00000210, idm + 0x0074);
	writel(20, idm + 0x0090);
	writel(1, idm + 0x0094);
	writel(ZX279133_IDM_DESC_MODE, idm + 0x00c0);
	writel(0, idm + 0x0124);
	writel(0x00000f49, idm + 0x03fc);
	writel(7, idm + 0x05c0);

	/*
	 * Remaining vendor idm_init()/idm_cfg_int() register image: the
	 * interrupt mask/info words, the normal buffer length, the buffer
	 * pool configuration, and the normal/jumbo/extra free-ring bases. The
	 * active normal ring is DMA coherent; unused rings retain vendor offsets.
	 */
	writel(0x07ffffff, idm + 0x0040);
	writel(ZX279133_IDM_DIRECT_RX_MASK, idm + 0x0044);
	writel(0x00ff0000, idm + 0x0048);
	/* No vendor buffer-release callback is used by the page_pool path. */
	writel(0, idm + 0x004c);
	writel(ZX279133_IDM_LOCAL_MASK, idm + 0x0050);
	writel(0x000007c1, idm + 0x006c);

	writel(lower_32_bits(eth->rx_normal_bp_dma), idm + 0x0104);
	writel(lower_32_bits(eth->idm_base + ZX279133_IDM_FREE_RING1),
	       idm + 0x0108);
	writel(lower_32_bits(eth->idm_base + ZX279133_IDM_FREE_RING2),
	       idm + 0x0118);
	writel(lower_32_bits(eth->idm_base + ZX279133_IDM_FREE_RING3),
	       idm + 0x011c);
	writel(lower_32_bits(eth->idm_base + ZX279133_IDM_FREE_RING4),
	       idm + 0x0408);
	writel(0x00003d00, idm + 0x010c);
	writel(0x00003d00, idm + 0x0110);
	writel(0x00003d00, idm + 0x040c);
}

static void zx279133_idm_tx_deconfigure(struct zx279133_eth *eth)
{
	void __iomem *idm = eth->base + ZX279133_IDM_BASE;
	int i;

	for (i = 0; i < ARRAY_SIZE(zx279133_idm_cfg_offsets); i++)
		writel(eth->idm_cfg_saved[i], idm + zx279133_idm_cfg_offsets[i]);
}

int zx279133_idm_tx_prepare(struct zx279133_eth *eth)
{
	size_t size = sizeof(*eth->tx_descs) * ZX279133_IDM_TX_QUEUES *
		      ZX279133_IDM_TX_DEPTH;
	u32 ready;
	int i;

	ready = readl(eth->base + ZX279133_NP_READY);
	if ((ready & ZX279133_NP_READY_MASK) != ZX279133_NP_READY_MASK)
		return dev_err_probe(eth->dev, -EIO,
				     "NPPT handoff is not ready: %#x\n", ready);

	memset(eth->tx_descs, 0, size);

	eth->idm_tx_base_saved = readl(eth->base + ZX279133_IDM_BASE +
					ZX279133_IDM_TX_BASE);
	for (i = 0; i < ZX279133_CPU_TX_QUEUES; i++) {
		struct zx279133_tx_ring *tx = &eth->tx[i];

		tx->done = readl(eth->base + ZX279133_IDM_BASE +
				zx279133_idm_tx_done_reg(ZX279133_IDM_CPU_TX_FIRST + i)) &
			   0xffff;
		tx->producer = tx->done & (ZX279133_IDM_TX_DEPTH - 1);
		tx->consumer = tx->producer;
		tx->pending = 0;
		tx->notify_pending = 0;
		memset(tx->slots, 0, sizeof(*tx->slots) * ZX279133_IDM_TX_DEPTH);
		netdev_tx_reset_queue(netdev_get_tx_queue(eth->ndev, i));
		zx279133_native_reset_queue(eth, i);
		if (eth->lan_ndev)
			netdev_tx_reset_queue(netdev_get_tx_queue(eth->lan_ndev, i));
	}
	zx279133_idm_tx_configure(eth);
	writel(lower_32_bits(eth->tx_descs_dma),
	       eth->base + ZX279133_IDM_BASE + ZX279133_IDM_TX_BASE);
	eth->tx_prepared = true;

	return 0;
}

void zx279133_idm_tx_deactivate(struct zx279133_eth *eth)
{
	writel(eth->idm_tx_base_saved,
	       eth->base + ZX279133_IDM_BASE + ZX279133_IDM_TX_BASE);
	zx279133_idm_tx_deconfigure(eth);
}

static void zx279133_idm_tx_release_queue(struct zx279133_eth *eth,
					  unsigned int queue)
{
	struct zx279133_tx_ring *tx = &eth->tx[queue];
	struct zx279133_bql_batch batch = {};
	u16 xsk_completed = 0;

	tx->notify_pending = 0;
	while (tx->pending) {
		struct zx279133_tx_slot *slot =
			&tx->slots[tx->consumer];
		struct zx279133_tx_slot owner = *slot;

		memset(slot, 0, sizeof(*slot));
		tx->consumer = (tx->consumer + 1) &
					   (ZX279133_IDM_TX_DEPTH - 1);
		tx->pending--;
		spin_unlock_bh(&eth->tx_lock);

		if (owner.skb) {
			struct net_device *ndev = owner.ndev;

			if (owner.dma_mapped)
				dma_unmap_single(eth->dev, owner.dma, owner.len,
						 DMA_TO_DEVICE);
			if (WARN_ON_ONCE(!ndev)) {
				WRITE_ONCE(eth->tx_stopping, true);
				if (eth->native_four_uni)
					WRITE_ONCE(eth->native_faulted, true);
			} else {
				zx279133_stats_tx_dropped(eth, ndev);
				zx279133_bql_add(&batch, ndev, queue, owner.len);
			}
			dev_kfree_skb_any(owner.skb);
		} else if (owner.xdpf) {
			if (owner.dma_mapped)
				dma_unmap_single(eth->dev, owner.dma, owner.len,
						 DMA_TO_DEVICE);
			xdp_return_frame(owner.xdpf);
		} else if (owner.xsk_rx) {
			xsk_buff_free(owner.xsk_rx);
		} else if (owner.xsk_tx) {
			zx279133_stats_tx_dropped(eth, eth->ndev);
			xsk_completed++;
		}
		spin_lock_bh(&eth->tx_lock);
	}
	zx279133_bql_flush(&batch, queue);
	if (xsk_completed)
		xsk_tx_completed(eth->xsk_pool, xsk_completed);
}

void zx279133_idm_tx_release(struct zx279133_eth *eth, bool hardware_alive)
{
	int i;

	if (!eth->tx_prepared)
		return;

	spin_lock_bh(&eth->tx_lock);
	if (hardware_alive) {
		zx279133_idm_tx_flush_locked(eth);
		zx279133_idm_tx_reclaim_locked(eth);
	}
	for (i = 0; i < ZX279133_CPU_TX_QUEUES; i++)
		zx279133_idm_tx_release_queue(eth, i);
	spin_unlock_bh(&eth->tx_lock);

	if (hardware_alive)
		zx279133_idm_tx_deactivate(eth);
	eth->tx_prepared = false;
}

/* Per-child retirement: reuses unchanged real completion validation. */
unsigned int zx279133_idm_tx_owner_pending_locked(struct zx279133_eth *eth,
                                                struct net_device *ndev)
{
	unsigned int count = 0;
	unsigned int queue;

	lockdep_assert_held(&eth->tx_lock);
	for (queue = 0; queue < ZX279133_CPU_TX_QUEUES; queue++) {
		struct zx279133_tx_ring *tx = &eth->tx[queue];
		unsigned int index = tx->consumer;
		unsigned int n;

		if (WARN_ON_ONCE(tx->pending >= ZX279133_IDM_TX_DEPTH ||
				 (tx->pending && !tx->slots)))
			return UINT_MAX;
		for (n = 0; n < tx->pending; n++) {
			/* NULL selects every non-WAN owner, including corruption. */
			if (ndev ? tx->slots[index].ndev == ndev :
			    tx->slots[index].ndev != eth->ndev)
				count++;
			index = (index + 1) & (ZX279133_IDM_TX_DEPTH - 1);
		}
	}
	return count;
}

bool zx279133_idm_tx_drain_owner(struct zx279133_eth *eth,
                               struct net_device *ndev)
{
	unsigned long timeout = jiffies + msecs_to_jiffies(100);
	bool retired;

	do {
		spin_lock_bh(&eth->tx_lock);
		if (READ_ONCE(eth->native_faulted)) {
			spin_unlock_bh(&eth->tx_lock);
			return false;
		}
		zx279133_idm_tx_flush_locked(eth);
		zx279133_idm_tx_reclaim_locked(eth);
		retired = !READ_ONCE(eth->native_faulted) &&
			  !zx279133_idm_tx_owner_pending_locked(eth, ndev);
		spin_unlock_bh(&eth->tx_lock);
		if (retired)
			return true;
		usleep_range(100, 200);
	} while (time_before(jiffies, timeout));

	return false;
}
