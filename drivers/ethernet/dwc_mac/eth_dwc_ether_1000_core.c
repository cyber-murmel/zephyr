/*
 * Driver for Synopsys DesignWare MAC (10/100/1000 Universal version)
 *
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(dwmac_core, CONFIG_ETHERNET_LOG_LEVEL);

#include <sys/types.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/cache.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/phy.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/dma_ring.h>
#include <zephyr/sys/device_mmio.h>
#include <ethernet/eth_stats.h>

#include <zephyr/drivers/ethernet/eth_dwmac_fast.h>
#include "eth_dwmac_priv.h"
#include "../eth.h"

#define RX_FRAG_SIZE  CONFIG_NET_BUF_DATA_SIZE
/* interrupts between two reads of the missed frame counter (a power of two): it wraps at 65536 */
#define RX_STATS_POLL 256U
#define TX_AVAIL_WAIT K_MSEC(1)

#define TDES0_OWN BIT(31)
#define TDES0_IC  BIT(30)
#define TDES0_LS  BIT(29)
#define TDES0_FS  BIT(28)
#define TDES0_TER BIT(21)
#define TDES0_TCH BIT(20)
#define TDES0_TTSE BIT(25)
#define TDES0_TTSS BIT(17)
#define TDES0_ES  BIT(15)
#define TDES0_CIC GENMASK(23, 22)

#define TDES1_TBS1 GENMASK(12, 0)
#define TDES1_TBS2 GENMASK(28, 16)

#define RDES0_OWN BIT(31)
#define RDES0_FL  GENMASK(29, 16)
#define RDES0_ES  BIT(15)
#define RDES0_TSV BIT(7)
#define RDES0_FS  BIT(9)
#define RDES0_LS  BIT(8)

#define RDES1_RBS1 GENMASK(12, 0)
#define RDES1_RER  BIT(15)
#define RDES1_RCH  BIT(14)

#define RX_LEN_FROM_RDES0(rdes0) (FIELD_GET(RDES0_FL, (rdes0)))

#define TXDESC_PHYS_L(idx) phys_lo32(&p->tx_descs[idx])
#define RXDESC_PHYS_L(idx) phys_lo32(&p->rx_descs[idx])

static void dwmac_rx_refill(const struct device *dev);

static uint32_t phys_lo32(void *addr)
{
	return (uint32_t)(uintptr_t)addr;
}

static enum ethernet_hw_caps dwmac_caps(const struct device *dev __maybe_unused,
					struct net_if *iface __unused)
{
	return ETHERNET_LINK_10BASE | ETHERNET_LINK_100BASE
#ifdef CONFIG_ETH_DWC_ETHER_1000_CORE_REPORT_1000M
	       | ((((struct dwmac_priv *)dev->data)->feature0 & DWMAC_HWFR_1000) != 0U
			  ? ETHERNET_LINK_1000BASE
			  : 0)
#endif
#ifdef CONFIG_NET_PROMISCUOUS_MODE
	       | ETHERNET_PROMISC_MODE
#endif
#ifdef CONFIG_NET_VLAN
	       | ETHERNET_HW_VLAN
#endif
#ifdef CONFIG_ETH_DWC_ETHER_RX_HW_CHECKSUM_EN
	       | ETHERNET_HW_RX_CHKSUM_OFFLOAD
#endif
#ifdef CONFIG_ETH_DWC_ETHER_TX_HW_CHECKSUM_EN
	       | ETHERNET_HW_TX_CHKSUM_OFFLOAD
#endif
#ifdef CONFIG_ETH_DWC_ETHER_MULTICAST_FILTER
	       | ETHERNET_HW_FILTERING
#endif
		;
}

static __maybe_unused unsigned int net_pkt_get_nbfrags(struct net_pkt *pkt)
{
	unsigned int nbfrags = 0U;

	NET_PKT_FRAG_FOR_EACH(pkt, frag) {
		nbfrags++;
	}

	return nbfrags;
}

#define TDES0_FLAGS_CSUM (IS_ENABLED(CONFIG_ETH_DWC_ETHER_TX_HW_CHECKSUM_EN) ? TDES0_CIC : 0U)

#if defined(CONFIG_ETH_DWMAC_TX_RAMFUNC)
#include <esp_attr.h>
#define DWMAC_TX_FUNC IRAM_ATTR
#else
#define DWMAC_TX_FUNC
#endif

/* The receive path with the hook runs from the same place as the transmit and the interrupt. */
#if defined(CONFIG_ETH_DWMAC_RX_FAST)
#define DWMAC_RX_FUNC DWMAC_TX_FUNC
#else
#define DWMAC_RX_FUNC
#endif

/*
 * Interrupt on completion for a frame queued by dwmac_send_frames() (called with the lock held):
 * every frame, or one in CONFIG_ETH_DWMAC_TX_IRQ_EVERY. Frames in between are reaped by the next interrupt or by
 * the 1 ms reap timer; a send does not reap, so the ring must be larger than the interval.
 */
BUILD_ASSERT(CONFIG_ETH_DWMAC_TX_IRQ_EVERY < CONFIG_DWMAC_NB_TX_DESCS,
	     "the transmit interrupt interval must be below the number of transmit descriptors");
static inline uint32_t dwmac_tx_ic(struct dwmac_priv *p)
{
#if CONFIG_ETH_DWMAC_TX_IRQ_EVERY > 1
	if (++p->tx_irq_count < CONFIG_ETH_DWMAC_TX_IRQ_EVERY) {
		return 0U;
	}
	p->tx_irq_count = 0U;
#else
	ARG_UNUSED(p);
#endif
	return TDES0_IC;
}

