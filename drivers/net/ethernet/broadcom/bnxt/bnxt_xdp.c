/* Broadcom NetXtreme-C/E network driver.
 *
 * Copyright (c) 2016-2017 Broadcom Limited
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation.
 */
#include <linux/kernel.h>
#include <linux/errno.h>
#include <linux/pci.h>
#include <linux/netdevice.h>
#include <linux/etherdevice.h>
#include <linux/if_vlan.h>
#include <linux/bpf.h>
#include <linux/bpf_trace.h>
#include <linux/filter.h>
#include <net/netdev_lock.h>
#include <net/page_pool/helpers.h>
#include <net/xdp_sock_drv.h>
#include <linux/bnxt/hsi.h>
#include "bnxt.h"
#include "bnxt_xdp.h"

DEFINE_STATIC_KEY_FALSE(bnxt_xdp_locking_key);

struct bnxt_sw_tx_bd *bnxt_xmit_bd(struct bnxt *bp,
				   struct bnxt_tx_ring_info *txr,
				   dma_addr_t mapping, u32 len,
				   struct xdp_buff *xdp)
{
	struct skb_shared_info *sinfo;
	struct bnxt_sw_tx_bd *tx_buf;
	struct tx_bd *txbd;
	int num_frags = 0;
	u32 flags;
	u16 prod;
	int i;

	if (xdp && xdp_buff_has_frags(xdp)) {
		sinfo = xdp_get_shared_info_from_buff(xdp);
		num_frags = sinfo->nr_frags;
	}

	/* fill up the first buffer */
	prod = txr->tx_prod;
	tx_buf = &txr->tx_buf_ring[RING_TX(bp, prod)];
	tx_buf->nr_frags = num_frags;
	if (xdp)
		tx_buf->page = virt_to_head_page(xdp->data);

	txbd = &txr->tx_desc_ring[TX_RING(bp, prod)][TX_IDX(prod)];
	flags = (len << TX_BD_LEN_SHIFT) | TX_BD_CNT(num_frags + 1) |
		bnxt_lhint_arr[len >> 9];
	txbd->tx_bd_len_flags_type = cpu_to_le32(flags);
	txbd->tx_bd_opaque = SET_TX_OPAQUE(bp, txr, prod, 1 + num_frags);
	txbd->tx_bd_haddr = cpu_to_le64(mapping);

	/* now let us fill up the frags into the next buffers */
	for (i = 0; i < num_frags ; i++) {
		skb_frag_t *frag = &sinfo->frags[i];
		struct bnxt_sw_tx_bd *frag_tx_buf;
		dma_addr_t frag_mapping;
		int frag_len;

		prod = NEXT_TX(prod);
		WRITE_ONCE(txr->tx_prod, prod);

		/* first fill up the first buffer */
		frag_tx_buf = &txr->tx_buf_ring[RING_TX(bp, prod)];
		frag_tx_buf->page = skb_frag_page(frag);

		txbd = &txr->tx_desc_ring[TX_RING(bp, prod)][TX_IDX(prod)];

		frag_len = skb_frag_size(frag);
		flags = frag_len << TX_BD_LEN_SHIFT;
		txbd->tx_bd_len_flags_type = cpu_to_le32(flags);
		frag_mapping = page_pool_get_dma_addr(skb_frag_page(frag)) +
			       skb_frag_off(frag);
		txbd->tx_bd_haddr = cpu_to_le64(frag_mapping);

		len = frag_len;
	}

	flags &= ~TX_BD_LEN;
	txbd->tx_bd_len_flags_type = cpu_to_le32(((len) << TX_BD_LEN_SHIFT) | flags |
			TX_BD_FLAGS_PACKET_END);
	/* Sync TX BD */
	wmb();
	prod = NEXT_TX(prod);
	WRITE_ONCE(txr->tx_prod, prod);

	return tx_buf;
}

static void __bnxt_xmit_xdp(struct bnxt *bp, struct bnxt_tx_ring_info *txr,
			    dma_addr_t mapping, u32 len, u16 rx_prod,
			    struct xdp_buff *xdp)
{
	struct bnxt_sw_tx_bd *tx_buf;

