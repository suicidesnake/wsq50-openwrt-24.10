// SPDX-License-Identifier: GPL-2.0 OR ISC
/*
 * Runtime fix for the built-in ipqess (IPQ4019 ethernet) driver.
 *
 * Replaces the TX/RX poll functions, ndo_start_xmit and the refill work of the
 * running driver. Nothing is unbound and nothing is written to flash: removing
 * the module or rebooting brings the original code back.
 *
 * The functions below are copies of the driver in OpenWrt b1a5dd519a with the
 * fixes applied. The module depends on the layout of struct ipqess and must be
 * built against exactly the kernel that it is loaded into.
 */
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/dsa/oob.h>
#include <linux/if_vlan.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/module.h>
#include <linux/phylink.h>
#include <linux/platform_device.h>
#include <linux/rtnetlink.h>
#include <linux/skbuff.h>
#include <linux/tcp.h>
#include <linux/workqueue.h>
#include <net/checksum.h>
#include <net/dsa.h>
#include <net/ip6_checksum.h>

#include "ipqess.h"

#define IPQESS_RRD_SIZE		16
#define IPQESS_NEXT_IDX(X, Y)	(((X) + 1) & ((Y) - 1))
#define IPQESS_RX_FIRST_SIZE	(IPQESS_RX_HEAD_BUFF_SIZE - IPQESS_RRD_SIZE)
#define HOLD_SIZE		64

static bool hotfix_exiting;

/* Every counter is a case that the original code does not handle */
#define COUNTER(name, desc)					\
	static unsigned long name;				\
	module_param(name, ulong, 0444);			\
	MODULE_PARM_DESC(name, desc)

COUNTER(tx_stale_slot, "TX slots reused before they were cleaned");
COUNTER(rx_invalid, "RX buffers completed without a valid descriptor");
COUNTER(rx_late_dma, "held RX buffers that the hardware wrote to afterwards");
COUNTER(rx_partial, "RX packets seen before all their buffers were complete");
COUNTER(rx_bad_length, "RX descriptor count and length that do not match");
COUNTER(rx_no_buffer, "RX completions without a buffer");
COUNTER(rx_no_tag, "RX packets dropped without memory for the port tag");

#define ipqess_note(counter, msg)				\
	do {							\
		counter++;					\
		if (net_ratelimit())				\
			pr_warn("%s (%lu)\n", msg, counter);	\
	} while (0)

static void ipqess_w32(struct ipqess *ess, u32 reg, u32 val)
{
	writel(val, ess->hw_addr + reg);
}

static u32 ipqess_r32(struct ipqess *ess, u16 reg)
{
	return readl(ess->hw_addr + reg);
}

static void ipqess_m32(struct ipqess *ess, u32 mask, u32 val, u16 reg)
{
	u32 _val = ipqess_r32(ess, reg);

	_val &= ~mask;
	_val |= val;

	ipqess_w32(ess, reg, _val);
}

static int ipqess_rx_buf_prepare(struct ipqess_buf *buf,
				 struct ipqess_rx_ring *rx_ring)
{
	memset(buf->skb->data, 0, sizeof(struct ipqess_rx_desc));

	buf->dma = dma_map_single(rx_ring->ppdev, buf->skb->data,
				  IPQESS_RX_HEAD_BUFF_SIZE, DMA_FROM_DEVICE);
	if (dma_mapping_error(rx_ring->ppdev, buf->dma)) {
		dev_kfree_skb_any(buf->skb);
		buf->skb = NULL;
		return -EFAULT;
	}

	buf->length = IPQESS_RX_HEAD_BUFF_SIZE;
	rx_ring->hw_desc[rx_ring->head] = (struct ipqess_rx_desc *)buf->dma;
	rx_ring->head = (rx_ring->head + 1) % IPQESS_RX_RING_SIZE;

	ipqess_m32(rx_ring->ess, IPQESS_RFD_PROD_IDX_BITS,
		   (rx_ring->head + IPQESS_RX_RING_SIZE - 1) % IPQESS_RX_RING_SIZE,
		   IPQESS_REG_RFD_IDX_Q(rx_ring->idx));

	return 0;
}

static int ipqess_rx_buf_alloc_napi(struct ipqess_rx_ring *rx_ring)
{
	struct ipqess_buf *buf = &rx_ring->buf[rx_ring->head];

	buf->skb = napi_alloc_skb(&rx_ring->napi_rx, IPQESS_RX_HEAD_BUFF_SIZE);
	if (!buf->skb)
		return -ENOMEM;

	return ipqess_rx_buf_prepare(buf, rx_ring);
}

static int ipqess_rx_buf_alloc(struct ipqess_rx_ring *rx_ring)
{
	struct ipqess_buf *buf = &rx_ring->buf[rx_ring->head];

	buf->skb = netdev_alloc_skb_ip_align(rx_ring->ess->netdev,
					     IPQESS_RX_HEAD_BUFF_SIZE);

	if (!buf->skb)
		return -ENOMEM;

	return ipqess_rx_buf_prepare(buf, rx_ring);
}

