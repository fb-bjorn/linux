// SPDX-License-Identifier: GPL-2.0
/* AF_XDP RX and TX with explicit return
 *
 * Userspace hands UMEM chunks of a power of two pages to the kernel
 * through the FILL ring, and only XDP_RX_CHUNK_RETURNED gives them back.
 * Each chunk becomes a net_iov of a page pool memory provider, a page of the
 * pool's order, and the device splits it as it splits pages: a chunk may hold
 * several RX buffers, and a packet may span chunks. Each buffer of a packet
 * that XDP redirects to the socket becomes one RX descriptor, at the address
 * the device chose.
 *
 * The socket drops the page pool references of the buffers it takes, those
 * of a run of buffers of one chunk together, once a buffer of another chunk
 * comes or the NAPI poll ends. A chunk goes back to userspace once nothing
 * in the kernel uses it, if a buffer of it reached the socket: the last
 * descriptor of the run that freed it carries
 * XDP_RX_CHUNK_RETURNED, or, when the device lets go of the chunk later, an
 * empty descriptor at the chunk does:
 *
 *   FILL 0x7000
 *   RX {0x7100, A}
 *   RX {0x7900, B, XDP_RX_CHUNK_RETURNED}
 * or
 *   RX {0x7000, 0, XDP_RX_CHUNK_RETURNED}
 *
 * Such a chunk no longer counts against its page pool, so that chunks that
 * userspace keeps hold no page pool alive, and the page pool that takes it
 * from FILL counts it again. Chunks whose buffers all stayed in the kernel, as
 * for dropped packets, stay in the kernel.
 *
 * One context at a time owns the provider state of a queue: the queue's
 * NAPI, in softirq, busy polling or its thread, or a driver operation that
 * runs only while that NAPI cannot use the rings, as a queue restart or an
 * error recovery does. A driver that lets the provider in agrees, see
 * PP_FLAG_ALLOW_XSK_NETMEM. It fills and drains its rings only while
 * the queue's NAPI cannot use them, and the buffers leave it only to the
 * queue's socket, which drops its references in that NAPI. So the owner
 * makes every last put of a chunk, and reads FILL, writes the RX ring and
 * changes the chunk states and counts below without a lock. The exception
 * is a page pool that goes away: it releases the chunks it never handed
 * out from any context, onto a lock-free list.
 *
 * The RX ring keeps room for one descriptor per chunk that the kernel owes
 * back, so a return never waits for room: a packet that would leave less is
 * dropped.
 *
 * The kernel maps the chunks through the UMEM mapping, so XDP programs read
 * and write the packets in place, and their metadata lands in front of the
 * first buffer. The kernel stores none of its own data in the chunks: the
 * shared info of a packet lives in the buffer pool, see %XDP_FLAGS_SINFO_EXT,
 * and the core turns every verdict that would build an skb or a frame in the
 * buffers into a drop, after a copy to the stack for XDP_PASS.
 *
 * Drivers that set &net_device.xsk_mp_tx transmit in zero copy from the
 * NAPI of the queue: they take TX descriptors of the pool, which may point
 * anywhere in a chunk, onto a TX ring of that NAPI, at the DMA addresses
 * of the provider's mapping, see xsk_mp_tx_pool(). Each descriptor
 * completes on the completion ring, as in copy mode.
 */

#include <linux/delay.h>
#include <linux/irq.h>
#include <linux/irq_work.h>
#include <linux/nospec.h>
#include <net/netdev_queues.h>
#include <net/netdev_rx_queue.h>
#include <net/page_pool/helpers.h>
#include <net/page_pool/memory_provider.h>
#include <net/xdp_sock_drv.h>

#include "../core/dev.h"
#include "xsk_queue.h"
#include "xsk_mp.h"

#define XSK_MP_DMA_ATTR (DMA_ATTR_WEAK_ORDERING | DMA_ATTR_SKIP_CPU_SYNC)
/* Chunks a refill tops up to with released ones */
#define XSK_MP_RESERVE	32
/* Milliseconds unbind waits for TX descriptors the device still has */
#define XSK_MP_TX_WAIT	1000

/* &net_iov.mp_state */
enum {
	/* Userspace has the chunk */
	XSK_MP_USER,
	/* The kernel has it */
	XSK_MP_KERNEL,
};

/* The first cache lines hold what the queue NAPI uses for every packet.
 * @pend, @pend_nr, @owed, @flush, @ret_pp, @ret_nr, @room, @head, @head_nr
 * and @fq belong to the owner of the queue, see the top of this file. Setup
 * and teardown publish @tx, @xs and @rx.
 */
struct xsk_mp {
	struct xsk_mp_area xa;
	/* Chunk of the last buffers the socket took in this NAPI poll, and
	 * their number. Their references are dropped together, see
	 * xsk_mp_drop_pend(). Set only from the socket taking a buffer until
	 * the flush of that poll, or a return in between.
	 */
	struct net_iov *pend;
	u32 pend_nr;
	/* Chunks marked mp_hand_off, whose returns the RX ring keeps room
	 * for, see xsk_mp_rcv()
	 */
	u32 owed;
	/* The socket is on the flush list of this NAPI poll */
	u8 flush;
	/* The queue NAPI takes TX descriptors, see xsk_mp_tx_pool() */
	u8 tx;
	/* The receiving socket, see xsk_mp_add_sock() */
	struct xdp_sock *xs;
	/* Page pool of the chunks that went back to userspace and still count
	 * against it, and their number, see xsk_mp_returned()
	 */
	struct page_pool *ret_pp;
	u32 ret_nr;
	/* Descriptors that packets of one buffer may still take in this NAPI
	 * poll before the RX ring is read again, see xsk_mp_room(). At most
	 * zero outside a poll.
	 */
	int room;
	/* RX ring of @xs, set with it */
	struct xsk_queue *rx;
	/* Chunk of the last empty heads that stayed in the kernel in this
	 * NAPI poll, and their number, see xsk_mp_put_head()
	 */
	struct net_iov *head;
	u32 head_nr;

	struct device *dev ____cacheline_aligned_in_smp;
	struct xsk_buff_pool *pool;
	/* NULL once no queue uses the provider */
	struct netdev_rx_queue *rxq;
	refcount_t refs;
	/* NULL once no queue refills from the provider. xsk_mp_stop() unmaps
	 * the UMEM only if it finds fq set, so a stuck TX clears it first,
	 * see xsk_mp_unbind().
	 */
	struct xsk_queue *fq;
	/* A socket received on the queue, so no other may */
	u8 rx_taken;
	/* One node per chunk: chunks that page pools released, from any
	 * context
	 */
	struct llist_node *nodes;
	struct llist_head released;
	/* Schedules kick_napi on the CPU of its IRQ, see xsk_mp_wakeup() */
	struct irq_work kick_work;
	struct napi_struct *kick_napi;
};