	tx_buf = bnxt_xmit_bd(bp, txr, mapping, len, xdp);
	tx_buf->rx_prod = rx_prod;
	tx_buf->action = XDP_TX;

}

static void __bnxt_xmit_xdp_redirect(struct bnxt *bp,
				     struct bnxt_tx_ring_info *txr,
				     dma_addr_t mapping, u32 len,
				     struct xdp_frame *xdpf)
{
	struct bnxt_sw_tx_bd *tx_buf;

	tx_buf = bnxt_xmit_bd(bp, txr, mapping, len, NULL);
	tx_buf->action = XDP_REDIRECT;
	tx_buf->xdpf = xdpf;
	dma_unmap_addr_set(tx_buf, mapping, mapping);
	dma_unmap_len_set(tx_buf, len, len);
}

/* TX descriptors that a batch takes with explicit return. Each batch asks
 * for a completion, so the default ring of 511 holds four, and the device
 * sends one while the NAPI posts the next.
 */
#define BNXT_XSK_TX_BATCH	128

/* Posts up to @max TX descriptors of @pool as a batch, see bnxt_xsk_tx() */
static u32 bnxt_xsk_tx_batch(struct bnxt *bp, struct bnxt_tx_ring_info *txr,
			     struct xsk_buff_pool *pool, u32 max)
{
	struct bnxt_sw_tx_bd *tx_buf;
	u32 i, n, bds, flags, len;
	struct xdp_desc *desc;
	struct tx_bd *txbd;
	dma_addr_t dma;
	u16 head, prod;

	n = xsk_mp_tx_peek(pool, max);
	head = txr->tx_prod;
	/* A BD per descriptor. Only the last packet asks for a completion:
	 * it moves the consumer past the packets before it.
	 */
	for (i = 0, bds = 0; i < n; i++) {
		desc = &pool->tx_descs[i];
		dma = xsk_buff_raw_get_dma(pool, desc->addr);
		xsk_buff_raw_dma_sync_for_device(pool, dma, desc->len);
		prod = txr->tx_prod;
		txbd = &txr->tx_desc_ring[TX_RING(bp, prod)][TX_IDX(prod)];
		flags = desc->len << TX_BD_LEN_SHIFT;
		if (!bds) {
			for (len = 0; desc[bds].options & XDP_PKT_CONTD; bds++)
				len += desc[bds].len;
			len += desc[bds++].len;
			/* Hint of the packet; from index 4, 2048 and larger */
			flags |= TX_BD_CNT(bds) |
				 bnxt_lhint_arr[min(len >> 9, 4U)];
			if (i + bds < n)
				flags |= TX_BD_FLAGS_NO_CMPL;
			txbd->tx_bd_opaque = SET_TX_OPAQUE(bp, txr, prod, bds);
		}
		if (!--bds)
			flags |= TX_BD_FLAGS_PACKET_END;
		txbd->tx_bd_len_flags_type = cpu_to_le32(flags);
		txbd->tx_bd_haddr = cpu_to_le64(dma);
		WRITE_ONCE(txr->tx_prod, NEXT_TX(prod));
	}

	if (n) {
		/* The first software BD stands for the batch */
		tx_buf = &txr->tx_buf_ring[RING_TX(bp, head)];
		tx_buf->action = BNXT_XSK_TX;
		tx_buf->xsk_pool = pool;
		tx_buf->nr_frags = n - 1;
		tx_buf->xsk_descs = n;
		/* Sync TX BDs */
		wmb();
		bnxt_db_write(bp, &txr->tx_db, txr->tx_prod);
	}
	return n;
}

/* TX descriptors of an AF_XDP socket with explicit return go on
 * the XDP ring, see xsk_mp_tx_pool()
 */
void bnxt_xsk_tx(struct bnxt *bp, struct bnxt_napi *bnapi)
{
	struct bnxt_tx_ring_info *txr = bnapi->tx_ring[0];
	struct xsk_buff_pool *pool;
	u32 max, n;

	pool = xsk_mp_tx_pool(bnapi->rx_ring->page_pool);
	if (!pool || READ_ONCE(txr->dev_state) == BNXT_DEV_STATE_CLOSING)
		return;

	/* bnxt_xdp_xmit() of any CPU may share the ring */
	spin_lock(&txr->xdp_tx_lock);
	/* Until the ring is full or a batch comes short */
	do {
		max = min_t(u32, bnxt_tx_avail(bp, txr), BNXT_XSK_TX_BATCH);
		n = bnxt_xsk_tx_batch(bp, txr, pool, max);
	} while (n && n == max);
	spin_unlock(&txr->xdp_tx_lock);
}