static void ipqess_refill_work(struct work_struct *work)
{
	struct ipqess_rx_ring_refill *rx_refill = container_of(work,
		struct ipqess_rx_ring_refill, refill_work);
	struct ipqess_rx_ring *rx_ring = rx_refill->rx_ring;
	int refill;

	/* The NAPI poll owns the ring and the count, so stop it first */
	napi_disable(&rx_ring->napi_rx);
	refill = atomic_xchg(&rx_ring->refill_count, 0);
	while (refill > 0 && !ipqess_rx_buf_alloc(rx_ring))
		refill--;
	atomic_set(&rx_ring->refill_count, max(refill, 0));
	napi_enable(&rx_ring->napi_rx);

	/* Packets that arrived in between may not raise another IRQ */
	local_bh_disable();
	napi_schedule(&rx_ring->napi_rx);
	local_bh_enable();

	if (refill > 0 && !READ_ONCE(hotfix_exiting)) {
		msleep(20);
		schedule_work(&rx_refill->refill_work);
	}
}

/* Buffers that the hardware may still write to. The oldest one is released only
 * when HOLD_SIZE newer ones have come in. All access is from the RX poll.
 */
struct ipqess_held {
	struct sk_buff *skb;
	dma_addr_t dma;
	u16 length;
	u8 rrd[IPQESS_RRD_SIZE];
};

static struct ipqess_held held[IPQESS_NETDEV_QUEUES][HOLD_SIZE];
static unsigned int held_next[IPQESS_NETDEV_QUEUES];

static void ipqess_release_held(struct ipqess_rx_ring *rx_ring, struct ipqess_held *h)
{
	if (!h->skb)
		return;

	dma_unmap_single(rx_ring->ppdev, h->dma, h->length, DMA_FROM_DEVICE);
	if (memcmp(h->rrd, h->skb->data, IPQESS_RRD_SIZE))
		ipqess_note(rx_late_dma, "hardware wrote to an RX buffer after its completion");
	dev_kfree_skb_any(h->skb);
	h->skb = NULL;
}

static void ipqess_hold(struct ipqess_rx_ring *rx_ring, struct ipqess_buf *buf)
{
	unsigned int *next = &held_next[rx_ring->ring_id];
	struct ipqess_held *h = &held[rx_ring->ring_id][*next];

	ipqess_release_held(rx_ring, h);
	h->skb = xchg(&buf->skb, NULL);
	h->dma = buf->dma;
	h->length = buf->length;
	memcpy(h->rrd, h->skb->data, IPQESS_RRD_SIZE);
	dma_sync_single_for_device(rx_ring->ppdev, h->dma, IPQESS_RRD_SIZE,
				   DMA_FROM_DEVICE);
	*next = (*next + 1) % HOLD_SIZE;
}

