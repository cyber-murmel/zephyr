/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Fast path of the USB CDC NCM network device (CONFIG_USBD_CDC_NCM_FAST).
 *
 * Send of Ethernet frames the application made itself, without a net_pkt: each frame is a header
 * piece and a payload piece, copied into the IN NTB being filled. Receive of the frames the host
 * sends: a hook sees each datagram of an OUT NTB before a net_pkt exists, and may claim it.
 */

#ifndef ZEPHYR_INCLUDE_USB_CLASS_USBD_CDC_NCM_FAST_H_
#define ZEPHYR_INCLUDE_USB_CLASS_USBD_CDC_NCM_FAST_H_

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/device.h>

#ifdef __cplusplus
extern "C" {
#endif

/** One Ethernet frame (no FCS): b1 (l1 bytes, at least 1) then b2 (l2 bytes, may be 0). */
struct usbd_cdc_ncm_frame {
	const void *b1;
	uint16_t l1;
	const void *b2;
	uint16_t l2;
};

/**
 * Append frames to the IN NTB without waiting. The bytes are copied before this returns: the
 * buffers are the caller's again for every frame taken. A full NTB is queued at once, up to the
 * number of send NTB buffers in flight (the controller starts it when the one before is done). A
 * partial NTB is handed to the host at once if no IN transfer is in flight, else when the last
 * one in flight is done (the class's own rule).
 *
 * Frames taken just before the class learns of a bus suspend stay in their NTB, which is sent on
 * resume.
 *
 * @param dev the NCM network device (net_if_get_device() of its interface)
 * @param frames the frames to send
 * @param n number of entries of @p frames
 *
 * @return how many frames of the array were taken, in order
 * @retval 0 no NTB has room. While IN transfers are in flight the ready callback follows the
 *         completion of one. When none is in flight the NTB pool is empty (taken by other users): no
 *         callback comes, poll usbd_cdc_ncm_tx_free(). While the bus is suspended: no frame
 *         is taken, and the ready callback follows the resume.
 * @retval -EACCES the host has not enabled the data interface
 * @retval -EMSGSIZE a frame above NET_ETH_MAX_FRAME_SIZE (none taken)
 */
int usbd_cdc_ncm_send_frames(const struct device *dev, const struct usbd_cdc_ncm_frame *frames,
			     unsigned int n);

/**
 * @return how many frames of NET_ETH_MAX_FRAME_SIZE bytes usbd_cdc_ncm_send_frames() takes now
 * @retval 0 the NTB being filled is full, no NTB is free in the pool, or the bus is suspended
 */
unsigned int usbd_cdc_ncm_tx_free(const struct device *dev);

/**
 * Hook for a datagram of an OUT NTB, called in the context of the USB device thread before a
 * net_pkt is allocated. The frame (Ethernet, no FCS) is valid until the hook returns: copy what
 * is needed. Short, no sleeping.
 *
 * @return true: the hook claims the frame, the network stack does not see it
 */
typedef bool (*usbd_cdc_ncm_rx_hook_t)(const struct device *dev, const uint8_t *frame,
				       uint16_t len, void *user);

/**
 * Called when an IN transfer is done, after the next NTB went out, and when the bus resumes
 * from suspend: room for more frames may exist now (usbd_cdc_ncm_tx_free()). Not called when the
 * NTB pool ran empty with no transfer in flight (see usbd_cdc_ncm_send_frames()). Same context
 * rules as the hook.
 */
typedef void (*usbd_cdc_ncm_tx_ready_t)(const struct device *dev, void *user);

/**
 * Set the receive hook and the transmit-ready callback of the device (either may be NULL), or
 * remove both (both NULL). Returns only after a call that was running on another thread has
 * finished, so the owner can free what the callbacks use. Not from a callback.
 *
 * @return 0, -EBUSY when set already and something is to be set
 */
int usbd_cdc_ncm_fast_set(const struct device *dev, usbd_cdc_ncm_rx_hook_t rx_hook,
			  usbd_cdc_ncm_tx_ready_t tx_ready, void *user);

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_USB_CLASS_USBD_CDC_NCM_FAST_H_ */
