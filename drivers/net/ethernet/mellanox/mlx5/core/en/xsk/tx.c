// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/* Copyright (c) 2019 Mellanox Technologies. */

#include "tx.h"
#include "pool.h"
#include "en/xdp.h"
#include "en/params.h"
#include <net/xdp_sock_drv.h>

int mlx5e_xsk_wakeup(struct net_device *dev, u32 qid, u32 flags)
{
	struct mlx5e_priv *priv = netdev_priv(dev);
	struct mlx5e_params *params = &priv->channels.params;
	struct mlx5e_channel *c;

	if (unlikely(!mlx5e_xdp_is_active(priv)))
		return -ENETDOWN;

	if (unlikely(qid >= params->num_channels))
		return -EINVAL;

	c = priv->channels.c[qid];

	if (!napi_if_scheduled_mark_missed(&c->napi)) {
		/* To avoid WQE overrun, don't post a NOP if async_icosq is not
		 * active and not polled by NAPI. Return 0, because the upcoming
		 * activate will trigger the IRQ for us.
		 */
		if (unlikely(!test_bit(MLX5E_SQ_STATE_ENABLED,
				       &c->async_icosq->state)))
			return 0;

		if (test_and_set_bit(MLX5E_SQ_STATE_PENDING_XSK_TX,
				     &c->async_icosq->state))
			return 0;

		mlx5e_trigger_napi_async_icosq(c);
	}

	return 0;
}

/* When TX fails (because of the size of the packet), we need to get completions
 * in order, so post a NOP to get a CQE. Since AF_XDP doesn't distinguish
 * between successful TX and errors, handling in mlx5e_poll_xdpsq_cq is the
 * same.
 */
static void mlx5e_xsk_tx_post_err(struct mlx5e_xdpsq *sq,
				  union mlx5e_xdp_info *xdpi)
{
	u16 pi = mlx5_wq_cyc_ctr2ix(&sq->wq, sq->pc);
	struct mlx5e_xdp_wqe_info *wi = &sq->db.wqe_info[pi];
	struct mlx5e_tx_wqe *nopwqe;

	wi->num_wqebbs = 1;
	wi->num_pkts = 1;

	nopwqe = mlx5e_post_nop(&sq->wq, sq->sqn, &sq->pc);
	mlx5e_xdpi_fifo_push(&sq->db.xdpi_fifo, *xdpi);
	if (xp_tx_metadata_enabled(sq->xsk_pool))
		mlx5e_xdpi_fifo_push(&sq->db.xdpi_fifo,
				     (union mlx5e_xdp_info) { .xsk_meta = {} });
	sq->doorbell_cseg = &nopwqe->ctrl;
}

bool mlx5e_xsk_tx(struct mlx5e_xdpsq *sq, unsigned int budget)
{
	struct xsk_buff_pool *pool = sq->xsk_pool;
	struct xsk_tx_metadata *meta = NULL;
	union mlx5e_xdp_info xdpi;
	bool work_done = true;
	bool flush = false;

	xdpi.mode = MLX5E_XDP_XMIT_MODE_XSK;

	for (; budget; budget--) {
		int check_result = INDIRECT_CALL_2(sq->xmit_xdp_frame_check,
						   mlx5e_xmit_xdp_frame_check_mpwqe,
						   mlx5e_xmit_xdp_frame_check,
						   sq);
		struct mlx5e_xmit_data xdptxd = {};
		struct xdp_desc desc;
		bool ret;

		if (unlikely(check_result < 0)) {
			work_done = false;
			break;
		}

		if (!xsk_tx_peek_desc(pool, &desc)) {
			/* TX will get stuck until something wakes it up by
			 * triggering NAPI. Currently it's expected that the
			 * application calls sendto() if there are consumed, but
			 * not completed frames.
			 */
			break;
		}

		xdptxd.dma_addr = xsk_buff_raw_get_dma(pool, desc.addr);
		xdptxd.data = xsk_buff_raw_get_data(pool, desc.addr);
		xdptxd.len = desc.len;
		meta = xsk_buff_get_metadata(pool, desc.addr, desc.options);

		xsk_buff_raw_dma_sync_for_device(pool, xdptxd.dma_addr, xdptxd.len);

		ret = INDIRECT_CALL_2(sq->xmit_xdp_frame, mlx5e_xmit_xdp_frame_mpwqe,
				      mlx5e_xmit_xdp_frame, sq, &xdptxd,
				      check_result, &meta);
		if (unlikely(!ret)) {
			if (sq->mpwqe.wqe)
				mlx5e_xdp_mpwqe_complete(sq);

			mlx5e_xsk_tx_post_err(sq, &xdpi);
		} else {
			mlx5e_xdpi_fifo_push(&sq->db.xdpi_fifo, xdpi);
			if (xp_tx_metadata_enabled(sq->xsk_pool)) {
				struct xsk_tx_metadata_compl compl;

				xsk_tx_metadata_to_compl(meta, &compl);
				XSK_TX_COMPL_FITS(void *);

				mlx5e_xdpi_fifo_push(&sq->db.xdpi_fifo,
						     (union mlx5e_xdp_info)
						     { .xsk_meta = compl });
			}
		}

		flush = true;
	}

	if (flush) {
		if (sq->mpwqe.wqe)
			mlx5e_xdp_mpwqe_complete(sq);
		mlx5e_xmit_xdp_doorbell(sq);

		xsk_tx_release(pool);
	}

	return !(budget && work_done);
}

