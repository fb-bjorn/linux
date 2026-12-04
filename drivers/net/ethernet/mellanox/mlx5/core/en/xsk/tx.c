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

static void mlx5e_xsk_tx_push(struct mlx5e_xdpsq *sq, u8 ndescs,
			      struct xsk_tx_metadata *meta)
{
	struct mlx5e_xdp_info_fifo *fifo = &sq->db.xdpi_fifo;
	union mlx5e_xdp_info xdpi = {
		.mode = MLX5E_XDP_XMIT_MODE_XSK,
		.xsk_ndescs = ndescs,
	};

	mlx5e_xdpi_fifo_push(fifo, xdpi);
	if (!xp_tx_metadata_enabled(sq->xsk_pool))
		return;

	XSK_TX_COMPL_FITS(void *);
	xsk_tx_metadata_to_compl(meta, &xdpi.xsk_meta);
	mlx5e_xdpi_fifo_push(fifo, xdpi);
}

/* Post a NOP to keep completions in order when a packet cannot be sent. */
static void mlx5e_xsk_tx_post_err(struct mlx5e_xdpsq *sq, u8 ndescs)
{
	struct mlx5e_xdp_wqe_info *wi;
	struct mlx5e_tx_wqe *nopwqe;
	u16 pi;

	if (sq->mpwqe.wqe)
		mlx5e_xdp_mpwqe_complete(sq);

	pi = mlx5_wq_cyc_ctr2ix(&sq->wq, sq->pc);
	wi = &sq->db.wqe_info[pi];
	wi->num_wqebbs = 1;
	wi->num_pkts = 1;

	nopwqe = mlx5e_post_nop(&sq->wq, sq->sqn, &sq->pc);
	mlx5e_xsk_tx_push(sq, ndescs, NULL);
	sq->doorbell_cseg = &nopwqe->ctrl;
}

enum mlx5e_xsk_xmit_mode {
	MLX5E_XSK_XMIT_DEFAULT,
	MLX5E_XSK_XMIT_SEND,
};

static void mlx5e_xsk_tx_one(struct mlx5e_xdpsq *sq,
			     const struct xdp_desc *desc, int check_result,
			     enum mlx5e_xsk_xmit_mode mode)
{
	struct xsk_buff_pool *pool = sq->xsk_pool;
	struct mlx5e_xmit_data xd = {};
	struct xsk_tx_metadata *meta;
	bool ret;

	xd.dma_addr = xsk_buff_raw_get_dma(pool, desc->addr);
	xd.data = xsk_buff_raw_get_data(pool, desc->addr);
	xd.len = desc->len;
	meta = xsk_buff_get_metadata(pool, desc->addr, desc->options);

	xsk_buff_raw_dma_sync_for_device(pool, xd.dma_addr, xd.len);

	if (mode == MLX5E_XSK_XMIT_SEND)
		ret = mlx5e_xmit_xsk_send(sq, &xd, &meta);
	else
		ret = INDIRECT_CALL_2(sq->xmit_xdp_frame,
				      mlx5e_xmit_xdp_frame_mpwqe,
				      mlx5e_xmit_xdp_frame, sq, &xd,
				      check_result, &meta);
	if (unlikely(!ret)) {
		mlx5e_xsk_tx_post_err(sq, 1);
		return;
	}

	mlx5e_xsk_tx_push(sq, 1, meta);
}