static void xsk_mp_free(struct xsk_mp *mp)
{
	kvfree(mp->nodes);
	kvfree(mp->xa.area.niovs);
	kfree(mp);
}

/* Hard IRQ context, as the IRQ of the NAPI would be */
static void xsk_mp_kick_work(struct irq_work *work)
{
	struct xsk_mp *mp = container_of(work, struct xsk_mp, kick_work);

	__napi_schedule_irqoff(READ_ONCE(mp->kick_napi));
}

static void xsk_mp_put(struct xsk_mp *mp)
{
	if (refcount_dec_and_test(&mp->refs))
		xsk_mp_free(mp);
}

static int xsk_mp_init(struct page_pool *pp)
{
	struct xsk_mp *mp = pp->mp_priv;
	unsigned int shift;

	shift = mp->xa.shift;

	/* Each net_iov is one chunk, a page of the pool's order, mapped for
	 * one device
	 */
	if (pp->p.order + PAGE_SHIFT != shift)
		return -EINVAL;
	if (pp->p.dev != mp->dev ||
	    pp->p.offset + pp->p.max_len > BIT(shift))
		return -EINVAL;
	/* A chunk that its page pool takes back from FILL keeps the page
	 * pool info, see xsk_mp_take_fill(), and would miss the callback
	 */
	if (pp->slow.init_callback)
		return -EOPNOTSUPP;
	/* The UMEM needs more chunks than the driver's rings may post at
	 * once, plus the page pool cache. Rings that hold every chunk leave
	 * none to post in place of the ones the device fills. The driver
	 * gives the pages its rings may post in pool_size.
	 */
	if (!pp->p.pool_size)
		return -EINVAL;
	if (pp->p.pool_size + PP_ALLOC_CACHE_SIZE >= mp->xa.area.num_niovs)
		return -ENOSPC;

	refcount_inc(&mp->refs);
	return 0;
}

static void xsk_mp_destroy(struct page_pool *pp)
{
	xsk_mp_put(pp->mp_priv);
}

/* Takes the chunks of FILL entries into the cache of @pp, which holds them
 * from now on: a chunk that userspace has counts against no page pool. It
 * keeps the info of the page pool it went back from, which takes it back
 * cheaply. Returns the number of chunks taken. The owner of the queue is
 * the only consumer of FILL.
 */
static u32 xsk_mp_take_fill(struct xsk_mp *mp, struct page_pool *pp,
			    struct xsk_queue *fq)
{
	struct net_iov *niov, *niovs = mp->xa.area.niovs;
	u32 i, entries, cons, mask, nr, n = 0, held = 0;
	unsigned int shift = mp->xa.shift;
	struct xdp_umem_ring *ring;
	netmem_ref netmem;
	bool in_kernel;
	u64 addr;

	/* One cache worth, bounding NAPI work */
	entries = fq ? xskq_cons_nb_entries(fq, PP_ALLOC_CACHE_SIZE) : 0;
	if (!entries)
		return 0;

	nr = mp->xa.area.num_niovs;
	ring = (struct xdp_umem_ring *)fq->ring;
	mask = fq->ring_mask;
	cons = fq->cached_cons;
	for (i = 0; i < entries; i++) {
		addr = ring->desc[(cons + i) & mask];
		niov = &niovs[array_index_nospec((u32)(addr >> shift), nr)];
		/* A chunk on FILL twice would be in two places at once. This
		 * pairs with the release that gave it to userspace.
		 */
		in_kernel = smp_load_acquire(&niov->mp_state) != XSK_MP_USER;
		if (unlikely(addr >= (u64)nr << shift || in_kernel)) {
			fq->invalid_descs++;
			continue;
		}

		WRITE_ONCE(niov->mp_state, XSK_MP_KERNEL);
		netmem = net_iov_to_netmem(niov);
		if (netmem_get_pp(netmem) == pp)
			held++;
		else
			net_mp_niov_set_page_pool(pp, niov);
		pp->alloc.cache[n++] = netmem;
	}
	net_mp_hold_page_pool(pp, held);

	xskq_cons_release_n(fq, entries);
	__xskq_cons_release(fq);
	return n;
}

/* Tops up the cache of @pp, which holds @n chunks, with chunks that page
 * pools released. A reserve, not a source. Each chunk it adds stays in
 * circulation, so take only what FILL could not give. The owner of the
 * queue is the only consumer of the list, as llist_del_first() needs.
 */
static u32 xsk_mp_take_released(struct xsk_mp *mp, struct page_pool *pp,
				u32 n)
{
	struct llist_node *node;
	struct net_iov *niov;

	/* The page pool cache has 8 entries with 64K pages */
	while (n < min(XSK_MP_RESERVE, PP_ALLOC_CACHE_SIZE)) {
		node = llist_del_first(&mp->released);
		if (!node)
			break;
		niov = &mp->xa.area.niovs[node - mp->nodes];
		net_mp_niov_set_page_pool(pp, niov);
		pp->alloc.cache[n++] = net_iov_to_netmem(niov);
	}
	return n;
}

/* Counts the returned chunks off their page pool, before the RX ring shows
 * them and before the owner lets go of the queue, so the batch is empty
 * outside a NAPI poll. The page pool, and with it the provider, may go
 * once its chunks no longer count against it, so touch neither after that.
 */
static void xsk_mp_flush_returned(struct xsk_mp *mp)
{
	struct page_pool *pp = mp->ret_pp;
	u32 nr = mp->ret_nr;

	if (!nr)
		return;
	mp->ret_pp = NULL;
	mp->ret_nr = 0;
	net_mp_release_page_pool(pp, nr);
}

/* A chunk that goes back to userspace no longer counts against its page
 * pool, so that chunks that userspace keeps hold no old page pool of a
 * restarted queue alive. It keeps the page pool info, see
 * xsk_mp_take_fill(). Returns count off their page pool in batches, see
 * xsk_mp_flush_returned().
 */
static void xsk_mp_returned(struct xsk_mp *mp, struct net_iov *niov)
{
	struct page_pool *pp = netmem_get_pp(net_iov_to_netmem(niov));

	if (pp != mp->ret_pp) {
		xsk_mp_flush_returned(mp);
		mp->ret_pp = pp;
	}
	mp->ret_nr++;
}

/* Gives @niov back on an empty RX descriptor. The device let go of it after
 * the socket dropped its references, so this comes after the descriptors
 * of its buffers, and the room that the receive path keeps for it is there,
 * unless userspace moved the consumer back, which costs it only its own
 * descriptors.
 */