static DWMAC_TX_FUNC int dwmac_send(const struct device *dev, struct net_pkt *pkt)
{
	struct dwmac_priv *p = dev->data;
	unsigned int d_idx, first_d_idx;
	struct dwmac_dma_desc *d;
	uint32_t des0_flags, flags_default;

	LOG_DBG("pkt len/frags=%zu/%u", net_pkt_get_len(pkt), net_pkt_get_nbfrags(pkt));

	NET_PKT_FRAG_FOR_EACH(pkt, frag) {
		if (k_sem_take(&p->free_tx_descs, TX_AVAIL_WAIT) != 0) {
			LOG_DBG("no more free tx descriptors");
			NET_PKT_FRAG_FOR_EACH(pkt, frag1) {
				if (frag1 == frag) {
					break;
				}
				k_sem_give(&p->free_tx_descs);
				/* we can put 2 fragments in one descriptor */
				if (frag1->frags != NULL) {
					frag1 = frag1->frags;
				}
			}
			return -ENOMEM;
		}
		/* we can put 2 fragments in one descriptor */
		if (frag->frags != NULL) {
			frag = frag->frags;
		}
	}

	/*
	 * The head index is claimed and the descriptors are filled under the lock: this runs
	 * beside dwmac_send_frames() and the reaping.
	 */
	K_SPINLOCK(&p->spinlock) {
		/*
		 * Frames of the stack always interrupt: the stack may wait for its buffer to come
		 * back, which would otherwise take up to the reap timer.
		 */
		flags_default = TDES0_FLAGS_CSUM | TDES0_IC;
		first_d_idx = p->tx_desc_head;
		d_idx = first_d_idx;
		des0_flags = flags_default;

		NET_PKT_FRAG_FOR_EACH(pkt, frag) {
			LOG_DBG("tx frag %p len=%zu", frag, frag->len);

			sys_cache_data_flush_range(frag->data, frag->len);

			d = &p->tx_descs[d_idx];
			d->des0 = des0_flags;
#if defined(CONFIG_ETH_DWMAC_TX_FAST)
			p->tx_cb[d_idx].done = NULL;
			p->tx_cb[d_idx].raw = false;
#endif

			if (d_idx == NB_TX_DESCS - 1) {
				d->des0 |= TDES0_TER;
			}

			d->des1 = FIELD_PREP(TDES1_TBS1, frag->len);
			d->des2 = phys_lo32(frag->data);

			if (frag->frags != NULL) {
				frag = frag->frags;
				d->des1 |= FIELD_PREP(TDES1_TBS2, frag->len);
				d->des3 = phys_lo32(frag->data);
				sys_cache_data_flush_range(frag->data, frag->len);
			}

			des0_flags = TDES0_OWN | flags_default;
			d_idx = dma_ring_next(d_idx, NB_TX_DESCS);

			if (frag->frags == NULL) {
				d->des0 |= TDES0_LS;
			}
		}

		des0_flags = TDES0_OWN | TDES0_FS;

		if (IS_ENABLED(CONFIG_PTP_CLOCK_DWC_MAC) &&
			net_pkt_is_tx_timestamping(pkt)) {
			des0_flags |= TDES0_TTSE;
		}

		net_pkt_ref(pkt);
		k_fifo_put(&p->tx_queue, pkt);

		p->tx_desc_head = d_idx;

		d = &p->tx_descs[first_d_idx];
		dma_ring_give(&d->des0, d->des0 | des0_flags);
		DWMAC_REG_WRITE(DWMAC_DMATPDR, 0);
	}

	return 0;
}

#if defined(CONFIG_ETH_DWMAC_TX_FAST)
/* Write the frame's buffers back from the data cache for the MAC's DMA: b2 not if b2_flushed. */
static ALWAYS_INLINE void dwmac_tx_frame_writeback(const struct dwmac_tx_frame *frame)
{
	sys_cache_data_flush_range((void *)frame->b1, frame->l1);
	if (frame->l2 != 0U && !frame->b2_flushed) {
		sys_cache_data_flush_range((void *)frame->b2, frame->l2);
	}
}

/*
 * Frames made by the caller in one or two DMA buffers, one descriptor each, no net_pkt. A frame
 * the ring has no descriptor for ends the batch. One poll demand for the whole batch.
 */
DWMAC_TX_FUNC int dwmac_send_frames(const struct device *dev, const struct dwmac_tx_frame *f,
				    unsigned int n)
{
	struct dwmac_priv *p = dev->data;
	unsigned int got = 0U, first_d_idx = 0U, d_idx;

	while (got < n && k_sem_take(&p->free_tx_descs, K_NO_WAIT) == 0) {
		got++;
	}
	if (got == 0U) {
		return 0;
	}
	K_SPINLOCK(&p->spinlock) {
		first_d_idx = p->tx_desc_head;
		d_idx = first_d_idx;
		for (unsigned int k = 0; k < got; k++) {
			struct dwmac_dma_desc *d = &p->tx_descs[d_idx];

			dwmac_tx_frame_writeback(&f[k]);
			d->des0 = TDES0_FLAGS_CSUM | dwmac_tx_ic(p) | TDES0_FS | TDES0_LS |
				  (d_idx == NB_TX_DESCS - 1 ? TDES0_TER : 0U);
			if (f[k].stamp != NULL) {
				d->des0 |= TDES0_TTSE | TDES0_IC;
			}
			p->tx_cb[d_idx].stamp = f[k].stamp;
			d->des1 = FIELD_PREP(TDES1_TBS1, f[k].l1);
			d->des2 = phys_lo32((void *)f[k].b1);
			if (f[k].l2 != 0U) {
				d->des1 |= FIELD_PREP(TDES1_TBS2, f[k].l2);
				d->des3 = phys_lo32((void *)f[k].b2);
			}
			p->tx_cb[d_idx].done = f[k].done;
			p->tx_cb[d_idx].arg = f[k].arg;
			p->tx_cb[d_idx].raw = true;
			d_idx = dma_ring_next(d_idx, NB_TX_DESCS);
		}
		p->tx_desc_head = d_idx;
		barrier_dmem_fence_full();
		d_idx = first_d_idx;
		for (unsigned int k = 0; k < got; k++) {
			p->tx_descs[d_idx].des0 |= TDES0_OWN;
			d_idx = dma_ring_next(d_idx, NB_TX_DESCS);
		}
		barrier_dmem_fence_full();
		DWMAC_REG_WRITE(DWMAC_DMATPDR, 0);
	}
	return (int)got;
}