static int ipqess_rx_poll(struct ipqess_rx_ring *rx_ring, int budget)
{
	u32 length, num_desc, tail, next, rx_ring_tail, i;
	int done = 0;

	rx_ring_tail = rx_ring->tail;

	tail = ipqess_r32(rx_ring->ess, IPQESS_REG_RFD_IDX_Q(rx_ring->idx));
	tail >>= IPQESS_RFD_CONS_IDX_SHIFT;
	tail &= IPQESS_RFD_CONS_IDX_MASK;

	while (done < budget) {
		struct dsa_oob_tag_info *tag_info;
		struct ipqess_rx_desc *rd;
		struct sk_buff *skb, *skb_prev;
		struct ipqess_buf *buf;
		int size_remaining;
		bool bad;

		if (rx_ring_tail == tail)
			break;

		buf = &rx_ring->buf[rx_ring_tail];
		next = IPQESS_NEXT_IDX(rx_ring_tail, IPQESS_RX_RING_SIZE);
		num_desc = 1;

		if (unlikely(!buf->skb)) {
			ipqess_note(rx_no_buffer, "RX completion without a buffer");
			rx_ring_tail = next;
			goto skip;
		}
		rd = (struct ipqess_rx_desc *)buf->skb->data;

		/* Check the descriptor while the buffer is still mapped. If it is
		 * not valid the hardware may not be done with this buffer, so it
		 * must not go back to the allocator yet.
		 */
		dma_sync_single_for_cpu(rx_ring->ppdev, buf->dma, IPQESS_RRD_SIZE,
					DMA_FROM_DEVICE);
		if (unlikely(!(READ_ONCE(rd->rrd7) & cpu_to_le16(IPQESS_RRD_DESC_VALID)))) {
			ipqess_note(rx_invalid, "RX descriptor not valid, buffer held back");
			ipqess_hold(rx_ring, buf);
			rx_ring_tail = next;
			goto skip;
		}

		num_desc = max_t(u32, le16_to_cpu(rd->rrd1) & IPQESS_RRD_NUM_RFD_MASK, 1);
		length = le16_to_cpu(rd->rrd6) & IPQESS_RRD_PKT_SIZE_MASK;

		/* Not all buffers of this packet are complete: look again later */
		if (unlikely(num_desc - 1 >
			     (tail + IPQESS_RX_RING_SIZE - next) % IPQESS_RX_RING_SIZE)) {
			ipqess_note(rx_partial, "RX packet not complete yet");
			dma_sync_single_for_device(rx_ring->ppdev, buf->dma,
						   IPQESS_RRD_SIZE, DMA_FROM_DEVICE);
			break;
		}

		/* The packet owns its buffers from here on, the ring forgets them */
		skb = NULL;
		skb_prev = NULL;
		size_remaining = length;
		bad = false;
		for (i = 0; i < num_desc; i++) {
			struct sk_buff *part;
			int size;

			buf = &rx_ring->buf[rx_ring_tail];
			rx_ring_tail = IPQESS_NEXT_IDX(rx_ring_tail, IPQESS_RX_RING_SIZE);

			part = xchg(&buf->skb, NULL);
			if (unlikely(!part)) {
				ipqess_note(rx_no_buffer, "RX completion without a buffer");
				bad = true;
				continue;
			}
			dma_unmap_single(rx_ring->ppdev, buf->dma, buf->length,
					 DMA_FROM_DEVICE);

			if (!i) {
				skb = part;
				skb_reserve(skb, IPQESS_RRD_SIZE);
				size = min_t(int, size_remaining, IPQESS_RX_FIRST_SIZE);
				skb_put(skb, size);
				size_remaining -= size;
				continue;
			}

			size = min_t(int, size_remaining, IPQESS_RX_HEAD_BUFF_SIZE);
			if (!size) {
				/* a removed VLAN tag can leave the last one empty */
				dev_kfree_skb_any(part);
				continue;
			}
			skb_put(part, size);
			size_remaining -= size;
			part->next = NULL;
			if (skb_prev)
				skb_prev->next = part;
			else
				skb_shinfo(skb)->frag_list = part;
			skb_prev = part;

			skb->len += size;
			skb->data_len += size;
			skb->truesize += part->truesize;
		}

		if (unlikely(bad || size_remaining || length < ETH_HLEN)) {
			ipqess_note(rx_bad_length, "RX descriptor count and length do not match");
			dev_kfree_skb_any(skb);
			goto skip;
		}

		/* skb_reserve() moved the data, the descriptor is still in front of it */
		rd = (struct ipqess_rx_desc *)(skb->data - IPQESS_RRD_SIZE);

		skb->dev = rx_ring->ess->netdev;
		skb->protocol = eth_type_trans(skb, rx_ring->ess->netdev);
		skb_record_rx_queue(skb, rx_ring->ring_id);

		if (rd->rrd6 & cpu_to_le16(IPQESS_RRD_CSUM_FAIL_MASK))
			skb_checksum_none_assert(skb);
		else
			skb->ip_summed = CHECKSUM_UNNECESSARY;

		if (rd->rrd7 & cpu_to_le16(IPQESS_RRD_CVLAN))
			__vlan_hwaccel_put_tag(skb, htons(ETH_P_8021Q),
					       le16_to_cpu(rd->rrd4));
		else if (rd->rrd1 & cpu_to_le16(IPQESS_RRD_SVLAN))
			__vlan_hwaccel_put_tag(skb, htons(ETH_P_8021AD),
					       le16_to_cpu(rd->rrd4));

		if (likely(rx_ring->ess->dsa_ports)) {
			tag_info = skb_ext_add(skb, SKB_EXT_DSA_OOB);
			if (unlikely(!tag_info)) {
				ipqess_note(rx_no_tag, "no memory for the port tag");
				dev_kfree_skb_any(skb);
				goto skip;
			}
			tag_info->port = FIELD_GET(IPQESS_RRD_PORT_ID_MASK,
						   le16_to_cpu(rd->rrd1));
		}

		napi_gro_receive(&rx_ring->napi_rx, skb);

		rx_ring->ess->stats.rx_packets++;
		rx_ring->ess->stats.rx_bytes += length;

		done++;
skip:

		num_desc += atomic_xchg(&rx_ring->refill_count, 0);
		while (num_desc) {
			if (ipqess_rx_buf_alloc_napi(rx_ring)) {
				num_desc = atomic_add_return(num_desc,
							     &rx_ring->refill_count);
				if (num_desc >= DIV_ROUND_UP(IPQESS_RX_RING_SIZE * 4, 7))
					schedule_work(&rx_ring->ess->rx_refill[rx_ring->ring_id].refill_work);
				break;
			}
			num_desc--;
		}
	}

	ipqess_w32(rx_ring->ess, IPQESS_REG_RX_SW_CONS_IDX_Q(rx_ring->idx),
		   rx_ring_tail);
	rx_ring->tail = rx_ring_tail;

	return done;
}