void bnxt_tx_int_xdp(struct bnxt *bp, struct bnxt_napi *bnapi, int budget)
{
	struct bnxt_tx_ring_info *txr = bnapi->tx_ring[0];
	struct bnxt_rx_ring_info *rxr = bnapi->rx_ring;
	struct xsk_buff_pool *pool = NULL;
	u16 tx_hw_cons = txr->tx_hw_cons;
	bool rx_doorbell_needed = false;
	struct bnxt_sw_tx_bd *tx_buf;
	u16 tx_cons = txr->tx_cons;
	u16 last_tx_cons = tx_cons;
	u32 xsk_done = 0;
	int j, frags;

	if (!budget)
		return;

	while (RING_TX(bp, tx_cons) != tx_hw_cons) {
		tx_buf = &txr->tx_buf_ring[RING_TX(bp, tx_cons)];

		if (tx_buf->action == XDP_REDIRECT) {
			struct pci_dev *pdev = bp->pdev;

			dma_unmap_single(&pdev->dev,
					 dma_unmap_addr(tx_buf, mapping),
					 dma_unmap_len(tx_buf, len),
					 DMA_TO_DEVICE);
			xdp_return_frame(tx_buf->xdpf);
			tx_buf->action = 0;
			tx_buf->xdpf = NULL;
		} else if (tx_buf->action == XDP_TX) {
			tx_buf->action = 0;
			rx_doorbell_needed = true;
			last_tx_cons = tx_cons;

			frags = tx_buf->nr_frags;
			for (j = 0; j < frags; j++) {
				tx_cons = NEXT_TX(tx_cons);
				tx_buf = &txr->tx_buf_ring[RING_TX(bp, tx_cons)];
				page_pool_recycle_direct(rxr->page_pool, tx_buf->page);
			}
		} else if (tx_buf->action == BNXT_XSK_TX) {
			/* A packet with an error may complete on its own:
			 * wait until the device is past the whole batch
			 */
			frags = tx_buf->nr_frags;
			if (RING_TX(bp, tx_hw_cons - tx_cons) <= frags)
				break;
			/* Give the descriptors back in order, at once */
			if (pool != tx_buf->xsk_pool) {
				if (xsk_done)
					xsk_tx_completed(pool, xsk_done);
				pool = tx_buf->xsk_pool;
				xsk_done = 0;
			}
			xsk_done += tx_buf->xsk_descs;
			tx_buf->action = 0;
			tx_buf->xsk_pool = NULL;
			tx_cons += frags;
		} else {
			if (xsk_done)
				xsk_tx_completed(pool, xsk_done);
			bnxt_sched_reset_txr(bp, txr, tx_cons);
			return;
		}
		tx_cons = NEXT_TX(tx_cons);
	}
	if (xsk_done)
		xsk_tx_completed(pool, xsk_done);

	bnapi->events &= ~BNXT_TX_CMP_EVENT;
	WRITE_ONCE(txr->tx_cons, tx_cons);
	/* A queue restart drains the ring after it freed the RX ring, see
	 * bnxt_drain_xdp_tx()
	 */
	if (READ_ONCE(txr->dev_state) == BNXT_DEV_STATE_CLOSING)
		return;

	/* RX skips its doorbell while the XDP ring is busy, for XDP_TX: ring
	 * it once the ring is empty, and after the AF_XDP descriptors of a
	 * ring with explicit return, which has no XDP_TX
	 */
	if (bnxt_tx_avail(bp, txr) == bp->tx_ring_size ||
	    (pool && xsk_mp_tx_pool(rxr->page_pool)))
		bnapi->events |= BNXT_RX_EVENT;
	if (rx_doorbell_needed) {
		tx_buf = &txr->tx_buf_ring[RING_TX(bp, last_tx_cons)];
		bnxt_db_write(bp, &rxr->rx_db, tx_buf->rx_prod);

	}
}