unsigned int dwmac_tx_free(const struct device *dev)
{
	struct dwmac_priv *p = dev->data;

	return k_sem_count_get(&p->free_tx_descs);
}

/* Frames are queued and none has completed for a while: start the DMA if it stopped. */
void dwmac_tx_poll(const struct device *dev)
{
	struct dwmac_priv *p = dev->data;

	K_SPINLOCK(&p->spinlock) {
		if (p->tx_desc_tail != p->tx_desc_head) {
			DWMAC_REG_WRITE(DWMAC_DMATPDR, 0);
		}
	}
}

uint32_t dwmac_tx_underflows(const struct device *dev)
{
	return DWMAC_REG_READ(DWMAC_MMC_TX_UNDERFLOW_ERROR_PACKETS);
}
#endif /* CONFIG_ETH_DWMAC_TX_FAST */

static DWMAC_TX_FUNC void dwmac_tx_release(const struct device *dev)
{
	struct dwmac_priv *p = dev->data;
	unsigned int d_idx, freed = 0U;
	struct dwmac_dma_desc *d;
	k_spinlock_key_t key;
	uint32_t des0;

	key = k_spin_lock(&p->spinlock);
	for (d_idx = p->tx_desc_tail; d_idx != p->tx_desc_head;
	     d_idx = dma_ring_next(d_idx, NB_TX_DESCS)) {
		d = &p->tx_descs[d_idx];
		des0 = d->des0;

		if ((des0 & TDES0_OWN) != 0U) {
			break;
		}

		if ((des0 & TDES0_LS) != 0U) {
			struct net_pkt *pkt;

#if defined(CONFIG_ETH_DWMAC_TX_FAST)
			if (p->tx_cb[d_idx].raw) {
				/* a frame of dwmac_send_frames(): never the stack's net_pkt,
				 * whether or not it asked to be told
				 */
				void (*done)(void *) = p->tx_cb[d_idx].done;

				p->tx_cb[d_idx].done = NULL;
				p->tx_cb[d_idx].raw = false;
				if (p->tx_cb[d_idx].stamp != NULL) {
					struct dwmac_tx_stamp *st = p->tx_cb[d_idx].stamp;

					p->tx_cb[d_idx].stamp = NULL;
#if defined(CONFIG_PTP_CLOCK_DWC_MAC)
					st->valid = (des0 & TDES0_TTSS) != 0U;
#if defined(CONFIG_ETH_DWC_ETHER_1000_CORE_EDFE)
					st->sec = d->des7;
					st->subsec = d->des6;
#else
					st->sec = d->des3;
					st->subsec = d->des2;
#endif
#else
					st->valid = false;
#endif
				}
				if (done != NULL) {
					done(p->tx_cb[d_idx].arg);
				}
				if ((des0 & TDES0_ES) != 0U) {
					eth_stats_update_errors_tx(p->iface);
				}
				goto next;
			}
#endif
			pkt = k_fifo_get(&p->tx_queue, K_NO_WAIT);

			if (pkt != NULL) {
				LOG_DBG("pkt len/frags=%zu/%u", net_pkt_get_len(pkt),
					net_pkt_get_nbfrags(pkt));

#if defined(CONFIG_PTP_CLOCK_DWC_MAC)
				if ((des0 & TDES0_TTSS) != 0U) {
#if defined(CONFIG_ETH_DWC_ETHER_1000_CORE_EDFE)
					pkt->timestamp.second = d->des7;
					pkt->timestamp.nanosecond = DWMAC_PTP_SUBSEC_TO_NS(d->des6);
#else /* CONFIG_ETH_DWC_ETHER_1000_CORE_EDFE */
					pkt->timestamp.second = d->des3;
					pkt->timestamp.nanosecond = DWMAC_PTP_SUBSEC_TO_NS(d->des2);
#endif /* CONFIG_ETH_DWC_ETHER_1000_CORE_EDFE */
					net_if_add_tx_timestamp(pkt);
				}
#endif /* CONFIG_PTP_CLOCK_DWC_MAC */
			}

			net_pkt_unref(pkt);

			if ((des0 & TDES0_ES) != 0U) {
				LOG_DBG("tx error (DES0 = 0x%08x)", des0);
				eth_stats_update_errors_tx(p->iface);
			}
		}
#if defined(CONFIG_ETH_DWMAC_TX_FAST)
next:
#endif
		freed++;
	}

	p->tx_desc_tail = d_idx;
#if defined(CONFIG_ETH_DWMAC_TX_FAST)
	if (d_idx != p->tx_desc_head) {
		/* frames are queued behind the one the MAC is on: a DMA that
		 * stopped on an underflow (a suspended transmit) starts again
		 * on a poll demand
		 */
		DWMAC_REG_WRITE(DWMAC_DMATPDR, 0);
	}
#endif
	k_spin_unlock(&p->spinlock, key);

	while (freed-- > 0U) {
		k_sem_give(&p->free_tx_descs);
	}
}

#if CONFIG_ETH_DWMAC_TX_IRQ_EVERY > 1
/* Frames without a completion interrupt: whatever the last interrupt left is reaped here. */
static void dwmac_reap_timer(struct k_timer *t)
{
	dwmac_tx_release(k_timer_user_data_get(t));
}
#endif