/* TX descriptors that one poll takes with explicit return. Each batch gets
 * a doorbell and a completion, so the device sends while the NAPI posts the
 * next one, and the completion ring frees up in steps rather than all at
 * once. Above a busy-poll batch, so that a kick stays one poll.
 */
#define MLX5E_XSK_MP_TX_BATCH 512

/* TX with explicit return on the RQ, see xsk_mp_tx_pool(): whole packets,
 * with a data segment per descriptor. An empty head takes none, and gives
 * the packet its metadata.
 */
bool mlx5e_xsk_mp_tx(struct mlx5e_xdpsq *sq, struct xsk_buff_pool *pool,
		     int budget)
{
	struct mlx5e_xmit_data_frags txd = {};
	dma_addr_t dma[MAX_SKB_FRAGS];
	struct skb_shared_info sinfo;
	union mlx5e_xdp_info xdpi;
	u32 i, n, room;

	if (!pool || !budget)
		return false;

	/* A packet of k descriptors takes a regular WQE of at most k WQEBBs,
	 * with up to k - 1 WQEBBs of padding before it, or a NOP if it fails
	 */
	room = mlx5_wq_cyc_get_size(&sq->wq) - (u16)(sq->pc - sq->cc);
	room = room > sq->stop_room ? (room - sq->stop_room) / 2 : 0;
	room = min(room, MLX5E_XSK_MP_TX_BATCH);
	n = xsk_mp_tx_peek(pool, room);

	txd.sinfo = &sinfo;
	txd.dma_arr = dma;
	for (i = 0; i < n; i++) {
		struct xdp_desc *desc = &pool->tx_descs[i];
		struct xsk_tx_metadata *meta;
		u8 nr = 0, head;

		meta = xsk_buff_get_metadata(pool, desc->addr, desc->options);
		head = !desc->len;
		if (head) {
			desc = &pool->tx_descs[++i];
			/* Without metadata the head changes nothing */
			if (!meta)
				meta = xsk_buff_get_metadata(pool, desc->addr,
							     desc->options);
		}
		txd.xd.dma_addr = xsk_buff_raw_get_dma(pool, desc->addr);
		txd.xd.data = xsk_buff_raw_get_data(pool, desc->addr);
		txd.xd.len = desc->len;
		xsk_buff_raw_dma_sync_for_device(pool, txd.xd.dma_addr,
						 desc->len);
		sinfo.xdp_frags_size = 0;
		while (desc->options & XDP_PKT_CONTD) {
			desc = &pool->tx_descs[++i];
			dma[nr] = xsk_buff_raw_get_dma(pool, desc->addr);
			xsk_buff_raw_dma_sync_for_device(pool, dma[nr],
							 desc->len);
			skb_frag_size_set(&sinfo.frags[nr++], desc->len);
			sinfo.xdp_frags_size += desc->len;
		}
		sinfo.nr_frags = nr;
		txd.xd.has_frags = !!nr;
		/* The completion counts the head as a fragment */
		xdpi.mode = nr + head ? MLX5E_XDP_XMIT_MODE_XSK_FRAGS :
					MLX5E_XDP_XMIT_MODE_XSK;

		if (unlikely(!INDIRECT_CALL_2(sq->xmit_xdp_frame,
					      mlx5e_xmit_xdp_frame_mpwqe,
					      mlx5e_xmit_xdp_frame, sq, &txd.xd,
					      0, &meta))) {
			mlx5e_xsk_tx_post_err(sq, &xdpi);
		} else {
			mlx5e_xdpi_fifo_push(&sq->db.xdpi_fifo, xdpi);
			if (xp_tx_metadata_enabled(pool)) {
				struct xsk_tx_metadata_compl compl;

				xsk_tx_metadata_to_compl(meta, &compl);
				mlx5e_xdpi_fifo_push(&sq->db.xdpi_fifo,
						     (union mlx5e_xdp_info)
						     { .xsk_meta = compl });
			}
		}
		if (nr + head)
			mlx5e_xdpi_fifo_push(&sq->db.xdpi_fifo,
					     (union mlx5e_xdp_info)
					     { .page.num = nr + head });
	}

	if (n)
		mlx5e_xmit_xdp_doorbell(sq);

	return n && n == room;
}