bool bnxt_xdp_attached(struct bnxt *bp, struct bnxt_rx_ring_info *rxr)
{
	struct bpf_prog *xdp_prog = READ_ONCE(rxr->xdp_prog);

	return !!xdp_prog;
}

void bnxt_xdp_buff_init(struct bnxt *bp, struct bnxt_rx_ring_info *rxr,
			u16 cons, u8 *data_ptr, unsigned int len,
			struct xdp_buff *xdp)
{
	u32 buflen = rxr->rx_head_size;
	struct bnxt_sw_rx_bd *rx_buf;
	struct pci_dev *pdev;
	dma_addr_t mapping;
	u32 offset;

	pdev = bp->pdev;
	rx_buf = &rxr->rx_buf_ring[cons];
	offset = bp->rx_offset;

	mapping = rx_buf->mapping - bp->rx_dma_offset;
	dma_sync_single_for_cpu(&pdev->dev, mapping + offset, len, bp->rx_dir);

	xdp_init_buff(xdp, buflen, &rxr->xdp_rxq);
	xdp_prepare_buff(xdp, data_ptr - offset, offset, len, true);
}

void bnxt_xdp_buff_frags_free(struct bnxt_rx_ring_info *rxr,
			      struct xdp_buff *xdp)
{
	struct skb_shared_info *shinfo;
	int i;

	if (!xdp || !xdp_buff_has_frags(xdp))
		return;
	shinfo = xdp_get_shared_info_from_buff(xdp);
	for (i = 0; i < shinfo->nr_frags; i++) {
		netmem_ref netmem = skb_frag_netmem(&shinfo->frags[i]);

		page_pool_recycle_direct_netmem(rxr->page_pool, netmem);
	}
	shinfo->nr_frags = 0;
}

/* returns the following:
 * true    - packet consumed by XDP and new buffer is allocated.
 * false   - packet should be passed to the stack.
 */
bool bnxt_rx_xdp(struct bnxt *bp, struct bnxt_rx_ring_info *rxr, u16 cons,
		 struct xdp_buff *xdp, void *data, u8 **data_ptr,
		 unsigned int *len, u8 *event)
{
	struct bpf_prog *xdp_prog = READ_ONCE(rxr->xdp_prog);
	struct bnxt_tx_ring_info *txr;
	struct bnxt_sw_rx_bd *rx_buf;
	struct pci_dev *pdev;
	dma_addr_t mapping;
	u32 tx_needed = 1;
	void *orig_data;
	u32 tx_avail;
	u32 offset;
	u32 act;

	if (!xdp_prog)
		return false;

	pdev = bp->pdev;
	offset = bp->rx_offset;

	txr = rxr->bnapi->tx_ring[0];
	/* BNXT_RX_PAGE_MODE(bp) when XDP enabled */
	orig_data = xdp->data;

	act = bpf_prog_run_xdp(xdp_prog, xdp);

	tx_avail = bnxt_tx_avail(bp, txr);
	/* If the tx ring is not full, we must not update the rx producer yet
	 * because we may still be transmitting on some BDs.
	 */
	if (tx_avail != bp->tx_ring_size)
		*event &= ~BNXT_RX_EVENT;

	*len = xdp->data_end - xdp->data;
	if (orig_data != xdp->data) {
		offset = xdp->data - xdp->data_hard_start;
		*data_ptr = xdp->data_hard_start + offset;
	}

	switch (act) {
	case XDP_PASS:
		return false;

	case XDP_TX:
		rx_buf = &rxr->rx_buf_ring[cons];
		mapping = rx_buf->mapping - bp->rx_dma_offset;

		if (unlikely(xdp_buff_has_frags(xdp))) {
			struct skb_shared_info *sinfo = xdp_get_shared_info_from_buff(xdp);

			tx_needed += sinfo->nr_frags;
		}

		/* A queue restart drains the ring, see bnxt_drain_xdp_tx() */
		if (tx_avail < tx_needed ||
		    READ_ONCE(txr->dev_state) == BNXT_DEV_STATE_CLOSING) {
			trace_xdp_exception(bp->dev, xdp_prog, act);
			bnxt_xdp_buff_frags_free(rxr, xdp);
			bnxt_reuse_rx_data(rxr, cons, data);
			return true;
		}

		dma_sync_single_for_device(&pdev->dev, mapping + offset, *len,
					   bp->rx_dir);

		*event &= ~BNXT_RX_EVENT;
		*event |= BNXT_TX_EVENT;
		__bnxt_xmit_xdp(bp, txr, mapping + offset, *len,
				NEXT_RX(rxr->rx_prod), xdp);
		bnxt_reuse_rx_data(rxr, cons, data);
		return true;
	case XDP_REDIRECT:
		/* if we are calling this here then we know that the
		 * redirect is coming from a frame received by the
		 * bnxt_en driver.
		 */

		/* if we are unable to allocate a new buffer, abort and reuse */
		if (bnxt_alloc_rx_data(bp, rxr, rxr->rx_prod, GFP_ATOMIC)) {
			trace_xdp_exception(bp->dev, xdp_prog, act);
			bnxt_xdp_buff_frags_free(rxr, xdp);
			bnxt_reuse_rx_data(rxr, cons, data);
			return true;
		}

		if (xdp_do_redirect(bp->dev, xdp, xdp_prog)) {
			/* data holds the netmem of the head */
			netmem_ref head = (__force netmem_ref)data;

			trace_xdp_exception(bp->dev, xdp_prog, act);
			bnxt_xdp_buff_frags_free(rxr, xdp);
			page_pool_recycle_direct_netmem(rxr->page_pool, head);
			return true;
		}

		*event |= BNXT_REDIRECT_EVENT;
		break;
	default:
		bpf_warn_invalid_xdp_action(bp->dev, xdp_prog, act);
		fallthrough;
	case XDP_ABORTED:
		trace_xdp_exception(bp->dev, xdp_prog, act);
		fallthrough;
	case XDP_DROP:
		bnxt_xdp_buff_frags_free(rxr, xdp);
		bnxt_reuse_rx_data(rxr, cons, data);
		break;
	}
	return true;
}