#if defined(CONFIG_PTP_CLOCK_DWC_MAC)
static void dwmac_receive_timestamp(struct net_pkt *pkt, struct dwmac_dma_desc *d)
{
#if defined(CONFIG_ETH_DWC_ETHER_1000_CORE_EDFE)
	if ((d->des0 & RDES0_TSV) == 0U) {
		return;
	}
	pkt->timestamp.second = d->des7;
	pkt->timestamp.nanosecond = DWMAC_PTP_SUBSEC_TO_NS(d->des6);
#else
	if (d->des2 == UINT32_MAX && d->des3 == UINT32_MAX) {
		return;
	}

	pkt->timestamp.second = d->des3;
	pkt->timestamp.nanosecond = DWMAC_PTP_SUBSEC_TO_NS(d->des2);
#endif /* CONFIG_ETH_DWC_ETHER_1000_CORE_EDFE */
	net_pkt_set_rx_timestamping(pkt, true);
}
#else
static void dwmac_receive_timestamp(struct net_pkt *pkt __unused, struct dwmac_dma_desc *d __unused)
{
}
#endif /* CONFIG_PTP_CLOCK_DWC_MAC */

#if defined(CONFIG_ETH_DWMAC_RX_FAST) && defined(CONFIG_PTP_CLOCK_DWC_MAC)
/* The hardware stamp of a frame for the hook, as dwmac_receive_timestamp() reads it. */
static DWMAC_RX_FUNC void dwmac_rx_frame_timestamp(struct dwmac_rx_frame *f, const struct dwmac_dma_desc *d)
{
	uint32_t sec, subsec;

#if defined(CONFIG_ETH_DWC_ETHER_1000_CORE_EDFE)
	if ((d->des0 & RDES0_TSV) == 0U) {
		return;
	}
	sec = d->des7;
	subsec = d->des6;
#else
	if (d->des2 == UINT32_MAX && d->des3 == UINT32_MAX) {
		return;
	}
	sec = d->des3;
	subsec = d->des2;
#endif
	f->timestamp_sec = sec;
	f->timestamp_subsec = subsec;
	f->timestamp_ns = (uint64_t)sec * NSEC_PER_SEC + DWMAC_PTP_SUBSEC_TO_NS(subsec);
	f->timestamp_valid = true;
}
#endif

#if defined(CONFIG_ETH_DWMAC_RX_FAST)
/*
 * Show the frame of one descriptor to the hook, before any net_pkt exists. The receive path
 * holds no lock, so the hook may send. A claimed buffer leaves the ring slot (the refill puts a
 * new one in), so nothing here touches it again.
 */
static DWMAC_RX_FUNC bool dwmac_rx_offer(const struct device *dev, unsigned int d_idx,
					 uint32_t des0, dwmac_rx_hook_t hook, void *user)
{
	struct dwmac_priv *p = dev->data;
	struct net_buf *frag = p->rx_frags[d_idx];
	uint16_t len = RX_LEN_FROM_RDES0(des0);
	struct dwmac_rx_frame f;

	if (len == 0U || len > frag->size) {
		return false;
	}
	sys_cache_data_invd_range(frag->data, len);
	frag->len = len;
	f.data = frag->data;
	f.len = len;
	f.buf = frag;
	f.timestamp_valid = false;
	f.timestamp_ns = 0U;
	f.timestamp_sec = 0U;
	f.timestamp_subsec = 0U;
#if defined(CONFIG_PTP_CLOCK_DWC_MAC)
	dwmac_rx_frame_timestamp(&f, &p->rx_descs[d_idx]);
#endif
	p->rx_stats.offered++;
	if (!hook(dev, &f, user)) {
		return false;
	}
	p->rx_stats.claimed++;
	p->rx_frags[d_idx] = NULL;
	return true;
}

int dwmac_rx_hook_set(const struct device *dev, dwmac_rx_hook_t hook, dwmac_rx_batch_t batch_end,
		      void *user)
{
	struct dwmac_priv *p;

	if (dev == NULL) {
		return -EINVAL;
	}
	p = dev->data;
	if (hook != NULL && p->rx_hook != NULL) {
		return -EBUSY;
	}
	if (hook == NULL) {
		if (k_is_in_isr()) {
			return -EDEADLK;
		}
		p->rx_hook = NULL;
		barrier_dmem_fence_full();
		/* the interrupt sets rx_busy before it reads the hook: it has read NULL or this
		 * sees the flag, and the interrupt that holds a snapshot clears it when done
		 */
		while (atomic_get(&p->rx_busy) != 0) {
			k_busy_wait(1);
		}
		p->rx_batch = NULL;
		p->rx_user = NULL;
		return 0;
	}
	/* the interrupt reads the hook last: everything it uses is in place by then */
	p->rx_user = user;
	p->rx_batch = batch_end;
	barrier_dmem_fence_full();
	p->rx_hook = hook;
	return 0;
}

/*
 * Sum the DMA missed frame counter (it clears on read). A counter that wrapped since the last read
 * sets its overflow bit: it counts a full turn more, so the sums are lower bounds when more than
 * one turn went by. Read from the interrupt now and then (RX_STATS_POLL) and by the stats call.
 */
static DWMAC_RX_FUNC void dwmac_rx_poll_missed(const struct device *dev)
{
	struct dwmac_priv *p = dev->data;
	uint32_t mfboc;

	K_SPINLOCK(&p->spinlock) {
		mfboc = DWMAC_REG_READ(DWMAC_DMAMFBOCR);
		p->rx_missed += FIELD_GET(DWMAC_DMAMFBOCR_MISSED, mfboc);
		if ((mfboc & DWMAC_DMAMFBOCR_MISSED_OVF) != 0U) {
			p->rx_missed += BIT(16);
		}
		p->rx_fifo_overflow += FIELD_GET(DWMAC_DMAMFBOCR_FIFO, mfboc);
		if ((mfboc & DWMAC_DMAMFBOCR_FIFO_OVF) != 0U) {
			p->rx_fifo_overflow += BIT(11);
		}
	}
}

void dwmac_rx_stats_get(const struct device *dev, struct dwmac_rx_stats *stats)
{
	struct dwmac_priv *p = dev->data;

	dwmac_rx_poll_missed(dev);
	*stats = p->rx_stats;
	stats->starved = (uint32_t)atomic_get(&p->rx_starved);
	stats->missed = p->rx_missed;
	stats->fifo_overflow = p->rx_fifo_overflow;
}
#endif /* CONFIG_ETH_DWMAC_RX_FAST */

