/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Raw OUT NTBs sent by the virtual host controller to the CDC NCM class over the virtual device
 * controller: one that reaches the receive hook and one whose NDP runs past the end of the block.
 */

#include <zephyr/ztest.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/usb/usbd.h>
#include <zephyr/usb/usbh.h>
#include <zephyr/usb/class/usbd_cdc_ncm_fast.h>

#include <usbh_ch9.h>
#include <usbh_device.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(usb_test_ncm, LOG_LEVEL_INF);

#define NCM_DATA_INTERFACE	1
#define NCM_DATA_ALTERNATE	1
#define NCM_BULK_OUT		0x01

#define NTH16_SIGNATURE		0x484D434EU
#define NDP16_SIGNATURE_NCM0	0x304D434EU

#define NTH16_SIZE		12U
#define NDP16_SIZE		8U
#define DATAGRAM_SIZE		14U
#define DATAGRAM_OFFSET		NTH16_SIZE
#define NDP_OFFSET		(DATAGRAM_OFFSET + DATAGRAM_SIZE + 2U)
/* One datagram entry and the terminating zero entry. */
#define NDP_VALID_SIZE		(NDP16_SIZE + 2U * 4U)
#define NTB_SIZE		(NDP_OFFSET + NDP_VALID_SIZE)

#define HOOK_WAIT		K_MSEC(500)
#define HOOK_QUIET		K_MSEC(200)

USBD_CONFIGURATION_DEFINE(test_fs_config, USB_SCD_SELF_POWERED, 200, NULL);
USBD_CONFIGURATION_DEFINE(test_hs_config, USB_SCD_SELF_POWERED, 200, NULL);

USBD_DESC_LANG_DEFINE(test_lang);
USBD_DESC_MANUFACTURER_DEFINE(test_mfg, "ZEPHYR");
USBD_DESC_PRODUCT_DEFINE(test_product, "Zephyr CDC NCM test");

USBD_DEVICE_DEFINE(test_usbd, DEVICE_DT_GET(DT_NODELABEL(zephyr_udc0)), 0x2fe3, 0xffff);

USBH_CONTROLLER_DEFINE(uhs_ctx, DEVICE_DT_GET(DT_NODELABEL(zephyr_uhc0)));

static const struct device *const ncm_dev = DEVICE_DT_GET(DT_NODELABEL(cdc_ncm_eth0));

static K_SEM_DEFINE(hook_sem, 0, K_SEM_MAX_LIMIT);
static K_SEM_DEFINE(xfer_sem, 0, 1);
static uint8_t hook_frame[DATAGRAM_SIZE];

static bool rx_hook(const struct device *dev, const uint8_t *frame, uint16_t len, void *user)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(user);

	if (len == sizeof(hook_frame)) {
		memcpy(hook_frame, frame, len);
	}
	k_sem_give(&hook_sem);

	return true;
}

static int xfer_done(struct usb_device *const udev, struct uhc_transfer *const xfer)
{
	ARG_UNUSED(udev);
	ARG_UNUSED(xfer);
	k_sem_give(&xfer_sem);

	return 0;
}

/* NTB with one datagram of datagram_fill bytes. The NDP claims ndp_length bytes. */
static uint16_t build_ntb(uint8_t *const ntb, const uint16_t ndp_length,
			   const uint8_t datagram_fill)
{
	static uint16_t sequence;

	memset(ntb, 0, NTB_SIZE);
	sys_put_le32(NTH16_SIGNATURE, &ntb[0]);
	sys_put_le16(NTH16_SIZE, &ntb[4]);
	sys_put_le16(sequence++, &ntb[6]);
	sys_put_le16(NTB_SIZE, &ntb[8]);
	sys_put_le16(NDP_OFFSET, &ntb[10]);

	memset(&ntb[DATAGRAM_OFFSET], datagram_fill, DATAGRAM_SIZE);

	sys_put_le32(NDP16_SIGNATURE_NCM0, &ntb[NDP_OFFSET]);
	sys_put_le16(ndp_length, &ntb[NDP_OFFSET + 4]);
	sys_put_le16(DATAGRAM_OFFSET, &ntb[NDP_OFFSET + 8]);
	sys_put_le16(DATAGRAM_SIZE, &ntb[NDP_OFFSET + 10]);

	return NTB_SIZE;
}

static void send_ntb(const uint16_t ndp_length, const uint8_t datagram_fill)
{
	struct usb_device *udev = usbh_device_get_any(&uhs_ctx);
	struct uhc_transfer *xfer;
	struct net_buf *buf;
	uint8_t ntb[NTB_SIZE];
	uint16_t len;
	int err;

	zassert_not_null(udev, "No USB device available");

	len = build_ntb(ntb, ndp_length, datagram_fill);

	buf = usbh_xfer_buf_alloc(udev, len);
	zassert_not_null(buf, "Failed to allocate buffer");
	net_buf_add_mem(buf, ntb, len);

	xfer = usbh_xfer_alloc(udev, NCM_BULK_OUT, xfer_done, NULL);
	zassert_not_null(xfer, "Failed to allocate transfer");

	err = usbh_xfer_buf_add(udev, xfer, buf);
	zassert_equal(err, 0, "Failed to add buffer (%d)", err);

	k_sem_reset(&xfer_sem);
	err = usbh_xfer_enqueue(udev, xfer);
	zassert_equal(err, 0, "Failed to enqueue transfer (%d)", err);

	err = k_sem_take(&xfer_sem, K_SECONDS(2));
	zassert_equal(err, 0, "Transfer did not finish");
	zassert_equal(xfer->err, 0, "Transfer failed (%d)", xfer->err);

	(void)uhc_xfer_unref(xfer);
	usbh_xfer_buf_free(udev, buf);
}