int bnxt_xdp_xmit(struct net_device *dev, int num_frames,
		  struct xdp_frame **frames, u32 flags)
{
	struct bnxt *bp = netdev_priv(dev);
	struct bpf_prog *xdp_prog = READ_ONCE(bp->xdp_prog);
	struct pci_dev *pdev = bp->pdev;
	struct bnxt_tx_ring_info *txr;
	dma_addr_t mapping;
	int nxmit = 0;
	bool lock;
	int ring;
	int i;

	if (!test_bit(BNXT_STATE_OPEN, &bp->state) ||
	    !bp->tx_nr_rings_xdp ||
	    !xdp_prog)
		return -EINVAL;

	ring = smp_processor_id() % bp->tx_nr_rings_xdp;
	txr = &bp->tx_ring[ring];

	if (READ_ONCE(txr->dev_state) == BNXT_DEV_STATE_CLOSING)
		return -EINVAL;

	/* The NAPI of the ring may transmit for an AF_XDP socket, only
	 * while xsk_mp_key is on: it goes on before the queue restarts
	 * with the socket's provider, whose stop waits for this function,
	 * and off after the queue restarted without it.
	 */
	lock = static_branch_unlikely(&bnxt_xdp_locking_key) ||
	       static_branch_unlikely(&xsk_mp_key);
	if (lock)
		spin_lock(&txr->xdp_tx_lock);

	for (i = 0; i < num_frames; i++) {
		struct xdp_frame *xdp = frames[i];

		if (!bnxt_tx_avail(bp, txr))
			break;

		mapping = dma_map_single(&pdev->dev, xdp->data, xdp->len,
					 DMA_TO_DEVICE);

		if (dma_mapping_error(&pdev->dev, mapping))
			break;

		__bnxt_xmit_xdp_redirect(bp, txr, mapping, xdp->len, xdp);
		nxmit++;
	}

	if (flags & XDP_XMIT_FLUSH) {
		/* Sync BD data before updating doorbell */
		wmb();
		bnxt_db_write(bp, &txr->tx_db, txr->tx_prod);
	}

	if (lock)
		spin_unlock(&txr->xdp_tx_lock);

	return nxmit;
}