static DWMAC_RX_FUNC void dwmac_receive(const struct device *dev)
{
	struct dwmac_priv *p = dev->data;
	struct dwmac_dma_desc *d;
	struct net_buf *frag;
	unsigned int d_idx;
	uint32_t des0;
	uint16_t bytes_so_far;
	unsigned int num_frags = 0U;
#if defined(CONFIG_ETH_DWMAC_RX_FAST)
	dwmac_rx_hook_t hook;
	dwmac_rx_batch_t batch;
	void *user;
	unsigned int claimed = 0U;

	/* busy first, then the hook: dwmac_rx_hook_set(NULL) waits for the flag */
	atomic_set(&p->rx_busy, 1);
	barrier_dmem_fence_full();
	hook = p->rx_hook;
	batch = p->rx_batch;
	user = p->rx_user;
#endif

	for (d_idx = p->rx_desc_tail; d_idx != p->rx_desc_head;
	     d_idx = dma_ring_next(d_idx, NB_RX_DESCS), num_frags++) {
		d = &p->rx_descs[d_idx];
		des0 = d->des0;

		if ((des0 & RDES0_OWN) != 0U) {
			break;
		}

#if defined(CONFIG_ETH_DWMAC_RX_FAST)
		/* the frame is read after the descriptor said it is the CPU's */
		barrier_dmem_fence_full();
		/* a good frame in one descriptor, none half received: the hook's */
		if (hook != NULL && p->rx_pkt == NULL &&
		    (des0 & (RDES0_FS | RDES0_LS | RDES0_ES)) == (RDES0_FS | RDES0_LS) &&
		    dwmac_rx_offer(dev, d_idx, des0, hook, user)) {
			claimed++;
			continue;
		}
#endif

		if ((des0 & RDES0_FS) != 0U) {
			p->rx_bytes = 0;
			if (p->rx_pkt != NULL) {
				eth_stats_update_errors_rx(p->iface);
				net_pkt_unref(p->rx_pkt);
			}
			p->rx_pkt = net_pkt_rx_alloc_on_iface(p->iface, K_NO_WAIT);
			if (p->rx_pkt == NULL) {
				eth_stats_update_errors_rx(p->iface);
			}
		}

		frag = p->rx_frags[d_idx];
		p->rx_frags[d_idx] = NULL;

		if (p->rx_pkt == NULL) {
			net_pkt_frag_unref(frag);
			continue;
		}

		sys_cache_data_invd_range(frag->data, frag->size);

		bytes_so_far = RX_LEN_FROM_RDES0(des0);

		if (bytes_so_far < p->rx_bytes) {
			eth_stats_update_errors_rx(p->iface);
			net_pkt_unref(p->rx_pkt);
			p->rx_pkt = NULL;
			net_pkt_frag_unref(frag);
			continue;
		}

		frag->len = bytes_so_far - p->rx_bytes;
		p->rx_bytes = bytes_so_far;
		net_pkt_frag_add(p->rx_pkt, frag);

		if ((des0 & RDES0_LS) != 0U) {
			if ((des0 & RDES0_ES) == 0U) {
				dwmac_receive_timestamp(p->rx_pkt, d);

				if (net_recv_data(p->iface, p->rx_pkt) < 0) {
					net_pkt_unref(p->rx_pkt);
				}
			} else {
				LOG_DBG("rx error (DES0 = 0x%08x)", des0);
				eth_stats_update_errors_rx(p->iface);
				net_pkt_unref(p->rx_pkt);
			}
			p->rx_pkt = NULL;
		}
	}

	p->rx_desc_tail = d_idx;

#if defined(CONFIG_ETH_DWMAC_RX_FAST)
	if (num_frags != 0U) {
		p->rx_stats.irqs++;
	}
#endif
	for (unsigned int i = 0; i < num_frags; i++) {
		if (IS_ENABLED(CONFIG_ETH_DWMAC_RX_REFILL_IRQ)) {
			dwmac_rx_refill(dev);
		} else {
			k_sem_give(&p->free_rx_descs);
		}
	}
#if defined(CONFIG_ETH_DWMAC_RX_FAST)
	if (claimed != 0U && batch != NULL) {
		batch(dev, claimed, user);
	}
	if (num_frags != 0U && (p->rx_stats.irqs & (RX_STATS_POLL - 1U)) == 0U) {
		dwmac_rx_poll_missed(dev);
	}
	atomic_set(&p->rx_busy, 0);
#endif
}

static void dwmac_rx_refill_desc(const struct device *dev, struct net_buf *frag)
{
	struct dwmac_priv *p = dev->data;
	struct dwmac_dma_desc *d;
	unsigned int d_idx;

	d_idx = p->rx_desc_head;
	p->rx_frags[d_idx] = frag;

	d = &p->rx_descs[d_idx];
	__ASSERT(!(d->des0 & RDES0_OWN), "rx desc still owned");

	d->des1 = FIELD_PREP(RDES1_RBS1, frag->size);

	if (d_idx == NB_RX_DESCS - 1) {
		d->des1 |= RDES1_RER;
	}
	d->des2 = phys_lo32(frag->data);

	barrier_dmem_fence_full();

	d->des0 = RDES0_OWN;

	d_idx = dma_ring_next(d_idx, NB_RX_DESCS);
	p->rx_desc_head = d_idx;
	DWMAC_REG_WRITE(DWMAC_DMARPDR, 0);

	LOG_DBG("desc sem/head/tail=%d/%d/%d %s", k_sem_count_get(&p->free_rx_descs),
		p->rx_desc_head, p->rx_desc_tail, k_is_in_isr() ? "ISR" : "thread");
}

