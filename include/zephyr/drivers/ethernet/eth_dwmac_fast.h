/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Transmit of frames made by the application on the Synopsys DesignWare MAC driver
 * (CONFIG_ETH_DWMAC_TX_FAST): one descriptor, one or two DMA buffers, no net_pkt, and a batch of
 * frames behind one poll demand.
 *
 * Receive of frames by the application (CONFIG_ETH_DWMAC_RX_FAST): a hook sees each good frame
 * that is complete in one descriptor before a net_pkt exists, and may claim its buffer.
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_ETHERNET_ETH_DWMAC_FAST_H_
#define ZEPHYR_INCLUDE_DRIVERS_ETHERNET_ETH_DWMAC_FAST_H_

#include <stdint.h>

#include <stdbool.h>

#include <zephyr/device.h>
#include <zephyr/net_buf.h>

#ifdef __cplusplus
extern "C" {
#endif

/** TX timestamp of one frame, in the PTP clock's units (see dwmac_tx_frame::stamp). */
struct dwmac_tx_stamp {
	uint32_t sec;
	/** Sub-second field: ns with digital rollover, else units of 2^-31 s. */
	uint32_t subsec;
	/** False if the MAC gave no stamp or PTP support is off. */
	bool valid;
};

/** One frame: b1 (l1 bytes, at least 1) then b2 (l2 bytes, may be 0), both until done runs. */
struct dwmac_tx_frame {
	const void *b1;
	uint16_t l1;
	const void *b2;
	uint16_t l2;
	/**
	 * Called when the MAC has sent the frame, in order, from the interrupt or the reap timer
	 * with the driver's lock held: it must be short and may not sleep or send. May be NULL (the
	 * frame's buffers must then stay valid for good, or the caller finds out otherwise).
	 */
	void (*done)(void *arg);
	void *arg;
	/**
	 * If non-NULL the MAC timestamps this frame and the frame always raises a TX interrupt
	 * (even with ETH_DWMAC_TX_IRQ_EVERY > 1). Before done runs the driver fills *stamp. The
	 * struct must stay valid until done runs.
	 */
	struct dwmac_tx_stamp *stamp;
	/**
	 * The caller has written back (sys_cache_data_flush_range()) b2's cache lines already and has
	 * not touched them since: the driver skips its own flush of b2. False (the default) flushes.
	 */
	bool b2_flushed;
};

/**
 * Queue frames without waiting. The buffers are written back from the data cache here (b2 not if
 * b2_flushed is set).
 *
 * @return how many frames of the array were taken (0 when the ring is full), in order.
 */
int dwmac_send_frames(const struct device *dev, const struct dwmac_tx_frame *frames,
		      unsigned int n);

/** @return free transmit descriptors (a frame takes one here). */
unsigned int dwmac_tx_free(const struct device *dev);

/** Poll demand if frames are queued: for a sender that sees nothing complete (a suspended DMA). */
void dwmac_tx_poll(const struct device *dev);

/** @return the MMC counter of frames the MAC aborted for a transmit FIFO underflow (wraps). */
uint32_t dwmac_tx_underflows(const struct device *dev);

/** A received frame as the hook sees it. The data are valid until the hook returns, or, once it
 * has claimed the frame, until the hook's owner unrefs @a buf.
 */
struct dwmac_rx_frame {
	/** The Ethernet frame from the destination address on (no FCS), in @a buf. */
	const uint8_t *data;
	/** Its length in bytes, at most the size of @a buf. */
	uint16_t len;
	/** The buffer of the receive pool. Owned by the hook only when it returns true. */
	struct net_buf *buf;
	/**
	 * MAC receive time of day in ns, valid only if @a timestamp_valid: CONFIG_PTP_CLOCK_DWC_MAC
	 * and a stamp in the descriptor. The MAC stamps PTP event messages only, or every frame
	 * with CONFIG_PTP_CLOCK_DWC_MAC_RX_TIMESTAMP_ALL: a frame of another EtherType (a custom
	 * one, say) has a stamp only then.
	 */
	uint64_t timestamp_ns;
	/**
	 * The stamp as the descriptor has it, valid with @a timestamp_valid: whole seconds and the
	 * sub-second field, in ns in digital rollover mode (the default), else in units of 2^-31 s.
	 * @a timestamp_ns is the sub-second field converted to ns by truncation (never rounded up
	 * to a full second), so it is exact in digital rollover mode.
	 */
	uint32_t timestamp_sec;
	uint32_t timestamp_subsec;
	bool timestamp_valid;
};

/**
 * Receive hook, called in the receive interrupt for every frame that is complete in one
 * descriptor, without a receive error and no longer than its buffer, before a net_pkt is
 * allocated. Multi-descriptor frames and frames with errors never reach it.
 *
 * The hook sees what the MAC received: the IP and UDP checksums are not verified here (the MAC's
 * checksum offload, if on, flags a bad one as a receive error: no frame with an error reaches
 * the hook).
 *
 * The driver's lock is NOT held (the receive path takes none), so the hook may call
 * dwmac_send_frames() and dwmac_tx_poll(). It runs in interrupt context: short, no sleeping, and
 * it may read the frame but not write it until it has claimed it.
 *
 * @return true: the hook claims the frame. The driver allocates no net_pkt, counts the frame as
 *         claimed and refills the descriptor from the pool as always. The hook owns frame->buf and
 *         returns it with net_buf_unref(), from any thread or interrupt, on any CPU (the pool is
 *         the stack's receive data pool: every buffer held back is one less for the stack).
 *         false: the frame takes the stack's path unchanged.
 */
typedef bool (*dwmac_rx_hook_t)(const struct device *dev, const struct dwmac_rx_frame *frame,
				void *user);

/**
 * Called once after each receive interrupt in which the hook claimed frames, after the
 * descriptors are refilled, so the application can wake its thread once for the batch. Same
 * context rules as the hook.
 *
 * @param claimed frames the hook claimed in this interrupt (at least 1)
 */
typedef void (*dwmac_rx_batch_t)(const struct device *dev, unsigned int claimed, void *user);

/**
 * Register the one receive hook, and the optional batch-end callback.
 *
 * There is one hook per device: an application with several users of received frames (a bench
 * and PTP, say) registers one hook and passes the frame on to its users itself.
 *
 * The interrupt takes one snapshot of hook, batch_end and user per interrupt. Removing the hook
 * (@a hook NULL) returns only after an interrupt that may be using it on another CPU has
 * finished, so the hook's owner can free what it uses; the hook and the batch callback are not
 * called after that. It must not be called from the hook or the batch callback.
 *
 * @return 0, -EBUSY when a hook is set already and @a hook is not NULL, -EINVAL for a NULL
 *         device, -EDEADLK when removing from interrupt context
 */
int dwmac_rx_hook_set(const struct device *dev, dwmac_rx_hook_t hook, dwmac_rx_batch_t batch_end,
		      void *user);

/** Receive path counters, since boot (wrapping 32 bit). */
struct dwmac_rx_stats {
	/** Receive interrupts that found completed descriptors. */
	uint32_t irqs;
	/** Frames shown to the hook. */
	uint32_t offered;
	/** Of those, the ones it claimed. */
	uint32_t claimed;
	/** Refills that found the receive pool empty (the descriptor waits for a buffer). */
	uint32_t starved;
	/** Frames the MAC dropped for want of a descriptor (DMA missed frame counter, summed; a
	 * lower bound if it wrapped more than once between two reads, polled every 256 interrupts).
	 */
	uint32_t missed;
	/** Frames the MAC dropped for a receive FIFO overflow (same register). */
	uint32_t fifo_overflow;
};

/** Read the counters (reads and clears the DMA missed frame counter: call from one place). */
void dwmac_rx_stats_get(const struct device *dev, struct dwmac_rx_stats *stats);

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_ETHERNET_ETH_DWMAC_FAST_H_ */