static void xsk_mp_return(struct xsk_mp *mp, struct xdp_sock *xs,
			  struct net_iov *niov)
{
	xsk_mp_returned(mp, niov);
	mp->owed--;
	/* Pairs with xsk_mp_take_fill() */
	smp_store_release(&niov->mp_state, XSK_MP_USER);
	__xskq_prod_reserve_desc(xs->rx,
				 (u64)net_iov_idx(niov) << mp->xa.shift,
				 0, XDP_RX_CHUNK_RETURNED);
}

/* Shows what the owner put on the RX ring outside the flush of a poll */
static void xsk_mp_publish(struct xsk_mp *mp, struct xdp_sock *xs)
{
	xsk_mp_flush_returned(mp);
	xskq_prod_submit(xs->rx);
	xs->sk.sk_data_ready(&xs->sk);
}

/* Drops the references of the buffers the socket took from one chunk. Only
 * the owner of the queue changes the count of a chunk that delivers to the
 * socket, so this needs no atomic. Inlined into the fast path and the run
 * ends, each per packet.
 */
static __always_inline void xsk_mp_drop_pend(struct xsk_mp *mp,
					     struct xdp_sock *xs)
{
	struct net_iov *niov = mp->pend;
	struct xdp_rxtx_ring *ring;
	atomic_long_t *count;
	long left;

	if (!niov)
		return;

	mp->pend = NULL;
	count = netmem_get_pp_ref_count_ref(net_iov_to_netmem(niov));
	left = atomic_long_read(count) - mp->pend_nr;
	mp->pend_nr = 0;
	if (left > 0) {
		/* The device still uses it: its last put hands it off, onto
		 * a descriptor that the RX ring keeps room for
		 */
		atomic_long_set(count, left);
		if (!niov->mp_hand_off) {
			niov->mp_hand_off = 1;
			mp->owed++;
			mp->room--;
		}
		return;
	}

	/* Free: back to userspace with the last descriptor of the run, with
	 * the count of a free netmem. No return comes between a run and its
	 * end, see xsk_mp_hand_off(), so that is the last one reserved.
	 */
	atomic_long_set(count, 1);
	mp->owed -= niov->mp_hand_off;
	niov->mp_hand_off = 0;
	xsk_mp_returned(mp, niov);
	/* Pairs with xsk_mp_take_fill() */
	smp_store_release(&niov->mp_state, XSK_MP_USER);
	ring = (struct xdp_rxtx_ring *)xs->rx->ring;
	ring->desc[(xs->rx->cached_prod - 1) & xs->rx->ring_mask].options |=
		XDP_RX_CHUNK_RETURNED;
}

/* The socket takes a buffer of @niov at the next RX descriptor. Inlined
 * into the fast path and the general one, each per packet.
 */
static __always_inline void xsk_mp_take_buf(struct xsk_mp *mp,
					    struct xdp_sock *xs,
					    struct net_iov *niov)
{
	if (mp->pend != niov) {
		xsk_mp_drop_pend(mp, xs);
		mp->pend = niov;
	}
	mp->pend_nr++;
}

static netmem_ref xsk_mp_alloc_netmems(struct page_pool *pp, gfp_t gfp)
{
	/* The NAPI owns the need_wakeup flags, see xsk_mp_tx_peek() */
	bool napi = in_softirq() && !in_hardirq();
	struct xsk_mp *mp = pp->mp_priv;
	struct xsk_queue *fq;
	dma_addr_t dma;
	u32 i, n;

	/* An owner outside the NAPI holds the instance lock. The pool keeps
	 * its device while the provider backs a queue, unlike @rxq, which
	 * stop clears.
	 */
	lockdep_assert_once(napi || lockdep_is_held(&mp->pool->netdev->lock));

	/* See xsk_mp_stop() */
	fq = READ_ONCE(mp->fq);
	/* The page pool asks only once its cache is empty */
	n = xsk_mp_take_fill(mp, pp, fq);
	n = xsk_mp_take_released(mp, pp, n);
	/* Ask for a wakeup only while FILL runs dry, as zero copy drivers do:
	 * a wakeup schedules the NAPI, which a busy poller would rather run
	 * itself. Process context refills new queues only and leaves the
	 * flag to bind and to their NAPI, which the driver runs once after a
	 * start.
	 */
	if (napi && fq) {
		if (!n) {
			xsk_set_rx_need_wakeup(mp->pool);
			/* Userspace that put chunks on FILL before it saw the
			 * flag gave no wakeup, and the device may have no
			 * buffer left to raise one, so look at FILL once more.
			 * Pairs with a full barrier in userspace between the
			 * FILL producer and the read of the flag.
			 */
			smp_mb();
			n = xsk_mp_take_fill(mp, pp, fq);
		}
		if (n)
			xsk_clear_rx_need_wakeup(mp->pool);
	}
	if (fq && !n)
		fq->queue_empty_descs++;
	if (!n)
		return 0;

	/* Coherent devices need no sync: test that once per refill */
	if (dma_dev_need_sync(pp->p.dev)) {
		for (i = 0; i < n; i++) {
			dma = page_pool_get_dma_addr_netmem(pp->alloc.cache[i]);
			dma_sync_single_range_for_device(pp->p.dev, dma,
							 pp->p.offset,
							 pp->p.max_len,
							 pp->p.dma_dir);
		}
	}

	pp->alloc.count = n - 1;
	return pp->alloc.cache[n - 1];
}

static bool xsk_mp_release_netmem(struct page_pool *pp, netmem_ref netmem)
{
	struct net_iov *niov = netmem_to_net_iov(netmem);
	struct xsk_mp *mp = pp->mp_priv;

	net_mp_niov_clear_page_pool(niov);
	llist_add(&mp->nodes[net_iov_idx(niov)], &mp->released);
	return false;
}

/* The last put of a chunk with a buffer in userspace, by the owner of the
 * queue: the chunk goes back to userspace
 */
static bool xsk_mp_hand_off(struct page_pool *pp, netmem_ref netmem)
{
	struct net_iov *niov = netmem_to_net_iov(netmem);
	struct xsk_mp *mp = pp->mp_priv;
	struct net_iov *pending;
	struct xdp_sock *xs;

	niov->mp_hand_off = 0;
	/* An owner outside the NAPI, as a queue restart or an RX error
	 * recovery, runs in process context. The read section keeps the
	 * socket and its RX ring until this is done, see xsk_mp_del_sock().
	 */
	rcu_read_lock();
	xs = READ_ONCE(mp->xs);
	if (!xs) {
		/* Without a receiver the chunk is the application's again,
		 * and counts against @pp no longer. @pp, and with it the
		 * provider, may go once it does, so touch neither after that.
		 */
		/* Pairs with xsk_mp_take_fill() */
		smp_store_release(&niov->mp_state, XSK_MP_USER);
		net_mp_release_page_pool(pp, 1);
		rcu_read_unlock();
		return true;
	}

	/* A NAPI poll that delivered to the socket shows the descriptor with
	 * its flush, as when the driver cleans its rings after its packets
	 * or a program drops a packet. A pending run ends first, so that its
	 * last descriptor stays the last of the run. A NAPI after its flush,
	 * as when the driver reposts buffers, shows the descriptor at once,
	 * and so does an owner outside the NAPI, which runs only while the
	 * NAPI cannot. Only the NAPI of the queue puts the socket on its
	 * flush list, see &xsk_mp.flush.
	 */
	pending = mp->pend;
	xsk_mp_drop_pend(mp, xs);
	xsk_mp_return(mp, xs, niov);
	if (!pending && !mp->flush)
		xsk_mp_publish(mp, xs);
	rcu_read_unlock();
	return true;
}