static int ipqess_rx_napi(struct napi_struct *napi, int budget)
{
	struct ipqess_rx_ring *rx_ring = container_of(napi, struct ipqess_rx_ring,
						    napi_rx);
	struct ipqess *ess = rx_ring->ess;
	u32 rx_mask = BIT(rx_ring->idx);
	int remaining_budget = budget;
	int rx_done;
	u32 status;

	do {
		ipqess_w32(ess, IPQESS_REG_RX_ISR, rx_mask);
		rx_done = ipqess_rx_poll(rx_ring, remaining_budget);
		remaining_budget -= rx_done;

		status = ipqess_r32(ess, IPQESS_REG_RX_ISR);
	} while (remaining_budget > 0 && (status & rx_mask));

	if (remaining_budget <= 0)
		return budget;

	if (napi_complete_done(napi, budget - remaining_budget))
		ipqess_w32(ess, IPQESS_REG_RX_INT_MASK_Q(rx_ring->idx), 0x1);

	return budget - remaining_budget;
}

static int ipqess_tx_unmap_and_free(struct device *dev, struct ipqess_buf *buf)
{
	int len = 0;

	if (buf->flags & IPQESS_DESC_SINGLE)
		dma_unmap_single(dev, buf->dma,	buf->length, DMA_TO_DEVICE);
	else if (buf->flags & IPQESS_DESC_PAGE)
		dma_unmap_page(dev, buf->dma, buf->length, DMA_TO_DEVICE);

	if (buf->flags & IPQESS_DESC_LAST) {
		len = buf->skb->len;
		dev_kfree_skb_any(buf->skb);
		buf->skb = NULL;
	}

	WRITE_ONCE(buf->flags, 0);

	return len;
}

static int ipqess_tx_complete(struct ipqess_tx_ring *tx_ring, int budget)
{
	int total = 0, ret;
	int done = 0;
	u32 tail;

	tail = ipqess_r32(tx_ring->ess, IPQESS_REG_TPD_IDX_Q(tx_ring->idx));
	tail >>= IPQESS_TPD_CONS_IDX_SHIFT;
	tail &= IPQESS_TPD_CONS_IDX_MASK;

	while ((tx_ring->tail != tail) && (done < budget)) {
		ret = ipqess_tx_unmap_and_free(&tx_ring->ess->pdev->dev,
					       &tx_ring->buf[tx_ring->tail]);
		/* ipqess_tx_unmap_and_free may return 2 kind values:
		 * - 0: we are handling first and middle descriptor for the packet
		 * - packet len: we are at the last descriptor for the packet
		 * Increment total bytes handled and packet done only if we are
		 * handling the last descriptor for the packet.
		 */
		if (ret) {
			total += ret;
			done++;
		}

		/* pairs with ipqess_tx_desc_available(): free the slot before reusing it */
		smp_store_release(&tx_ring->tail,
				  IPQESS_NEXT_IDX(tx_ring->tail, tx_ring->count));
	}

	ipqess_w32(tx_ring->ess, IPQESS_REG_TX_SW_CONS_IDX_Q(tx_ring->idx),
		   tx_ring->tail);

	netdev_tx_completed_queue(tx_ring->nq, done, total);

	/* pairs with the recheck in ipqess_xmit() */
	smp_mb();
	if (netif_tx_queue_stopped(tx_ring->nq)) {
		netdev_dbg(tx_ring->ess->netdev, "waking up tx queue %d\n",
			   tx_ring->idx);
		netif_tx_wake_queue(tx_ring->nq);
	}

	return done;
}

static int ipqess_tx_napi(struct napi_struct *napi, int budget)
{
	struct ipqess_tx_ring *tx_ring = container_of(napi, struct ipqess_tx_ring,
						    napi_tx);
	int work_done;

	/* Acknowledge first, so that a completion during the poll raises a new IRQ */
	ipqess_w32(tx_ring->ess, IPQESS_REG_TX_ISR, BIT(tx_ring->idx));

	work_done = ipqess_tx_complete(tx_ring, budget);

	if (likely(work_done < budget)) {
		if (napi_complete_done(napi, work_done))
			ipqess_w32(tx_ring->ess,
				   IPQESS_REG_TX_INT_MASK_Q(tx_ring->idx), 0x1);
	}

	return work_done;
}

static u16 ipqess_tx_desc_available(struct ipqess_tx_ring *tx_ring)
{
	u16 head = tx_ring->head;
	u16 tail = smp_load_acquire(&tx_ring->tail);

	return (tail <= head ? IPQESS_TX_RING_SIZE : 0) + tail - head - 1;
}