static void dwmac_rx_refill(const struct device *dev)
{
	struct dwmac_priv *p = dev->data;
	struct net_buf *frag;

#if defined(CONFIG_ETH_DWMAC_RX_FAST)
	frag = net_pkt_get_reserve_rx_data(RX_FRAG_SIZE, K_NO_WAIT);
	if (frag == NULL) {
		/* the interrupt's try, or the thread's when it refills alone: not the thread's
		 * retry of what the interrupt found empty
		 */
		if (k_is_in_isr() || !IS_ENABLED(CONFIG_ETH_DWMAC_RX_REFILL_IRQ)) {
			atomic_inc(&p->rx_starved);
		}
		frag = net_pkt_get_reserve_rx_data(RX_FRAG_SIZE, K_FOREVER);
	}
#else
	frag = net_pkt_get_reserve_rx_data(RX_FRAG_SIZE, K_FOREVER);
#endif
	if (frag == NULL) {
		k_sem_give(&p->free_rx_descs);
		return;
	}

	K_SPINLOCK(&p->spinlock) {
		dwmac_rx_refill_desc(dev, frag);
	}
}

static void dwmac_rx_refill_thread(void *arg1, void *unused1, void *unused2)
{
	const struct device *dev = arg1;
	struct dwmac_priv *p = dev->data;

	ARG_UNUSED(unused1);
	ARG_UNUSED(unused2);

	while (true) {
		if (k_sem_take(&p->free_rx_descs, K_FOREVER) == 0) {
			dwmac_rx_refill(dev);
		}
	}
}

DWMAC_TX_FUNC void dwmac_isr(const struct device *dev)
{
	uint32_t status;

	status = DWMAC_REG_READ(DWMAC_DMASR);
	DWMAC_REG_WRITE(DWMAC_DMASR, status);

	LOG_DBG("DMA status 0x%08x", status);

#if defined(CONFIG_ETH_DWMAC_TX_FAST)
	/* An underflow suspends the transmit: reap what is done and poll for the rest. No log line,
	 * one per underflow would flood the log (the MMC counts them).
	 */
	if ((status & DWMAC_DMASR_UNF) != 0) {
		status &= ~(uint32_t)DWMAC_DMASR_AIS;
		dwmac_tx_release(dev);
	}
#endif
	if ((status & DWMAC_DMASR_AIS) != 0) {
		LOG_ERR("abnormal interrupt status (0x%08x)", status);
	}

	if ((status & DWMAC_DMASR_TI) != 0) {
		dwmac_tx_release(dev);
	}

	if ((status & DWMAC_DMASR_RI) != 0) {
		dwmac_receive(dev);
	}
}

static void dwmac_set_mac_addr(const struct device *dev, const uint8_t *addr)
{
	DWMAC_REG_WRITE(DWMAC_MACA0HR, (uint32_t)sys_get_le16(&addr[4]));
	DWMAC_REG_WRITE(DWMAC_MACA0LR, sys_get_le32(&addr[0]));
}

static int dwmac_set_config(const struct device *dev, struct net_if *iface __unused,
			    enum ethernet_config_type type, const struct ethernet_config *config)
{
	uint32_t reg __maybe_unused;

	switch (type) {
	case ETHERNET_CONFIG_TYPE_MAC_ADDRESS:
		dwmac_set_mac_addr(dev, config->mac_address.addr);
		break;
#if defined(CONFIG_NET_PROMISCUOUS_MODE)
	case ETHERNET_CONFIG_TYPE_PROMISC_MODE:
		reg = DWMAC_REG_READ(DWMAC_MACFFR);
		if (config->promisc_mode) {
			reg |= DWMAC_MACFFR_PM;
		} else {
			reg &= ~DWMAC_MACFFR_PM;
		}
		DWMAC_REG_WRITE(DWMAC_MACFFR, reg);
		break;
#endif
#if defined(CONFIG_ETH_DWC_ETHER_MULTICAST_FILTER)
	case ETHERNET_CONFIG_TYPE_FILTER:
		dwmac_setup_multicast_filter(dev, &config->filter);
		break;
#endif
	default:
		return -ENOTSUP;
	}

	return 0;
}

__weak int dwmac_platform_set_link_speed(const struct device *dev __unused,
					 enum phy_link_speed speed __unused)
{
	return 0;
}

__weak void dwmac_bus_deinit(const struct device *dev __unused)
{
}

static void phy_link_state_changed(const struct device *phy_dev __unused,
				   struct phy_link_state *state, void *user_data)
{
	const struct device *dev = user_data;
	struct dwmac_priv *p = dev->data;
	uint32_t reg;
	int ret;
	bool carrier = state->is_up;

	if (state->is_up) {
		reg = DWMAC_REG_READ(DWMAC_MACCR);

		reg &= ~(DWMAC_MACCR_PS | DWMAC_MACCR_FES | DWMAC_MACCR_DM);

		if (PHY_LINK_IS_SPEED_100M(state->speed)) {
			reg |= DWMAC_MACCR_FES | DWMAC_MACCR_PS;
		} else if (PHY_LINK_IS_SPEED_10M(state->speed)) {
			reg |= DWMAC_MACCR_PS;
		} else {
			/* nothing to do for other speeds */
		}

		if (PHY_LINK_IS_FULL_DUPLEX(state->speed)) {
			reg |= DWMAC_MACCR_DM;
		}

		DWMAC_REG_WRITE(DWMAC_MACCR, reg);

		ret = dwmac_platform_set_link_speed(dev, state->speed);
		if (ret < 0) {
			if (!p->link_refused) {
				LOG_ERR("link speed not supported by the platform (%d), "
					"carrier stays off", ret);
			}
			carrier = false;
		}
		p->link_refused = ret < 0;
	} else {
		p->link_refused = false;
	}

	net_eth_carrier_set(p->iface, carrier);
}

static const struct device *dwmac_get_phy(const struct device *dev, struct net_if *iface __unused)
{
	const struct dwmac_config *cfg = dev->config;

	return cfg->phy_dev;
}