static int xsk_mp_nl_fill(void *mp_priv, struct sk_buff *rsp,
			  struct netdev_rx_queue *rxq)
{
	/* Queue dumps show NETDEV_A_QUEUE_XSK through the queue's pool */
	if (rxq)
		return 0;
	return nla_put_empty_nest(rsp, NETDEV_A_PAGE_POOL_XSK);
}

/* No queue DMAs to the UMEM any longer: the queue restarted without the
 * provider, or the device went away, so nothing refills from it
 */
static void xsk_mp_stop(struct xsk_mp *mp)
{
	struct xsk_queue *fq = mp->fq;

	WRITE_ONCE(mp->rxq, NULL);
	WRITE_ONCE(mp->fq, NULL);
	/* Later hand-offs return chunks without descriptors, also if the
	 * receiving socket closes after its device went away and finds no
	 * provider to leave, see xsk_mp_release()
	 */
	WRITE_ONCE(mp->xs, NULL);
	/* Wait for wakeups that found the provider or the queue, for the
	 * irq_work that schedules their NAPI, and for hand-offs that found
	 * the socket
	 */
	synchronize_net();
	irq_work_sync(&mp->kick_work);
	if (fq)
		xp_dma_unmap(mp->pool, XSK_MP_DMA_ATTR);
}

/* Device unregister, after the queue stopped */
static void xsk_mp_uninstall(void *mp_priv, struct netdev_rx_queue *rxq)
{
	memset(&rxq->mp_params, 0, sizeof(rxq->mp_params));
	xsk_mp_stop(mp_priv);
}

static const struct memory_provider_ops xsk_mp_ops = {
	.alloc_netmems	= xsk_mp_alloc_netmems,
	.release_netmem	= xsk_mp_release_netmem,
	.hand_off	= xsk_mp_hand_off,
	.init		= xsk_mp_init,
	.destroy	= xsk_mp_destroy,
	.nl_fill	= xsk_mp_nl_fill,
	.uninstall	= xsk_mp_uninstall,
};

/* The core marks the buffers of such a page pool, see xdp_mark_xsk_umem() */
struct xsk_mp_area *xsk_mp_pp_area(const struct page_pool *pp)
{
	struct xsk_mp *mp;

	if (pp->mp_ops != &xsk_mp_ops)
		return NULL;
	mp = pp->mp_priv;
	return &mp->xa;
}

/* DMA address of chunk @idx, if it is aligned for DMA as a page of its
 * size is. xp_dma_map_chunks() maps each chunk in one piece.
 */
static bool xsk_mp_chunk_dma(struct xsk_buff_pool *pool, u32 idx,
			     dma_addr_t *dma)
{
	u32 n = pool->chunk_size >> PAGE_SHIFT;

	*dma = pool->dma_pages[(u64)idx * n] & ~XSK_NEXT_PG_CONTIG_MASK;
	return !(*dma & (pool->chunk_size - 1));
}

static struct xsk_mp *xsk_mp_create(struct xsk_buff_pool *pool,
				    struct device *dev)
{
	u32 i, nr = pool->umem->chunks;
	struct net_iov *niov;
	struct xsk_mp *mp;
	dma_addr_t dma;

	mp = kzalloc_obj(*mp, GFP_KERNEL_ACCOUNT);
	if (!mp)
		return ERR_PTR(-ENOMEM);

	mp->xa.area.niovs = kvcalloc(nr, sizeof(*niov), GFP_KERNEL_ACCOUNT);
	mp->nodes = kvcalloc(nr, sizeof(*mp->nodes), GFP_KERNEL_ACCOUNT);
	if (!mp->xa.area.niovs || !mp->nodes) {
		xsk_mp_free(mp);
		return ERR_PTR(-ENOMEM);
	}

	mp->xa.area.num_niovs = nr;
	/* One mapping of the whole UMEM: each chunk is contiguous in it */
	mp->xa.vaddr = pool->addrs;
	mp->xa.vsize = (size_t)nr << pool->chunk_shift;
	mp->xa.shift = pool->chunk_shift;
	/* XDP runs on the queue only while the pool is bound, see
	 * xsk_mp_unbind()
	 */
	mp->xa.sinfo = &pool->sinfo;
	mp->dev = dev;
	mp->pool = pool;
	mp->fq = pool->fq;
	init_llist_head(&mp->released);
	mp->kick_work = IRQ_WORK_INIT_HARD(xsk_mp_kick_work);
	refcount_set(&mp->refs, 1);

	for (i = 0; i < nr; i++) {
		niov = &mp->xa.area.niovs[i];
		if (!xsk_mp_chunk_dma(pool, i, &dma)) {
			xsk_mp_free(mp);
			return ERR_PTR(-EINVAL);
		}
		net_iov_init(niov, &mp->xa.area, NET_IOV_XSK);
		if (net_mp_niov_set_dma_addr(niov, dma)) {
			xsk_mp_free(mp);
			return ERR_PTR(-ERANGE);
		}
	}

	return mp;
}

/* Sockets sharing the pool find no provider after the grace period of
 * xsk_mp_stop(), see xsk_wakeup()
 */
static void xsk_mp_detach(struct xsk_buff_pool *pool)
{
	struct xsk_mp *mp = pool->mp;

	WRITE_ONCE(pool->mp, NULL);
	xsk_mp_stop(mp);
	xsk_mp_put(mp);
	static_branch_dec(&xsk_mp_key);
}

/**
 * xsk_mp_bind - install the UMEM of @pool as the provider of an RX queue
 * @pool: buffer pool with an XDP_UMEM_EXPLICIT_RETURN UMEM
 * @dev: device of the queue
 * @queue_id: RX queue
 * @flags: bind flags
 *
 * Context: RTNL and the instance lock of @dev.
 * Return: 0 on success. No copy mode takes over on error.
 */