static void mlx5e_xsk_tx_chain(struct mlx5e_xdpsq *sq,
			       const struct xdp_desc *desc, u8 ndescs)
{
	struct xsk_buff_pool *pool = sq->xsk_pool;
	dma_addr_t dma_arr[MLX5E_XSK_MAX_SEGS];
	struct mlx5e_xmit_data_frags tx = {};
	u8 inline_hdr[MLX5E_XDP_MIN_INLINE];
	struct xsk_tx_metadata *meta;
	struct skb_shared_info sinfo;
	u32 copied = 0;
	int i;

	/* Gather the inline header before handing the payload to the NIC. */
	tx.xd.data = inline_hdr;
	if (sq->min_inline_mode != MLX5_INLINE_MODE_NONE)
		tx.xd.len = sizeof(inline_hdr);

	sinfo.xdp_frags_size = 0;
	sinfo.nr_frags = 0;
	for (i = 0; i < ndescs; i++) {
		dma_addr_t dma = xsk_buff_raw_get_dma(pool, desc[i].addr);
		u32 len = desc[i].len;

		if (copied < tx.xd.len) {
			void *data = xsk_buff_raw_get_data(pool, desc[i].addr);
			u32 n = min(len, tx.xd.len - copied);

			memcpy(inline_hdr + copied, data, n);
			copied += n;
			dma += n;
			len -= n;
		}
		if (!len)
			continue;

		xsk_buff_raw_dma_sync_for_device(pool, dma, len);
		dma_arr[sinfo.nr_frags] = dma;
		skb_frag_size_set(&sinfo.frags[sinfo.nr_frags++], len);
		sinfo.xdp_frags_size += len;
	}
	if (unlikely(copied < tx.xd.len)) {
		sq->stats->err++;
		goto post_err;
	}

	tx.xd.has_frags = !!sinfo.nr_frags;
	tx.sinfo = &sinfo;
	tx.dma_arr = dma_arr;
	meta = xsk_buff_get_metadata(pool, desc->addr, desc->options);

	if (!mlx5e_xmit_xsk_send(sq, &tx.xd, &meta))
		goto post_err;

	mlx5e_xsk_tx_push(sq, ndescs, meta);
	return;

post_err:
	mlx5e_xsk_tx_post_err(sq, ndescs);
}

static bool mlx5e_xsk_tx_sg(struct mlx5e_xdpsq *sq, unsigned int budget)
{
	struct xsk_buff_pool *pool = sq->xsk_pool;
	bool use_mpwqe = !xp_tx_metadata_enabled(pool);
	u32 wq_sz = mlx5_wq_cyc_get_size(&sq->wq);
	const u32 max_segs = MLX5E_XSK_MAX_SEGS;
	u16 ds_cnt, wqebbs, stop_room;
	bool busy = true;

	/* Include the inline header in the maximum WQE size. */
	ds_cnt = MLX5E_TX_WQE_EMPTY_DS_COUNT + max_segs + 1;
	wqebbs = DIV_ROUND_UP(ds_cnt, MLX5_SEND_WQEBB_NUM_DS);
	stop_room = MLX5E_STOP_ROOM(wqebbs);

	while (budget >= max_segs) {
		u32 avail = wq_sz - (u16)(sq->pc - sq->cc);
		u32 batch = min_t(u32, budget, avail / stop_room);
		u32 consumed, ndescs, i;

		/* Allow a WQE and page padding per descriptor. */
		if (batch < max_segs) {
			sq->stats->full++;
			break;
		}

		ndescs = xsk_tx_peek_release_batch(pool, batch, &consumed);
		if (!consumed) {
			busy = false;
			break;
		}

		for (i = 0; i < ndescs;) {
			const struct xdp_desc *desc = &pool->tx_descs[i];
			enum mlx5e_xsk_xmit_mode mode;
			u32 room;
			u8 n = 1;

			while (!xsk_is_eop_desc(&desc[n - 1]))
				n++;

			i += n;
			if (n > 1) {
				mlx5e_xsk_tx_chain(sq, desc, n);
				continue;
			}

			/* Keep SEND room for the rest of the batch. */
			room = sq->stop_room + (ndescs - i) * stop_room;
			avail = wq_sz - (u16)(sq->pc - sq->cc);
			mode = MLX5E_XSK_XMIT_SEND;
			/* MPWQE metadata applies to the entire WQE. */
			if (use_mpwqe && (sq->mpwqe.wqe || avail >= room))
				mode = MLX5E_XSK_XMIT_DEFAULT;
			mlx5e_xsk_tx_one(sq, desc, 0, mode);
		}
		if (sq->mpwqe.wqe)
			mlx5e_xdp_mpwqe_complete(sq);
		budget -= consumed;
	}

	mlx5e_xmit_xdp_doorbell(sq);
	return busy;
}

bool mlx5e_xsk_tx(struct mlx5e_xdpsq *sq, unsigned int budget)
{
	struct xsk_buff_pool *pool = sq->xsk_pool;
	bool work_done = true;
	bool flush = false;

	if (pool->umem->flags & XDP_UMEM_SG_FLAG)
		return mlx5e_xsk_tx_sg(sq, budget);

	for (; budget; budget--) {
		int check_result = INDIRECT_CALL_2(sq->xmit_xdp_frame_check,
						   mlx5e_xmit_xdp_frame_check_mpwqe,
						   mlx5e_xmit_xdp_frame_check,
						   sq);
		struct xdp_desc desc;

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

		mlx5e_xsk_tx_one(sq, &desc, check_result,
				 MLX5E_XSK_XMIT_DEFAULT);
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