static void dwmac_iface_init(struct net_if *iface)
{
	const struct device *dev = net_if_get_device(iface);
	struct dwmac_priv *p = dev->data;
	const struct dwmac_config *cfg = dev->config;

	p->iface = iface;

	ethernet_init(iface);
	k_sem_init(&p->free_tx_descs, NB_TX_DESCS - 1, NB_TX_DESCS - 1);
	k_sem_init(&p->free_rx_descs, NB_RX_DESCS - 1, NB_RX_DESCS - 1);
	k_fifo_init(&p->tx_queue);
#if CONFIG_ETH_DWMAC_TX_IRQ_EVERY > 1
	k_timer_init(&p->reap_timer, dwmac_reap_timer, NULL);
	k_timer_user_data_set(&p->reap_timer, (void *)dev);
	k_timer_start(&p->reap_timer, K_MSEC(1), K_MSEC(1));
#endif

	net_if_set_link_addr(iface, p->mac_addr, sizeof(p->mac_addr), NET_LINK_ETHERNET);
	dwmac_set_mac_addr(dev, p->mac_addr);

	if (!IS_ENABLED(CONFIG_ETH_DWC_ETHER_MULTICAST_FILTER)) {
		/* Pass all multicast frames */
		DWMAC_REG_WRITE(DWMAC_MACFFR, DWMAC_REG_READ(DWMAC_MACFFR) | DWMAC_MACFFR_PAM);
	} else if (IS_ENABLED(CONFIG_ETH_DWC_ETHER_MULTICAST_FILTER_HASH)) {
		DWMAC_REG_WRITE(DWMAC_MACFFR, DWMAC_REG_READ(DWMAC_MACFFR) | DWMAC_MACFFR_HM);
	} else {
		/* multicast is perfect filtered against the MAC address entries,
		 * which is the default filter mode
		 */
	}

	net_if_carrier_off(iface);
	if (device_is_ready(cfg->phy_dev)) {
		phy_link_callback_set(cfg->phy_dev, phy_link_state_changed, (void *)dev);
	}

	k_thread_create(&p->rx_refill_thread, p->rx_refill_thread_stack,
			K_KERNEL_STACK_SIZEOF(p->rx_refill_thread_stack), dwmac_rx_refill_thread,
			(void *)dev, NULL, NULL, CONFIG_ETH_DWMAC_RX_REFILL_THREAD_PRIORITY,
			K_ESSENTIAL, K_NO_WAIT);
	k_thread_name_set(&p->rx_refill_thread, "dwmac_rx_refill");

	DWMAC_REG_WRITE(DWMAC_DMAIER,
			DWMAC_DMAIER_NISE |
			DWMAC_DMAIER_RIE |
			DWMAC_DMAIER_TIE |
#if defined(CONFIG_ETH_DWMAC_TX_FAST)
			/* a transmit underflow suspends the DMA: the interrupt tells
			 * (EMAC DMAIER bit 5, dmain_uie in the HAL's emac_dma_struct.h)
			 */
			DWMAC_DMAIER_UNFIE |
#endif
			DWMAC_DMAIER_AISE);

	DWMAC_REG_WRITE(DWMAC_DMAOMR,
			DWMAC_REG_READ(DWMAC_DMAOMR) |
			DWMAC_DMAOMR_SR |
			DWMAC_DMAOMR_ST);

	DWMAC_REG_WRITE(DWMAC_MACCR,
			DWMAC_REG_READ(DWMAC_MACCR) |
			DWMAC_MACCR_APCS |
			DWMAC_MACCR_CSTF |
			DWMAC_MACCR_TE |
			DWMAC_MACCR_RE);
}

#if defined(CONFIG_NET_STATISTICS_ETHERNET)
#if defined(CONFIG_NET_STATISTICS_ETHERNET_VENDOR)
static void dwmac_stats_init(const struct device *dev)
{
	const struct dwmac_config *cfg = dev->config;
	struct dwmac_priv *p = dev->data;

	if (cfg->mmc_vendor == NULL) {
		return;
	}

	/*
	 * The counters are read as they are: they roll over like the 32-bit
	 * values they are reported in, so neither reset on read nor the
	 * counter interrupts are needed.
	 */
	DWMAC_REG_WRITE(DWMAC_MMC_CONTROL, DWMAC_MMC_CONTROL_CNTRST);

	p->stats.vendor = cfg->mmc_vendor;
}

static void dwmac_stats_update(const struct device *dev)
{
	const struct dwmac_config *cfg = dev->config;

	if (cfg->mmc_vendor == NULL) {
		return;
	}

	for (size_t i = 0; cfg->mmc_vendor[i].key != NULL; i++) {
		cfg->mmc_vendor[i].value = DWMAC_REG_READ(cfg->mmc_regs[i]);
	}
}
#endif /* CONFIG_NET_STATISTICS_ETHERNET_VENDOR */

static struct net_stats_eth *dwmac_stats(const struct device *dev, struct net_if *iface,
					 uint32_t type)
{
	struct dwmac_priv *p = dev->data;

	ARG_UNUSED(iface);

#if defined(CONFIG_NET_STATISTICS_ETHERNET_VENDOR)
	if ((type & ETHERNET_STATS_TYPE_VENDOR) != 0U) {
		dwmac_stats_update(dev);
	}
#else
	ARG_UNUSED(type);
#endif

	return &p->stats;
}
#endif /* CONFIG_NET_STATISTICS_ETHERNET */