int xsk_mp_bind(struct xsk_buff_pool *pool, struct net_device *dev,
		u16 queue_id, u16 flags)
{
	struct pp_memory_provider_params p = { .mp_ops = &xsk_mp_ops };
	u32 needed = NETDEV_XDP_ACT_BASIC | NETDEV_XDP_ACT_REDIRECT;
	struct device *dma_dev;
	struct xsk_mp *mp;
	int err;

	/* The provider changes what the program of the queue does to every
	 * packet, and keeps the program from going
	 */
	if (!capable(CAP_NET_ADMIN))
		return -EPERM;

	/* Without a wakeup, a queue that used up the FILL ring stays dry */
	if (!(flags & XDP_USE_NEED_WAKEUP))
		return -EINVAL;

	if (flags & XDP_USE_SG)
		needed |= NETDEV_XDP_ACT_RX_SG;
	/* The queue must receive, and the device must take the queue back
	 * and run programs on what it gives the socket
	 */
	if (!dev->queue_mgmt_ops || (dev->xdp_features & needed) != needed ||
	    queue_id >= dev->real_num_rx_queues)
		return -EOPNOTSUPP;

	/* The program of another device would see a leased queue's packets */
	if (netif_rxq_is_leased(dev, queue_id))
		return -EOPNOTSUPP;

	/* The device of the queue's page pools, which may differ per queue */
	dma_dev = netdev_queue_get_dma_dev(dev, queue_id, NETDEV_QUEUE_TYPE_RX);
	/* A device may have no queue DMA device while it is down */
	if (!dma_dev)
		return netif_running(dev) ? -EOPNOTSUPP : -ENETDOWN;

	/* Without a program, drivers would build skbs from the buffers */
	if (!dev_xdp_drv_prog_held(dev))
		return -ENOENT;

	err = xp_dma_map_chunks(pool, dma_dev, XSK_MP_DMA_ATTR);
	if (err)
		return err;
	/* A shared UMEM keeps the map of its first device, as devmem refuses */
	if (pool->dev != dma_dev) {
		xp_dma_unmap(pool, XSK_MP_DMA_ATTR);
		return -EOPNOTSUPP;
	}

	mp = xsk_mp_create(pool, dma_dev);
	if (IS_ERR(mp)) {
		xp_dma_unmap(pool, XSK_MP_DMA_ATTR);
		return PTR_ERR(mp);
	}

	/* Zero-copy TX if the driver takes every packet the socket may send;
	 * longer chains complete as invalid descriptors. TX metadata needs
	 * the driver's metadata ops, and a software checksum the copy mode.
	 * A descriptor longer than the device takes is invalid.
	 */
	mp->tx = dev->xsk_mp_tx &&
		   (!(flags & XDP_USE_SG) || dev->xsk_mp_tx > 1) &&
		   (!pool->tx_metadata_len || dev->xsk_tx_metadata_ops) &&
		   !pool->tx_sw_csum;
	pool->xdp_zc_max_segs = flags & XDP_USE_SG && mp->tx ?
				dev->xsk_mp_tx : 1;
	if (mp->tx && dev->xsk_mp_tx_len)
		pool->tx_max_len = dev->xsk_mp_tx_len;

	/* Chunks larger than a page back device pages of their size */
	if (pool->chunk_size > PAGE_SIZE)
		p.rx_page_size = pool->chunk_size;

	/* Until the first refill of the NAPI: the queue may need FILL to
	 * start. Set before the NAPI runs, which owns the flags after that.
	 */
	xsk_set_rx_need_wakeup(pool);

	/* The core keeps provider buffers to the socket once the queue runs */
	static_branch_inc(&xsk_mp_key);
	mp->rxq = __netif_get_rx_queue(dev, queue_id);
	pool->mp = mp;
	p.mp_priv = mp;
	/* The chunks back whole packets, which go only to this socket */
	p.xsk = 1;
	err = netif_mp_open_rxq(dev, queue_id, &p, NULL);
	if (err) {
		xsk_mp_detach(pool);
		return err;
	}

	return 0;
}

/* The first socket with an RX ring receives; others sharing the pool,
 * such as TX-only sockets, do not.
 *
 * Context: RTNL and the instance lock of the device
 */
void xsk_mp_add_sock(struct xsk_mp *mp, struct xdp_sock *xs)
{
	if (xs->rx && !mp->rx_taken) {
		mp->rx_taken = 1;
		mp->rx = xs->rx;
		/* The NAPI acquires the socket once it is set up */
		smp_store_release(&mp->xs, xs);
	}
}

/* bpf_xdp_redirect_xsk() on an AF_XDP provider buffer: the verdict in
 * @flags while no socket receives from the provider, as before
 * xsk_mp_add_sock(), with TX-only sockets, or after the receiving socket
 * went
 */
int xsk_mp_kfunc_redirect(struct xdp_buff *xdp, u64 flags)
{
	struct xsk_mp_area *xa = xdp->rxq->xsk_area;

	if (unlikely(!xa ||
		     !READ_ONCE(container_of(xa, struct xsk_mp, xa)->xs)))
		return flags & XDP_TX;

	/* The buffer says where it goes, so that the redirect needs no
	 * redirect info, and it wins over what a helper call of the program
	 * set there, before or after
	 */
	xdp_buff_flags_set(xdp, XDP_FLAGS_REDIRECT_XSK, 0);
	return XDP_REDIRECT;
}

/* Whether a socket received on the queue.
 * Context: RTNL and the instance lock of the device
 */
bool xsk_mp_rx_taken(struct xsk_mp *mp)
{
	return mp->rx_taken;
}

/* The provider stays until the pool goes, see xp_release_deferred(), so
 * that the queue restarts from a freezable workqueue. A receiving socket
 * that goes before leaves the queue to drop what it redirects, and
 * xsk_unbind_dev() waits for the NAPI before its RX ring goes.
 *
 * Context: RTNL and the instance lock of the device
 */
void xsk_mp_del_sock(struct xsk_mp *mp, struct xdp_sock *xs)
{
	if (mp->xs != xs)
		return;
	WRITE_ONCE(mp->xs, NULL);
	/* Waits for the NAPI polls and the hand-offs that may still write to
	 * the RX ring of the socket. Later hand-offs give chunks back without
	 * a descriptor, so the kernel owes the socket nothing.
	 */
	synchronize_net();
	mp->owed = 0;
}

/* Context: RTNL and the instance lock of the device */
bool xsk_mp_tx_zc(struct xsk_mp *mp)
{
	return mp->tx;
}

/* No TX descriptor that a driver took is in flight */
static bool xsk_mp_tx_idle(struct xsk_buff_pool *pool)
{
	/* Pairs with xsk_tx_completed() */
	return smp_load_acquire(&pool->tx_zc_completed) ==
	       READ_ONCE(pool->cq->cached_prod);
}

/* Every TX descriptor that a driver took completes through
 * xsk_tx_completed(), also when the driver frees its ring. Keep the UMEM
 * mapped until then; the queue NAPI reaps completions of a ring that
 * survived the restart.
 */
