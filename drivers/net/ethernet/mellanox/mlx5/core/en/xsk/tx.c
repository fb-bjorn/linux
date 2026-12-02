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

static void mlx5e_xsk_tx_one(struct mlx5e_xdpsq *sq,
			     const struct xdp_desc *desc, int check_result)
{
	struct xsk_buff_pool *pool = sq->xsk_pool;
	struct xsk_tx_metadata *meta;
	struct mlx5e_xmit_data xd = {};
	bool ret;

	xd.dma_addr = xsk_buff_raw_get_dma(pool, desc->addr);
	xd.data = xsk_buff_raw_get_data(pool, desc->addr);
	xd.len = desc->len;
	meta = xsk_buff_get_metadata(pool, desc->addr, desc->options);

	xsk_buff_raw_dma_sync_for_device(pool, xd.dma_addr, xd.len);

	ret = INDIRECT_CALL_2(sq->xmit_xdp_frame, mlx5e_xmit_xdp_frame_mpwqe,
			      mlx5e_xmit_xdp_frame, sq, &xd,
			      check_result, &meta);
	if (unlikely(!ret)) {
		mlx5e_xsk_tx_post_err(sq, 1);
		return;
	}

	mlx5e_xsk_tx_push(sq, 1, meta);
}

bool mlx5e_xsk_tx(struct mlx5e_xdpsq *sq, unsigned int budget)
{
	struct xsk_buff_pool *pool = sq->xsk_pool;
	bool work_done = true;
	bool flush = false;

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

		mlx5e_xsk_tx_one(sq, &desc, check_result);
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