static int ipqess_cal_txd_req(struct sk_buff *skb)
{
	int tpds;

	/* one TPD for the header, and one for each fragments */
	tpds = 1 + skb_shinfo(skb)->nr_frags;
	if (skb_is_gso(skb) && skb_is_gso_v6(skb)) {
		/* for LSOv2 one extra TPD is needed */
		tpds++;
	}

	return tpds;
}

static struct ipqess_buf *ipqess_get_tx_buffer(struct ipqess_tx_ring *tx_ring,
					       struct ipqess_tx_desc *desc)
{
	return &tx_ring->buf[desc - tx_ring->hw_desc];
}

/* A slot that is being reused must have been cleaned completely */
static struct ipqess_buf *ipqess_claim_tx_buffer(struct ipqess_tx_ring *tx_ring,
						 struct ipqess_tx_desc *desc)
{
	struct ipqess_buf *buf = ipqess_get_tx_buffer(tx_ring, desc);

	if (unlikely(buf->flags || buf->skb))
		ipqess_note(tx_stale_slot, "TX slot reused before it was cleaned");
	buf->flags = 0;
	buf->skb = NULL;

	return buf;
}

static struct ipqess_tx_desc *ipqess_tx_desc_next(struct ipqess_tx_ring *tx_ring)
{
	struct ipqess_tx_desc *desc;

	desc = &tx_ring->hw_desc[tx_ring->head];
	tx_ring->head = IPQESS_NEXT_IDX(tx_ring->head, tx_ring->count);

	return desc;
}

static void ipqess_rollback_tx(struct ipqess *eth,
			       struct ipqess_tx_desc *first_desc, int ring_id)
{
	struct ipqess_tx_ring *tx_ring = &eth->tx_ring[ring_id];
	struct ipqess_tx_desc *desc = NULL;
	struct ipqess_buf *buf;
	u16 start_index, index;

	start_index = first_desc - tx_ring->hw_desc;

	index = start_index;
	while (index != tx_ring->head) {
		desc = &tx_ring->hw_desc[index];
		buf = &tx_ring->buf[index];
		ipqess_tx_unmap_and_free(&eth->pdev->dev, buf);
		memset(desc, 0, sizeof(*desc));
		if (++index == tx_ring->count)
			index = 0;
	}
	tx_ring->head = start_index;
}

static void ipqess_process_dsa_tag_sh(struct ipqess *ess, struct sk_buff *skb,
				      u32 *word3)
{
	struct dsa_oob_tag_info *tag_info;

	if (unlikely(!ess->dsa_ports))
		goto no_dsa;

	tag_info = skb_ext_find(skb, SKB_EXT_DSA_OOB);
	if (!tag_info)
		goto no_dsa;

	*word3 |= BIT(tag_info->port) << IPQESS_TPD_PORT_BITMAP_SHIFT;
	*word3 |= BIT(IPQESS_TPD_FROM_CPU_SHIFT);
	return;

no_dsa:
	*word3 |= 0x3e << IPQESS_TPD_PORT_BITMAP_SHIFT;
}

static int ipqess_tx_map_and_fill(struct ipqess_tx_ring *tx_ring,
				  struct sk_buff *skb)
{
	struct ipqess_tx_desc *desc = NULL, *first_desc = NULL;
	u32 word1 = 0, word3 = 0, lso_word1 = 0, svlan_tag = 0;
	struct platform_device *pdev = tx_ring->ess->pdev;
	struct ipqess_buf *buf = NULL;
	u16 len;
	int i;

	ipqess_process_dsa_tag_sh(tx_ring->ess, skb, &word3);

	if (skb_is_gso(skb)) {
		if (skb_shinfo(skb)->gso_type & SKB_GSO_TCPV4) {
			lso_word1 |= IPQESS_TPD_IPV4_EN;
			ip_hdr(skb)->check = 0;
			tcp_hdr(skb)->check = ~csum_tcpudp_magic(ip_hdr(skb)->saddr,
								 ip_hdr(skb)->daddr,
								 0, IPPROTO_TCP, 0);
		} else if (skb_shinfo(skb)->gso_type & SKB_GSO_TCPV6) {
			lso_word1 |= IPQESS_TPD_LSO_V2_EN;
			ipv6_hdr(skb)->payload_len = 0;
			tcp_hdr(skb)->check = ~csum_ipv6_magic(&ipv6_hdr(skb)->saddr,
							       &ipv6_hdr(skb)->daddr,
							       0, IPPROTO_TCP, 0);
		}

		lso_word1 |= IPQESS_TPD_LSO_EN |
			     ((skb_shinfo(skb)->gso_size & IPQESS_TPD_MSS_MASK) <<
							   IPQESS_TPD_MSS_SHIFT) |
			     (skb_transport_offset(skb) << IPQESS_TPD_HDR_SHIFT);
	} else if (likely(skb->ip_summed == CHECKSUM_PARTIAL)) {
		u8 css, cso;

		cso = skb_checksum_start_offset(skb);
		css = cso + skb->csum_offset;

		word1 |= (IPQESS_TPD_CUSTOM_CSUM_EN);
		word1 |= (cso >> 1) << IPQESS_TPD_HDR_SHIFT;
		word1 |= ((css >> 1) << IPQESS_TPD_CUSTOM_CSUM_SHIFT);
	}