int dwmac_probe(const struct device *dev)
{
	struct dwmac_priv *p = dev->data;
	int ret;
	k_timepoint_t timeout;
	uint32_t reg_val;

	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);

	ret = dwmac_bus_init(dev);
	if (ret < 0) {
		return ret;
	}

	DWMAC_REG_WRITE(DWMAC_DMABMR, DWMAC_REG_READ(DWMAC_DMABMR) | DWMAC_DMABMR_SR);

	timeout = sys_timepoint_calc(K_MSEC(100));
	while ((DWMAC_REG_READ(DWMAC_DMABMR) & DWMAC_DMABMR_SR) != 0U) {
		if (sys_timepoint_expired(timeout)) {
			LOG_ERR("unable to reset hardware");
			dwmac_bus_deinit(dev);
			return -EIO;
		}
	}

	reg_val = DWMAC_REG_READ(DWMAC_MACVERR);
	LOG_INF("HW version %u.%u0", (reg_val >> 4) & 0xf, reg_val & 0xf);

	/* get configured hardware features */
	p->feature0 = DWMAC_REG_READ(DWMAC_HWFR);
	LOG_DBG("hw_feature: 0x%08x", p->feature0);
	/* early IP versions don't support this register */
	if (p->feature0 != 0) {
		LOG_DBG("10/100 Mbps support: %s",
			(p->feature0 & DWMAC_HWFR_10_100) ? "yes" : "no");
		LOG_DBG("1000 Mbps support: %s", (p->feature0 & DWMAC_HWFR_1000) ? "yes" : "no");
		LOG_DBG("Half-duplex support: %s", (p->feature0 & DWMAC_HWFR_HD) ? "yes" : "no");
		LOG_DBG("Expanded DA Hash Filter: %s",
			(p->feature0 & DWMAC_HWFR_HASHF) ? "yes" : "no");
		LOG_DBG("Multiple MAC Addr Reg: %s",
			(p->feature0 & DWMAC_HWFR_ADDMAC) ? "yes" : "no");
		LOG_DBG("PCS register support: %s", (p->feature0 & DWMAC_HWFR_PCS) ? "yes" : "no");
		LOG_DBG("SMA(MDIO) support: %s",
			(p->feature0 & DWMAC_HWFR_SMA) ? "yes" : "no");
		LOG_DBG("PMT Remote Wakeup support: %s",
			(p->feature0 & DWMAC_HWFR_PMTW) ? "yes" : "no");
		LOG_DBG("PMT Magic Packet support: %s",
			(p->feature0 & DWMAC_HWFR_PMTM) ? "yes" : "no");
		LOG_DBG("RMON support: %s", (p->feature0 & DWMAC_HWFR_RMON) ? "yes" : "no");
		LOG_DBG("IEEE 1588-2002 support: %s",
			(p->feature0 & DWMAC_HWFR_TS2002) ? "yes" : "no");
		LOG_DBG("IEEE 1588-2008 support: %s",
			(p->feature0 & DWMAC_HWFR_TS2008) ? "yes" : "no");
		LOG_DBG("TX Checksum Offload support: %s",
			(p->feature0 & DWMAC_HWFR_TX_CHK) ? "yes" : "no");
		LOG_DBG("RX Checksum Offload support: %s",
			(p->feature0 & DWMAC_HWFR_RXCHKV1) ? "yes" : "no");
		LOG_DBG("RX Checksum Offload v2 support: %s",
			(p->feature0 & DWMAC_HWFR_RXCHKV2) ? "yes" : "no");
		LOG_DBG(">2K FIFO support: %s", (p->feature0 & DWMAC_HWFR_FIFO2K) ? "yes" : "no");
		LOG_DBG("Alternate Descriptor support: %s",
			(p->feature0 & DWMAC_HWFR_ALTDESC) ? "yes" : "no");
	}

	/*
	 * The MMC counters run from reset with their interrupts unmasked. A
	 * counter reaching half or full scale raises the MAC interrupt until
	 * that counter is read, which the interrupt handler never does.
	 */
	DWMAC_REG_WRITE(DWMAC_MMC_RX_INTERRUPT_MASK, UINT32_MAX);
	DWMAC_REG_WRITE(DWMAC_MMC_TX_INTERRUPT_MASK, UINT32_MAX);
	DWMAC_REG_WRITE(DWMAC_MMC_IPC_RX_INTERRUPT_MASK, UINT32_MAX);

	DWMAC_REG_WRITE(DWMAC_DMAOMR, DWMAC_DMAOMR_TSF | DWMAC_DMAOMR_RSF);

	ret = dwmac_platform_init(dev);
	if (ret < 0) {
		dwmac_bus_deinit(dev);
		return ret;
	}

	memset(p->tx_descs, 0, NB_TX_DESCS * sizeof(struct dwmac_dma_desc));
	memset(p->rx_descs, 0, NB_RX_DESCS * sizeof(struct dwmac_dma_desc));

	reg_val = DWMAC_REG_READ(DWMAC_DMABMR) & ~DWMAC_DMABMR_PBL;
	reg_val |= FIELD_PREP(DWMAC_DMABMR_PBL, DT_PROP_OR(DWMAC_DT_NODE, snps_pbl, 32));

	if (IS_ENABLED(CONFIG_ETH_DWC_ETHER_1000_CORE_EDFE)) {
		reg_val |= DWMAC_DMABMR_EDFE;
	}

	DWMAC_REG_WRITE(DWMAC_DMABMR, reg_val);

	DWMAC_REG_WRITE(DWMAC_DMATDLAR, TXDESC_PHYS_L(0));
	DWMAC_REG_WRITE(DWMAC_DMARDLAR, RXDESC_PHYS_L(0));

	if (IS_ENABLED(CONFIG_ETH_DWC_ETHER_RX_HW_CHECKSUM_EN)) {
		DWMAC_REG_WRITE(DWMAC_MACCR, DWMAC_REG_READ(DWMAC_MACCR) | DWMAC_MACCR_IPCO);
	}

#if defined(CONFIG_NET_STATISTICS_ETHERNET_VENDOR)
	dwmac_stats_init(dev);
#endif

	return 0;
}

const struct ethernet_api dwmac_api = {
	.iface_api.init = dwmac_iface_init,
	.get_capabilities = dwmac_caps,
	.set_config = dwmac_set_config,
	.get_phy = dwmac_get_phy,
	.send = dwmac_send,
#if defined(CONFIG_PTP_CLOCK_DWC_MAC)
	.get_ptp_clock = dwmac_get_ptp_clock,
#endif
#if defined(CONFIG_NET_STATISTICS_ETHERNET)
	.get_stats_type = dwmac_stats,
#endif
};