static bool xsk_mp_tx_drain(struct xsk_mp *mp)
{
	int i;

	for (i = 0; i < XSK_MP_TX_WAIT; i++) {
		if (xsk_mp_tx_idle(mp->pool))
			return true;
		xsk_mp_wakeup(mp);
		fsleep(USEC_PER_MSEC);
	}

	return false;
}

/* Context: RTNL and the instance lock of the device */
void xsk_mp_unbind(struct xsk_buff_pool *pool)
{
	struct pp_memory_provider_params p = {
		.mp_ops = &xsk_mp_ops,
		.mp_priv = pool->mp,
	};
	struct xsk_mp *mp = pool->mp;
	bool tx = mp->tx;

	/* No NAPI takes TX descriptors after the grace period */
	WRITE_ONCE(mp->tx, false);
	/* Unregister may have uninstalled the provider already. A queue that
	 * cannot restart without it may still use the UMEM: stop the device.
	 */
	if (READ_ONCE(mp->rxq) &&
	    netif_mp_close_rxq(pool->netdev, pool->queue_id, &p))
		netif_close(pool->netdev);
	if (tx) {
		synchronize_net();
		if (!xsk_mp_tx_drain(mp)) {
			/* The device may still read the UMEM: leak the pool,
			 * which holds the UMEM and the CQ, and the mapping,
			 * which xsk_mp_stop() undoes only with fq set
			 */
			netdev_warn(pool->netdev,
				    "AF_XDP TX stuck on queue %u, leaking UMEM\n",
				    pool->queue_id);
			pool->quarantined = 1;
			/* No queue refills from the provider any longer */
			WRITE_ONCE(mp->fq, NULL);
		}
	}
	xsk_mp_detach(pool);
}

/* The CPU that the IRQ of @napi goes to, or -1 to schedule it here. A NAPI
 * that keeps polling stays on the CPU that scheduled it, so one scheduled
 * by a wakeup on the CPU of the application would share that CPU with it
 * for as long as packets come. A threaded NAPI runs where its thread runs.
 */
static int xsk_mp_napi_cpu(struct napi_struct *napi)
{
	const struct cpumask *mask;
	struct irq_data *d;
	int irq, cpu;

	irq = READ_ONCE(napi->irq);
	if (irq <= 0 || test_bit(NAPI_STATE_THREADED, &napi->state))
		return -1;
	d = irq_get_irq_data(irq);
	if (!d)
		return -1;
	mask = irq_data_get_effective_affinity_mask(d);
	if (cpumask_test_cpu(smp_processor_id(), mask))
		return -1;
	cpu = cpumask_first_and(mask, cpu_online_mask);
	return cpu < nr_cpu_ids ? cpu : -1;
}

/* Schedules the queue NAPI, which refills from FILL. If the NAPI runs,
 * NAPI_STATE_MISSED makes it poll again. Returned chunks need no wakeup, as
 * their owner posts them as it lets go of them.
 *
 * Return: 0, or -ENETDOWN without a NAPI.
 */
int xsk_mp_wakeup(struct xsk_mp *mp)
{
	struct netdev_rx_queue *rxq;
	struct napi_struct *napi;
	int cpu;

	/* See &netdev_rx_queue.napi */
	rcu_read_lock();
	rxq = READ_ONCE(mp->rxq);
	napi = rxq ? READ_ONCE(rxq->napi) : NULL;
	if (!napi) {
		rcu_read_unlock();
		return -ENETDOWN;
	}

	local_bh_disable();
	if (napi_schedule_prep(napi)) {
		/* NAPI_STATE_SCHED, which this wakeup owns, keeps the NAPI
		 * from going away until it ran, see napi_disable(), and the
		 * work from being pending: its wakeup owned SCHED too. Its
		 * CPU must stay online until it is queued, also on RT.
		 */
		preempt_disable();
		cpu = xsk_mp_napi_cpu(napi);
		if (cpu < 0) {
			__napi_schedule(napi);
		} else {
			WRITE_ONCE(mp->kick_napi, napi);
			irq_work_queue_on(&mp->kick_work, cpu);
		}
		preempt_enable();
	}
	local_bh_enable();
	rcu_read_unlock();
	return 0;
}

/**
 * xsk_mp_tx_pool - pool to transmit from in the NAPI of a queue
 * @pp: RX page pool of the queue
 *
 * The NAPI of a queue with explicit return takes TX descriptors of the
 * pool with xsk_mp_tx_peek(), puts them on a TX
 * ring of that NAPI at xsk_buff_raw_get_dma(), and gives each back with
 * xsk_tx_completed() once the device is done with it, or when it frees the
 * ring. Completions run before TX descriptors are taken in a poll.
 *
 * Context: the NAPI of the queue, or queue setup
 * Return: the pool, or NULL if @pp is not backed by a provider that transmits
 * in zero copy.
 */
struct xsk_buff_pool *xsk_mp_tx_pool(const struct page_pool *pp)
{
	struct xsk_mp *mp = pp->mp_priv;

	if (pp->mp_ops != &xsk_mp_ops || !READ_ONCE(mp->tx))
		return NULL;
	return mp->pool;
}
EXPORT_SYMBOL_GPL(xsk_mp_tx_pool);

/**
 * xsk_mp_tx_peek - take TX descriptors for the NAPI of a provider's queue
 * @pool: pool from xsk_mp_tx_pool()
 * @max: most descriptors to take, as free slots of the TX ring; a NAPI may
 *	 peek more than once per poll
 *
 * As xsk_tx_peek_release_desc_batch(). Userspace kicks TX only while no
 * TX descriptor is in flight: completions run the NAPI otherwise.
 *
 * Context: the NAPI of the queue
 * Return: number of descriptors in &xsk_buff_pool.tx_descs
 */
u32 xsk_mp_tx_peek(struct xsk_buff_pool *pool, u32 max)
{
	u32 n;

	if (xsk_mp_tx_idle(pool) && !READ_ONCE(pool->cached_tx_need_wakeup)) {
		xsk_set_tx_need_wakeup(pool);
		/* Userspace that queued descriptors before it saw the flag
		 * gave no wakeup, and nothing in flight runs the NAPI again,
		 * so the peek below must see them. Pairs with a full barrier
		 * in userspace between the TX producer and the read of the
		 * flag.
		 */
		smp_mb();
	}
	n = xsk_tx_peek_release_desc_batch(pool, max);
	if (n)
		xsk_clear_tx_need_wakeup(pool);
	return n;
}
EXPORT_SYMBOL_GPL(xsk_mp_tx_peek);

/* The net_iov of @netmem if it is one of ours; tells by its address */
static struct net_iov *xsk_mp_niov(struct xsk_mp *mp, netmem_ref netmem)
{
	struct net_iov *niov;

