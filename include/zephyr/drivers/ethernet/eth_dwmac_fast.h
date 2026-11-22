/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Transmit of frames made by the application on the Synopsys DesignWare MAC driver
 * (CONFIG_ETH_DWMAC_TX_FAST): one descriptor, one or two DMA buffers, no net_pkt, and a batch of
 * frames behind one poll demand.
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_ETHERNET_ETH_DWMAC_FAST_H_
#define ZEPHYR_INCLUDE_DRIVERS_ETHERNET_ETH_DWMAC_FAST_H_

#include <stdint.h>

#include <zephyr/device.h>

#ifdef __cplusplus
extern "C" {
#endif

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
};

/**
 * Queue frames without waiting. The buffers are not cached-flushed beyond what the platform does.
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

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_ETHERNET_ETH_DWMAC_FAST_H_ */