static void bnxt_xdp_apply_cfg(struct bnxt *bp, int tx_xdp)
{
	struct net_device *dev = bp->dev;
	int tc = bp->num_tc ? : 1;

	if (bp->xdp_prog) {
		bnxt_set_rx_skb_mode(bp, true);
		xdp_features_set_redirect_target_locked(dev, true);
	} else {
		xdp_features_clear_redirect_target_locked(dev);
		bnxt_set_rx_skb_mode(bp, false);
	}
	bp->tx_nr_rings_xdp = tx_xdp;
	bp->tx_nr_rings = bp->tx_nr_rings_per_tc * tc + tx_xdp;
	bnxt_set_cp_rings(bp, true);
	bnxt_set_tpa_flags(bp);
	bnxt_set_ring_params(bp);
}

static int bnxt_xdp_set(struct bnxt *bp, struct bpf_prog *prog)
{
	struct net_device *dev = bp->dev;
	int tx_xdp = 0, rc, tc;
	struct bpf_prog *old;
	int old_tx_xdp;

	netdev_assert_locked(dev);

	if (prog && !prog->aux->xdp_has_frags &&
	    bp->dev->mtu > BNXT_MAX_PAGE_MODE_MTU) {
		netdev_warn(dev, "MTU %d larger than %d without XDP frag support.\n",
			    bp->dev->mtu, BNXT_MAX_PAGE_MODE_MTU);
		return -EOPNOTSUPP;
	}
	if (prog && bp->flags & BNXT_FLAG_HDS) {
		netdev_warn(dev, "XDP is disallowed when HDS is enabled.\n");
		return -EOPNOTSUPP;
	}
	if (!(bp->flags & BNXT_FLAG_SHARED_RINGS)) {
		netdev_warn(dev, "ethtool rx/tx channels must be combined to support XDP.\n");
		return -EOPNOTSUPP;
	}
	if (prog)
		tx_xdp = bp->rx_nr_rings;

	tc = bp->num_tc;
	if (!tc)
		tc = 1;
	rc = bnxt_check_rings(bp, bp->tx_nr_rings_per_tc, bp->rx_nr_rings,
			      true, tc, tx_xdp);
	if (rc) {
		netdev_warn(dev, "Unable to reserve enough TX rings to support XDP.\n");
		return rc;
	}
	if (netif_running(dev))
		bnxt_close_nic(bp, true, false);

	old_tx_xdp = bp->tx_nr_rings_xdp;
	old = xchg(&bp->xdp_prog, prog);
	bnxt_xdp_apply_cfg(bp, tx_xdp);

	if (netif_running(dev)) {
		rc = bnxt_open_nic(bp, true, false);
		/* a detach cannot be undone, only an attach */
		if (rc && prog) {
			WRITE_ONCE(bp->xdp_prog, old);
			bnxt_xdp_apply_cfg(bp, old_tx_xdp);
			return rc;
		}
	}

	if (old)
		bpf_prog_put(old);

	return 0;
}

int bnxt_xdp(struct net_device *dev, struct netdev_bpf *xdp)
{
	struct bnxt *bp = netdev_priv(dev);
	int rc;

	switch (xdp->command) {
	case XDP_SETUP_PROG:
		rc = bnxt_xdp_set(bp, xdp->prog);
		break;
	default:
		rc = -EINVAL;
		break;
	}
	return rc;
}

struct sk_buff *
bnxt_xdp_build_skb(struct bnxt *bp, struct sk_buff *skb, u8 num_frags,
		   struct bnxt_rx_ring_info *rxr, struct xdp_buff *xdp)
{
	struct skb_shared_info *sinfo = xdp_get_shared_info_from_buff(xdp);

	if (!skb)
		return NULL;

	xdp_update_skb_frags_info(skb, num_frags, sinfo->xdp_frags_size,
				  rxr->rx_agg_size * num_frags,
				  xdp_buff_get_skb_flags(xdp));
	return skb;
}

int bnxt_xdp_rx_hash(const struct xdp_md *ctx, u32 *hash,
		     enum xdp_rss_hash_type *rss_type)
{
	const struct bnxt_xdp_buff *xdp = (void *)ctx;
	const struct rx_cmp_ext *rxcmp1 = xdp->rxcmp1;
	const struct rx_cmp *rxcmp = xdp->rxcmp;
	enum xdp_rss_hash_type hash_type = 0;
	u32 itypes;