	if (!netmem_is_net_iov(netmem))
		return NULL;
	niov = netmem_to_net_iov(netmem);
	if ((unsigned long)(niov - mp->xa.area.niovs) >= mp->xa.area.num_niovs)
		return NULL;
	return niov;
}

/* Puts @xs on the flush list of this NAPI poll, see xsk_mp_flush() */
static void xsk_mp_flush_add(struct xsk_mp *mp, struct xdp_sock *xs)
{
	/* Tracked in the provider, which is hot, rather than in the socket */
	if (!mp->flush) {
		mp->flush = 1;
		list_add(&xs->flush_node, bpf_net_ctx_get_xskmap_flush_list());
	}
}

/* Drops the references of the empty heads of one chunk together */
static void xsk_mp_head_end(struct xsk_mp *mp)
{
	struct net_iov *niov = mp->head;
	netmem_ref netmem;

	if (!niov)
		return;
	mp->head = NULL;
	netmem = net_iov_to_netmem(niov);
	if (!page_pool_unref_netmem(netmem, mp->head_nr))
		page_pool_put_unrefed_netmem(netmem_get_pp(netmem), netmem, -1,
					     true);
}

/* An empty head without metadata holds nothing the socket wants and stays
 * in the kernel. A driver that carves such heads out of a chunk, as mlx5
 * does for a nonlinear RQ, does so in order, so the heads of a run of
 * packets share a chunk. Drop their references at once, at the next chunk
 * or at the end of the NAPI poll. The chunk goes back to userspace
 * only if a head of it reached the socket, see xsk_mp_drop_pend(), and to
 * its page pool otherwise.
 */
static void xsk_mp_put_head(struct xsk_mp *mp, struct net_iov *niov)
{
	if (niov != mp->head) {
		xsk_mp_head_end(mp);
		mp->head = niov;
		mp->head_nr = 0;
	}
	mp->head_nr++;
}

/* Puts the buffers of a packet on the RX ring, one descriptor each, with
 * the metadata of the program in front of the first. Returns 0 if the socket
 * took them. Out of line: most packets take the path at the top of
 * xsk_mp_redirect().
 */
static noinline int xsk_mp_rcv(struct xsk_mp *mp, struct xdp_sock *xs,
			       struct xdp_buff *xdp)
{
	u32 i, n, k, len, hlen, nr_frags = 0, headroom;
	unsigned int shift = mp->xa.shift;
	struct skb_shared_info *sinfo;
	struct net_iov *niov, *hniov;
	const skb_frag_t *frag;
	u64 addr, off, size;
	u32 metalen = 0;
	bool head_desc;

	size = BIT_ULL(shift);
	sinfo = xdp_get_shared_info_from_buff(xdp);
	if (xdp_buff_has_frags(xdp))
		nr_frags = sinfo->nr_frags;

	/* The head sits in the UMEM mapping. It is empty when the device
	 * puts every byte in fragments.
	 */
	off = (u8 *)xdp->data - (u8 *)mp->xa.vaddr;
	if (off >= mp->xa.vsize)
		goto drop;
	hniov = &mp->xa.area.niovs[off >> shift];
	hlen = xdp->data_end - xdp->data;
	if ((off & (size - 1)) + hlen > size)
		goto drop;
	headroom = min_t(u64, off & (size - 1),
			 xdp->data - xdp->data_hard_start);

	if (!hlen && !nr_frags)
		goto drop;

	/* The program put metadata in front of the head, which must be the
	 * first buffer, within its chunk
	 */
	if (!xdp_data_meta_unsupported(xdp))
		metalen = xdp->data - xdp->data_meta;
	if (metalen > headroom)
		goto drop;

	/* An empty head reaches the socket only with metadata in front of
	 * it, as a descriptor of length zero that XDP_PKT_CONTD chains to
	 * the data. Without metadata it holds nothing the socket wants.
	 */
	head_desc = hlen || metalen;
	n = nr_frags + head_desc;
	if (n > 1 && !xs->sg)
		goto drop;

	for (i = 0; i < nr_frags; i++)
		if (!xsk_mp_niov(mp, skb_frag_netmem(&sinfo->frags[i])))
			goto drop;

	/* Room for the packet, and for a return of every chunk that the
	 * kernel owes after it, so returns never wait: those it owes, the
	 * pending one if a run is pending, and one per buffer, as each may
	 * start a run whose chunk the device keeps
	 */
	k = 2 * n + !!mp->pend + mp->owed;
	if (xskq_prod_nb_free(xs->rx, k) < k) {
		xs->rx_queue_full++;
		return -ENOBUFS;
	}

	/* Puts nothing, so no return lands between the descriptors */
	for (i = 0; i < n; i++) {
		if (head_desc && !i) {
			niov = hniov;
			addr = off;
			len = hlen;
		} else {
			frag = &sinfo->frags[i - head_desc];
			niov = netmem_to_net_iov(skb_frag_netmem(frag));
			addr = ((u64)(niov - mp->xa.area.niovs) << shift) +
			       skb_frag_off(frag);
			len = skb_frag_size(frag);
		}
		xsk_mp_take_buf(mp, xs, niov);
		__xskq_prod_reserve_desc(xs->rx, addr, len,
					 i + 1 < n ? XDP_PKT_CONTD : 0);
	}
	mp->room -= n;

	if (!head_desc)
		xsk_mp_put_head(mp, hniov);
	xsk_mp_flush_add(mp, xs);
	return 0;

drop:
	xs->rx_dropped++;
	return -EINVAL;
}

/**
 * xsk_mp_flush - give back chunks at the end of a NAPI poll
 * @mp: provider of @xs
 * @xs: socket that received in this poll
 *
 * @xs comes from the flush list, as the provider may have dropped it as
 * its receiving socket during the poll, see xsk_mp_del_sock(). Its RX
 * ring stays until the poll ends.
 *
 * Context: the queue NAPI, from xdp_do_flush(), before the RX ring is
 * submitted.
 */
void xsk_mp_flush(struct xsk_mp *mp, struct xdp_sock *xs)
{
	/* A chunk that this hands back shows with this flush */
	xsk_mp_head_end(mp);
	/* __xsk_map_flush() takes the socket off the flush list */
	mp->flush = 0;
	xsk_mp_drop_pend(mp, xs);
	xsk_mp_flush_returned(mp);
	mp->room = 0;
}

/* Sets &xsk_mp.room as xsk_mp_rcv() keeps room for a packet of one buffer:
 * its descriptor, the returns the kernel owes, one for the pending chunk and
 * one for the chunk of the packet. Reads the consumer only if the cached one
 * leaves no room. Each descriptor and each new return that the kernel owes
 * then takes one, while a return that it owed takes none.
 */
