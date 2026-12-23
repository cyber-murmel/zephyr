/*
 * Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Descriptor DMA of the DWC2 device core: the status words and the lengths.
 * No register, no cache operation, no lock.
 */

#ifndef ZEPHYR_DRIVERS_USB_UDC_DWC2_DESC_H
#define ZEPHYR_DRIVERS_USB_UDC_DWC2_DESC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <zephyr/sys/util.h>
#include <usb_dwc2_hw.h>

/* A descriptor the core must not use: BS = Host Busy */
#define DWC2_DESC_IDLE_STATUS	\
	((uint32_t)(USB_DWC2_DMA_DESC_BS_HOST_BUSY << USB_DWC2_DMA_DESC_BS_POS))

/* Most bytes one descriptor describes: whole packets below the 16 bit NBYTES limit */
static inline uint32_t dwc2_desc_max_nbytes(uint16_t mps)
{
	if (mps == 0U) {
		return 0U;
	}

	return (uint32_t)((USB_DWC2_DMA_DESC_NBYTES_MASK / mps) * mps);
}

/* IN: bytes of buffer data the next list sends */
static inline uint32_t dwc2_desc_in_nbytes(size_t len, uint16_t mps)
{
	uint32_t max = dwc2_desc_max_nbytes(mps);

	return (len < max) ? (uint32_t)len : max;
}

/*
 * IN status word, BS = Host Ready: last descriptor, interrupt on completion. A short
 * packet or a zero length packet ends the transfer, so SP is set for both.
 */
static inline uint32_t dwc2_desc_in_status(uint32_t nbytes, uint16_t mps)
{
	uint32_t status = USB_DWC2_DMA_DESC_L | USB_DWC2_DMA_DESC_IOC |
			  (nbytes & USB_DWC2_DMA_DESC_NBYTES_MASK);

	if (nbytes == 0U || (mps != 0U && (nbytes % mps) != 0U)) {
		status |= USB_DWC2_DMA_DESC_SP;
	}

	return status;
}

/* OUT: bytes the next list may receive, a whole number of packets that fits the tailroom */
static inline uint32_t dwc2_desc_out_nbytes(size_t tailroom, uint16_t mps)
{
	uint32_t max = dwc2_desc_max_nbytes(mps);
	size_t whole;

	if (mps == 0U) {
		return 0U;
	}

	whole = (tailroom / mps) * mps;

	return (whole < max) ? (uint32_t)whole : max;
}

static inline uint32_t dwc2_desc_out_status(uint32_t nbytes)
{
	return USB_DWC2_DMA_DESC_L | USB_DWC2_DMA_DESC_IOC |
	       (nbytes & USB_DWC2_DMA_DESC_NBYTES_MASK);
}

/* Core says DMA done and the status field reports no error */
static inline bool dwc2_desc_done_ok(uint32_t status)
{
	return (status & (USB_DWC2_DMA_DESC_BS_MASK | USB_DWC2_DMA_DESC_STS_MASK)) ==
	       (USB_DWC2_DMA_DESC_BS_DMA_DONE << USB_DWC2_DMA_DESC_BS_POS);
}

/*
 * The core took the list over: the status is not the one that was published (BS = Host Ready).
 * Whatever was received or is being received, its interrupt follows.
 */
static inline bool dwc2_desc_written_back(uint32_t status)
{
	return (status & USB_DWC2_DMA_DESC_BS_MASK) !=
	       (USB_DWC2_DMA_DESC_BS_HOST_READY << USB_DWC2_DMA_DESC_BS_POS);
}

static inline bool dwc2_desc_has_setup(uint32_t status)
{
	return (status & USB_DWC2_DMA_DESC_SR) != 0U;
}

/* Completed OUT list: good status and not more bytes left than were asked for */
static inline bool dwc2_desc_out_ok(uint32_t req_nbytes, uint32_t status)
{
	return dwc2_desc_done_ok(status) && (status & USB_DWC2_DMA_DESC_NBYTES_MASK) <= req_nbytes;
}

/* Bytes a completed OUT list received. Only valid when dwc2_desc_out_ok() is true. */
static inline uint32_t dwc2_desc_out_got(uint32_t req_nbytes, uint32_t status)
{
	return req_nbytes - (status & USB_DWC2_DMA_DESC_NBYTES_MASK);
}

/* The transfer goes on in a new list: whole packets arrived and a whole packet still fits */
static inline bool dwc2_desc_out_continues(uint32_t got, size_t tailroom_left, uint16_t mps)
{
	return got != 0U && mps != 0U && (got % mps) == 0U && tailroom_left >= mps;
}

#endif /* ZEPHYR_DRIVERS_USB_UDC_DWC2_DESC_H */