	if (skb_vlan_tag_present(skb)) {
		switch (skb->vlan_proto) {
		case htons(ETH_P_8021Q):
			word3 |= BIT(IPQESS_TX_INS_CVLAN);
			word3 |= skb_vlan_tag_get(skb) << IPQESS_TX_CVLAN_TAG_SHIFT;
			break;
		case htons(ETH_P_8021AD):
			word1 |= BIT(IPQESS_TX_INS_SVLAN);
			svlan_tag = skb_vlan_tag_get(skb);
			break;
		default:
			dev_err(&pdev->dev, "no ctag or stag present\n");
			goto vlan_tag_error;
		}
	}

	if (eth_type_vlan(skb->protocol))
		word1 |= IPQESS_TPD_VLAN_TAGGED;

	if (skb->protocol == htons(ETH_P_PPP_SES))
		word1 |= IPQESS_TPD_PPPOE_EN;

	len = skb_headlen(skb);

	first_desc = ipqess_tx_desc_next(tx_ring);
	desc = first_desc;
	if (lso_word1 & IPQESS_TPD_LSO_V2_EN) {
		ipqess_claim_tx_buffer(tx_ring, desc);
		desc->addr = cpu_to_le32(skb->len);
		desc->word1 = cpu_to_le32(word1 | lso_word1);
		desc->svlan_tag = cpu_to_le16(svlan_tag);
		desc->word3 = cpu_to_le32(word3);
		desc = ipqess_tx_desc_next(tx_ring);
	}

	buf = ipqess_claim_tx_buffer(tx_ring, desc);
	buf->length = len;
	buf->dma = dma_map_single(&pdev->dev, skb->data, len, DMA_TO_DEVICE);

	if (dma_mapping_error(&pdev->dev, buf->dma))
		goto dma_error;

	desc->addr = cpu_to_le32(buf->dma);
	desc->len  = cpu_to_le16(len);

	buf->flags = IPQESS_DESC_SINGLE;
	desc->word1 = cpu_to_le32(word1 | lso_word1);
	desc->svlan_tag = cpu_to_le16(svlan_tag);
	desc->word3 = cpu_to_le32(word3);

	for (i = 0; i < skb_shinfo(skb)->nr_frags; i++) {
		skb_frag_t *frag = &skb_shinfo(skb)->frags[i];

		len = skb_frag_size(frag);
		desc = ipqess_tx_desc_next(tx_ring);
		buf = ipqess_claim_tx_buffer(tx_ring, desc);
		buf->length = len;
		buf->dma = skb_frag_dma_map(&pdev->dev, frag, 0, len,
					    DMA_TO_DEVICE);

		if (dma_mapping_error(&pdev->dev, buf->dma))
			goto dma_error;

		buf->flags = IPQESS_DESC_PAGE;
		desc->addr = cpu_to_le32(buf->dma);
		desc->len  = cpu_to_le16(len);
		desc->svlan_tag = cpu_to_le16(svlan_tag);
		desc->word1 = cpu_to_le32(word1 | lso_word1);
		desc->word3 = cpu_to_le32(word3);
	}
	desc->word1 |= cpu_to_le32(1 << IPQESS_TPD_EOP_SHIFT);
	buf->skb = skb;
	buf->flags |= IPQESS_DESC_LAST;

	return 0;

dma_error:
	ipqess_rollback_tx(tx_ring->ess, first_desc, tx_ring->ring_id);
	dev_err(&pdev->dev, "TX DMA map failed\n");

vlan_tag_error:
	return -ENOMEM;
}

static void ipqess_kick_tx(struct ipqess_tx_ring *tx_ring)
{
	/* Ensure that all TPDs has been written completely */
	dma_wmb();

	/* update software producer index */
	ipqess_w32(tx_ring->ess, IPQESS_REG_TPD_IDX_Q(tx_ring->idx),
		   tx_ring->head);
}