/* Must run first: the bytes behind a short NTB are still zero, so only the length check
 * stops the NDP that is read up to its wLength.
 */
ZTEST(cdc_ncm, test_a_ndp_past_block_dropped)
{
	k_sem_reset(&hook_sem);

	send_ntb(NDP_VALID_SIZE + 4U, 0xa5);

	zassert_equal(k_sem_take(&hook_sem, HOOK_QUIET), -EAGAIN,
		      "Datagram of an NTB with an NDP past its end reached the hook");
}

ZTEST(cdc_ncm, test_b_valid_ntb_reaches_hook)
{
	uint8_t expected[DATAGRAM_SIZE];

	memset(expected, 0x5a, sizeof(expected));
	k_sem_reset(&hook_sem);

	send_ntb(NDP_VALID_SIZE, 0x5a);

	zassert_equal(k_sem_take(&hook_sem, HOOK_WAIT), 0, "Datagram did not reach the hook");
	zassert_mem_equal(hook_frame, expected, sizeof(expected));
	zassert_equal(k_sem_take(&hook_sem, HOOK_QUIET), -EAGAIN, "More than one datagram");
}

static void *test_enable(void)
{
	struct usb_device *udev;
	int err;

	err = usbh_init(&uhs_ctx);
	zassert_equal(err, 0, "Failed to initialize USB host");
	err = usbh_enable(&uhs_ctx);
	zassert_equal(err, 0, "Failed to enable USB host");
	err = uhc_bus_reset(uhs_ctx.dev);
	zassert_equal(err, 0, "Failed to signal bus reset");
	err = uhc_bus_resume(uhs_ctx.dev);
	zassert_equal(err, 0, "Failed to signal bus resume");
	err = uhc_sof_enable(uhs_ctx.dev);
	zassert_equal(err, 0, "Failed to enable SoF generator");

	zassert_equal(usbd_add_descriptor(&test_usbd, &test_lang), 0);
	zassert_equal(usbd_add_descriptor(&test_usbd, &test_mfg), 0);
	zassert_equal(usbd_add_descriptor(&test_usbd, &test_product), 0);

	if (USBD_SUPPORTS_HIGH_SPEED && usbd_caps_speed(&test_usbd) == USBD_SPEED_HS) {
		zassert_equal(usbd_add_configuration(&test_usbd, USBD_SPEED_HS, &test_hs_config),
			      0);
		zassert_equal(usbd_register_all_classes(&test_usbd, USBD_SPEED_HS, 1, NULL), 0);
	}

	zassert_equal(usbd_add_configuration(&test_usbd, USBD_SPEED_FS, &test_fs_config), 0);
	zassert_equal(usbd_register_all_classes(&test_usbd, USBD_SPEED_FS, 1, NULL), 0);

	zassert_equal(usbd_init(&test_usbd), 0, "Failed to initialize device support");
	zassert_equal(usbd_enable(&test_usbd), 0, "Failed to enable device support");

	/* Allow the host time to reset and enumerate the device. */
	k_msleep(200);

	udev = usbh_device_get_any(&uhs_ctx);
	zassert_not_null(udev, "No USB device available");
	zassert_equal(k_mutex_lock(&udev->mutex, K_MSEC(200)), 0, "Failed to lock device");
	err = usbh_req_set_alt(udev, NCM_DATA_INTERFACE, NCM_DATA_ALTERNATE);
	zassert_equal(err, 0, "Failed to select the data alternate (%d)", err);
	/* The host stack learns the endpoints of the alternate here. */
	err = usbh_device_interface_set(udev, NCM_DATA_INTERFACE, NCM_DATA_ALTERNATE, false);
	k_mutex_unlock(&udev->mutex);
	zassert_equal(err, 0, "Failed to configure the host endpoints (%d)", err);

	/* The class arms its OUT endpoint when it handles the request. */
	k_msleep(50);

	err = usbd_cdc_ncm_fast_set(ncm_dev, rx_hook, NULL, NULL);
	zassert_equal(err, 0, "Failed to set the receive hook (%d)", err);

	return NULL;
}

static void test_shutdown(void *f)
{
	(void)usbd_cdc_ncm_fast_set(ncm_dev, NULL, NULL, NULL);
	zassert_equal(usbd_disable(&test_usbd), 0, "Failed to disable device support");
	zassert_equal(usbd_shutdown(&test_usbd), 0, "Failed to shutdown device support");
	zassert_equal(usbh_disable(&uhs_ctx), 0, "Failed to disable USB host");
}

ZTEST_SUITE(cdc_ncm, NULL, test_enable, NULL, NULL, test_shutdown);