static noinline bool xsk_mp_room(struct xsk_mp *mp, struct xdp_sock *xs)
{
	struct xsk_queue *q = xs->rx;
	int room;

	room = (int)(q->nentries - (q->cached_prod - q->cached_cons)) -
	       (int)mp->owed - 2;
	if (room < 1) {
		q->cached_cons = READ_ONCE(q->ring->consumer);
		room = (int)(q->nentries - (q->cached_prod - q->cached_cons)) -
		       (int)mp->owed - 2;
	}
	mp->room = room;
	return room > 0;
}

/* A packet of one buffer that starts a run of its chunk, the first of a
 * NAPI poll, or one that finds the room counted out. Out of line, so that
 * xsk_mp_redirect() calls nothing.
 */
static noinline int xsk_mp_rcv_one(struct xsk_mp *mp, struct xdp_sock *xs,
				   struct xdp_buff *xdp, struct net_iov *niov,
				   u64 addr, u32 len)
{
	/* Once per poll, and again when it runs out */
	if (mp->room < 1 && !xsk_mp_room(mp, xs))
		return xsk_mp_rcv(mp, xs, xdp);

	xsk_mp_take_buf(mp, xs, niov);
	__xskq_prod_reserve_desc(xs->rx, addr, len, 0);
	mp->room--;
	xsk_mp_flush_add(mp, xs);
	return 0;
}

/* A packet with an empty head in the UMEM, no metadata and its data in
 * @frag, the only fragment, as mlx5 builds for a nonlinear RQ, is one
 * buffer to the socket. It takes the path of a packet of one buffer, see
 * xsk_mp_rcv_one(), and its head stays in the kernel. Out of line, as
 * xsk_mp_rcv_one().
 */
static noinline int xsk_mp_rcv_frag(struct xsk_mp *mp, struct xdp_sock *xs,
				    struct xdp_buff *xdp,
				    const skb_frag_t *frag)
{
	unsigned int shift = mp->xa.shift;
	struct net_iov *niov;
	u64 off, addr;

	off = (u8 *)xdp->data - (u8 *)mp->xa.vaddr;
	if (unlikely(off >= mp->xa.vsize))
		return xsk_mp_rcv(mp, xs, xdp);
	niov = xsk_mp_niov(mp, skb_frag_netmem(frag));
	if (unlikely(!niov) || (mp->room < 1 && !xsk_mp_room(mp, xs)))
		return xsk_mp_rcv(mp, xs, xdp);

	addr = ((u64)(niov - mp->xa.area.niovs) << shift) + skb_frag_off(frag);
	xsk_mp_take_buf(mp, xs, niov);
	__xskq_prod_reserve_desc(xs->rx, addr, skb_frag_size(frag), 0);
	mp->room--;
	xsk_mp_flush_add(mp, xs);
	xsk_mp_put_head(mp, &mp->xa.area.niovs[off >> shift]);
	return 0;
}

/**
 * xsk_mp_redirect - deliver an AF_XDP provider buffer to a socket of its queue
 * @xdp: AF_XDP provider buffer, see xdp_buff_is_xsk_umem()
 *
 * The buffer goes to the receiving socket of the queue: after
 * bpf_xdp_redirect_xsk(), without looking at the redirect info, or if an
 * XSKMAP entry points to the socket. Other maps and devices cannot take
 * AF_XDP provider buffers. The redirect of a buffer that the kfunc did
 * not mark consumes the redirect info.
 *
 * Most packets are one buffer in the chunk of the packet before them, with
 * room on the RX ring counted for them in this NAPI poll. Their path calls
 * nothing, so it saves no registers, and touches only the provider, the RX
 * ring and the buffer, and the redirect info for an XSKMAP. Everything else
 * goes out of line.
 *
 * Context: the queue NAPI, from xdp_do_redirect().
 * Return: 0 if the socket took the buffer.
 */
int xsk_mp_redirect(struct xdp_buff *xdp)
{
	struct xsk_mp_area *xa = xdp->rxq->xsk_area;
	struct net_iov *niov;
	struct xdp_sock *xs;
	unsigned int shift;
	struct xsk_mp *mp;
	u64 addr, last;
	u32 len;

	/* Set for every queue with an AF_XDP memory provider, see
	 * PP_FLAG_ALLOW_XSK_NETMEM
	 */
	if (unlikely(!xa))
		return -EINVAL;
	mp = container_of(xa, struct xsk_mp, xa);

	/* Pairs with xsk_mp_add_sock() */
	xs = smp_load_acquire(&mp->xs);
	if (!(xdp->flags & XDP_FLAGS_REDIRECT_XSK)) {
		struct bpf_redirect_info *ri = bpf_net_ctx_get_ri();
		enum bpf_map_type map_type = ri->map_type;
		void *fwd = ri->tgt_value;

		ri->map_id = 0;
		ri->map_type = BPF_MAP_TYPE_UNSPEC;
		if (unlikely(map_type != BPF_MAP_TYPE_XSKMAP))
			return -EOPNOTSUPP;
		/* An XSKMAP entry is never NULL */
		if (unlikely(xs != fwd))
			return -EINVAL;
	} else if (unlikely(!xs)) {
		return -EINVAL;
	}

	if (unlikely(xdp_buff_has_frags(xdp))) {
		struct skb_shared_info *sinfo;

		sinfo = xdp_get_shared_info_from_buff(xdp);
		if (sinfo->nr_frags == 1 && xdp->data == xdp->data_end &&
		    xdp->data_meta >= xdp->data)
			return xsk_mp_rcv_frag(mp, xs, xdp, &sinfo->frags[0]);
		return xsk_mp_rcv(mp, xs, xdp);
	}

	/* One chunk holds the buffer: its first and last byte share an
	 * index. The last byte of an empty buffer wraps to 4 GiB on, past
	 * the largest chunk.
	 */
	shift = mp->xa.shift;
	addr = (u8 *)xdp->data - (u8 *)mp->xa.vaddr;
	len = xdp->data_end - xdp->data;
	last = addr + (u32)(len - 1);
	if (unlikely(addr >= mp->xa.vsize || (addr ^ last) >> shift))
		return xsk_mp_rcv(mp, xs, xdp);

	/* Metadata of the program sits in front of the data, in the same
	 * chunk, so a buffer that carries it needs nothing else
	 */
	if (unlikely(xdp->data_meta < xdp->data &&
		     (u8 *)xdp->data - (u8 *)xdp->data_meta >
		     (addr & (BIT_ULL(shift) - 1))))
		return xsk_mp_rcv(mp, xs, xdp);

	niov = &mp->xa.area.niovs[addr >> shift];
	if (unlikely(niov != mp->pend || mp->room < 1))
		return xsk_mp_rcv_one(mp, xs, xdp, niov, addr, len);

	/* The run goes on. Counted room means that the socket is on the
	 * flush list of this poll.
	 */
	mp->pend_nr++;
	mp->room--;
	__xskq_prod_reserve_desc(mp->rx, addr, len, 0);
	return 0;
}