static netdev_tx_t ipqess_xmit(struct sk_buff *skb, struct net_device *netdev)
{
	struct ipqess *ess = netdev_priv(netdev);
	struct ipqess_tx_ring *tx_ring;
	int avail;
	int tx_num;
	int ret;

	tx_ring = &ess->tx_ring[skb_get_queue_mapping(skb)];
	tx_num = ipqess_cal_txd_req(skb);
	avail = ipqess_tx_desc_available(tx_ring);
	if (unlikely(avail < tx_num)) {
		netdev_dbg(netdev,
			   "stopping tx queue %d, avail=%d req=%d im=%x\n",
			   tx_ring->idx, avail, tx_num,
			   ipqess_r32(tx_ring->ess,
				      IPQESS_REG_TX_INT_MASK_Q(tx_ring->idx)));
		netif_tx_stop_queue(tx_ring->nq);
		/* pairs with ipqess_tx_complete(): it may have just made room */
		smp_mb();
		if (ipqess_tx_desc_available(tx_ring) < tx_num) {
			ipqess_kick_tx(tx_ring);
			return NETDEV_TX_BUSY;
		}
		netif_tx_start_queue(tx_ring->nq);
	}

	ret = ipqess_tx_map_and_fill(tx_ring, skb);
	if (ret) {
		dev_kfree_skb_any(skb);
		ess->stats.tx_errors++;
		/* earlier packets may still wait for this one's kick */
		ipqess_kick_tx(tx_ring);
		goto err_out;
	}

	ess->stats.tx_packets++;
	ess->stats.tx_bytes += skb->len;
	netdev_tx_sent_queue(tx_ring->nq, skb->len);

	if (!netdev_xmit_more() || netif_xmit_stopped(tx_ring->nq))
		ipqess_kick_tx(tx_ring);

err_out:
	return NETDEV_TX_OK;
}

static struct net_device *hotfix_dev;
static const struct net_device_ops *orig_ops;
static struct net_device_ops hotfix_ops;
static int (*orig_tx_poll)(struct napi_struct *napi, int budget);
static int (*orig_rx_poll)(struct napi_struct *napi, int budget);
static work_func_t orig_refill;

static void ipqess_mask_irqs(struct ipqess *ess, u32 val)
{
	int i;

	for (i = 0; i < IPQESS_NETDEV_QUEUES; i++) {
		ipqess_w32(ess, IPQESS_REG_RX_INT_MASK_Q(ess->rx_ring[i].idx), val);
		ipqess_w32(ess, IPQESS_REG_TX_INT_MASK_Q(ess->tx_ring[i].idx), val);
	}
}

/* Stop all users of the rings, switch the functions, start again */
static void ipqess_switch(struct ipqess *ess, const struct net_device_ops *ops,
			  int (*tx_poll)(struct napi_struct *napi, int budget),
			  int (*rx_poll)(struct napi_struct *napi, int budget),
			  work_func_t refill)
{
	bool running = netif_running(ess->netdev);
	int i, j;

	ASSERT_RTNL();

	/* ipqess_hotfix_stop() has already stopped everything of a closed device */
	if (running) {
		for (i = 0; i < IPQESS_NETDEV_QUEUES; i++)
			disable_work_sync(&ess->rx_refill[i].refill_work);

		ipqess_mask_irqs(ess, 0);
		for (i = 0; i < IPQESS_NETDEV_QUEUES; i++) {
			napi_disable(&ess->tx_ring[i].napi_tx);
			napi_disable(&ess->rx_ring[i].napi_rx);
		}
		/* a poll that was just finishing may have unmasked its IRQ */
		ipqess_mask_irqs(ess, 0);
		/* last, because a TX poll can wake the queues */
		netif_tx_disable(ess->netdev);
	}

	for (i = 0; i < IPQESS_NETDEV_QUEUES; i++) {
		int missing = 0;

		/* the original code leaves pointers to freed skbs behind */
		for (j = 0; j < IPQESS_TX_RING_SIZE; j++)
			if (!(ess->tx_ring[i].buf[j].flags & IPQESS_DESC_LAST))
				ess->tx_ring[i].buf[j].skb = NULL;

		/* and its count of missing RX buffers can be wrong */
		for (j = 0; j < IPQESS_RX_RING_SIZE; j++)
			missing += !ess->rx_ring[i].buf[j].skb;
		atomic_set(&ess->rx_ring[i].refill_count, missing);

		WRITE_ONCE(ess->tx_ring[i].napi_tx.poll, tx_poll);
		WRITE_ONCE(ess->rx_ring[i].napi_rx.poll, rx_poll);
		ess->rx_refill[i].refill_work.func = refill;
	}
	WRITE_ONCE(ess->netdev->netdev_ops, ops);
	synchronize_net();

	for (i = 0; i < IPQESS_NETDEV_QUEUES; i++)
		enable_work(&ess->rx_refill[i].refill_work);

	if (!running)
		return;

	for (i = 0; i < IPQESS_NETDEV_QUEUES; i++) {
		napi_enable(&ess->tx_ring[i].napi_tx);
		napi_enable(&ess->rx_ring[i].napi_rx);
	}
	netif_tx_wake_all_queues(ess->netdev);

	/* Poll once: this also unmasks the IRQs */
	local_bh_disable();
	for (i = 0; i < IPQESS_NETDEV_QUEUES; i++) {
		napi_schedule(&ess->tx_ring[i].napi_tx);
		napi_schedule(&ess->rx_ring[i].napi_rx);
	}
	local_bh_enable();

	for (i = 0; i < IPQESS_NETDEV_QUEUES; i++)
		if (atomic_read(&ess->rx_ring[i].refill_count) > 0)
			schedule_work(&ess->rx_refill[i].refill_work);
}