	if (!rxcmp || !RX_CMP_HASH_VALID(rxcmp))
		return -ENODATA;

	*hash = le32_to_cpu(rxcmp->rx_cmp_rss_hash);

	if (!rxcmp1) {
		*rss_type = XDP_RSS_TYPE_L2;
		return 0;
	}

	if (xdp->cmp_type == CMP_TYPE_RX_L2_CMP) {
		itypes = RX_CMP_ITYPES(rxcmp);
		if (rxcmp1->rx_cmp_flags2 &
		    cpu_to_le32(RX_CMP_FLAGS2_IP_TYPE)) {
			hash_type |= XDP_RSS_TYPE_L3_IPV6;
		} else {
			hash_type |= XDP_RSS_TYPE_L3_IPV4;
		}

		switch (itypes) {
		case RX_CMP_FLAGS_ITYPE_TCP:
			hash_type |= XDP_RSS_L4 | XDP_RSS_L4_TCP;
			break;
		case RX_CMP_FLAGS_ITYPE_UDP:
			hash_type |= XDP_RSS_L4 | XDP_RSS_L4_UDP;
			break;
		case RX_CMP_FLAGS_ITYPE_ICMP:
			hash_type |= XDP_RSS_L4 | XDP_RSS_L4_ICMP;
			break;
		default:
			break;
		}
	} else if (xdp->cmp_type == CMP_TYPE_RX_L2_V3_CMP) {
		struct bnxt *bp = netdev_priv(xdp->xdp.rxq->dev);

		if (rxcmp1->rx_cmp_flags2 & cpu_to_le32(RX_CMP_FLAGS2_IP_TYPE))
			hash_type |= XDP_RSS_TYPE_L3_IPV6;
		else
			hash_type |= XDP_RSS_TYPE_L3_IPV4;

		if (bnxt_rss_ext_op(bp, rxcmp) == PKT_HASH_TYPE_L4)
			hash_type |= XDP_RSS_L4;
	}

	*rss_type = hash_type;
	return 0;
}

int bnxt_xdp_rx_vlan_tag(const struct xdp_md *ctx, __be16 *vlan_proto,
			 u16 *vlan_tci)
{
	const struct bnxt_xdp_buff *xdp = (void *)ctx;
	const struct rx_cmp_ext *rxcmp1 = xdp->rxcmp1;
	const struct rx_cmp *rxcmp = xdp->rxcmp;
	u32 meta_data, tpid_sel;

	if (!rxcmp || !rxcmp1)
		return -ENODATA;

	/* As for skbs, which get the tag only with the feature on */
	if (!(xdp->xdp.rxq->dev->features & BNXT_HW_FEATURE_VLAN_ALL_RX))
		return -ENODATA;

	/* As bnxt_rx_vlan() reads it */
	if (xdp->cmp_type == CMP_TYPE_RX_L2_CMP) {
		if (!(rxcmp1->rx_cmp_flags2 &
		      cpu_to_le32(RX_CMP_FLAGS2_META_FORMAT_VLAN)))
			return -ENODATA;
		meta_data = le32_to_cpu(rxcmp1->rx_cmp_meta_data);
		*vlan_tci = meta_data & RX_CMP_FLAGS2_METADATA_TCI_MASK;
		meta_data >>= RX_CMP_FLAGS2_METADATA_TPID_SFT;
		*vlan_proto = htons(meta_data);
		return 0;
	}

	if (xdp->cmp_type != CMP_TYPE_RX_L2_V3_CMP || !RX_CMP_VLAN_VALID(rxcmp))
		return -ENODATA;

	/* This completion names only these two TPIDs */
	tpid_sel = RX_CMP_VLAN_TPID_SEL(rxcmp);
	if (tpid_sel == RX_CMP_METADATA1_TPID_8021Q)
		*vlan_proto = htons(ETH_P_8021Q);
	else if (tpid_sel == RX_CMP_METADATA1_TPID_8021AD)
		*vlan_proto = htons(ETH_P_8021AD);
	else
		return -EPROTO;
	*vlan_tci = RX_CMP_METADATA0_TCI(rxcmp1);
	return 0;
}