/* The refill work must not touch the NAPI of a closed device */
static int ipqess_hotfix_stop(struct net_device *netdev)
{
	struct ipqess *ess = netdev_priv(netdev);
	int i;

	for (i = 0; i < IPQESS_NETDEV_QUEUES; i++)
		disable_work_sync(&ess->rx_refill[i].refill_work);

	return orig_ops->ndo_stop(netdev);
}

static int ipqess_hotfix_open(struct net_device *netdev)
{
	struct ipqess *ess = netdev_priv(netdev);
	int i, ret;

	ret = orig_ops->ndo_open(netdev);
	if (ret)
		return ret;

	for (i = 0; i < IPQESS_NETDEV_QUEUES; i++) {
		enable_work(&ess->rx_refill[i].refill_work);
		if (atomic_read(&ess->rx_ring[i].refill_count) > 0)
			schedule_work(&ess->rx_refill[i].refill_work);
	}

	return 0;
}

/* The struct layout is private to the driver, so check all we can first */
static bool ipqess_layout_ok(struct net_device *dev)
{
	struct ipqess *ess = netdev_priv(dev);
	int i;

	if (!dev->dev.parent || !dev->dev.parent->driver ||
	    strcmp(dev->dev.parent->driver->name, "ipqess-edma"))
		return false;
	if (ess->netdev != dev || &ess->pdev->dev != dev->dev.parent)
		return false;

	for (i = 0; i < IPQESS_NETDEV_QUEUES; i++) {
		struct ipqess_tx_ring *tx = &ess->tx_ring[i];
		struct ipqess_rx_ring *rx = &ess->rx_ring[i];

		if (tx->ess != ess || tx->napi_tx.dev != dev || tx->ring_id != i ||
		    tx->nq != netdev_get_tx_queue(dev, i) ||
		    tx->count != IPQESS_TX_RING_SIZE || !tx->buf || !tx->hw_desc)
			return false;
		if (rx->ess != ess || rx->napi_rx.dev != dev || rx->ring_id != i ||
		    rx->ppdev != dev->dev.parent || !rx->buf || !rx->hw_desc ||
		    ess->rx_refill[i].rx_ring != rx)
			return false;
		if (tx->napi_tx.poll != ess->tx_ring[0].napi_tx.poll ||
		    rx->napi_rx.poll != ess->rx_ring[0].napi_rx.poll)
			return false;
	}

	return true;
}

static int __init ipqess_hotfix_init(void)
{
	struct net_device *dev;
	struct ipqess *ess;
	int ret = -ENODEV;

	rtnl_lock();
	dev = __dev_get_by_name(&init_net, "eth0");
	if (!dev || !netif_running(dev))
		goto out;
	if (!ipqess_layout_ok(dev)) {
		pr_err("the running driver does not match, nothing changed\n");
		goto out;
	}

	ess = netdev_priv(dev);
	dev_hold(dev);
	hotfix_dev = dev;
	orig_ops = dev->netdev_ops;
	orig_tx_poll = ess->tx_ring[0].napi_tx.poll;
	orig_rx_poll = ess->rx_ring[0].napi_rx.poll;
	orig_refill = ess->rx_refill[0].refill_work.func;
	hotfix_ops = *orig_ops;
	hotfix_ops.ndo_start_xmit = ipqess_xmit;
	hotfix_ops.ndo_open = ipqess_hotfix_open;
	hotfix_ops.ndo_stop = ipqess_hotfix_stop;

	ipqess_switch(ess, &hotfix_ops, ipqess_tx_napi, ipqess_rx_napi, ipqess_refill_work);
	pr_info("fixed functions are active\n");
	ret = 0;
out:
	rtnl_unlock();
	return ret;
}

static void __exit ipqess_hotfix_exit(void)
{
	struct ipqess *ess = netdev_priv(hotfix_dev);
	int i, j;

	WRITE_ONCE(hotfix_exiting, true);
	rtnl_lock();
	ipqess_switch(ess, orig_ops, orig_tx_poll, orig_rx_poll, orig_refill);
	rtnl_unlock();

	for (i = 0; i < IPQESS_NETDEV_QUEUES; i++)
		for (j = 0; j < HOLD_SIZE; j++)
			ipqess_release_held(&ess->rx_ring[i], &held[i][j]);
	dev_put(hotfix_dev);
	pr_info("original functions are active\n");
}

module_init(ipqess_hotfix_init);
module_exit(ipqess_hotfix_exit);

MODULE_DESCRIPTION("Runtime fix for the built-in IPQ4019 ethernet driver");
MODULE_LICENSE("Dual BSD/GPL");
