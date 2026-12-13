/*
 * Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/* USB host Mass Storage Class: Bulk-Only Transport, transparent SCSI, one disk. */

#include <errno.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/drivers/disk.h>
#include <zephyr/usb/usbh.h>
#include <zephyr/usb/usb_ch9.h>
#include <zephyr/logging/log.h>
#include <usbh_ch9.h>
#include <usbh_class.h>
#include <usbh_desc.h>
#include <usbh_device.h>

LOG_MODULE_REGISTER(usbh_msc, CONFIG_USBH_MSC_LOG_LEVEL);

#define MSC_SUBCLASS_SCSI	0x06
#define MSC_PROTO_BOT		0x50

#define MSC_REQ_RESET		0xff

#define CBW_SIGNATURE		0x43425355U
#define CSW_SIGNATURE		0x53425355U
#define CSW_PASSED		0
#define CSW_FAILED		1

#define SCSI_TEST_UNIT_READY	0x00
#define SCSI_REQUEST_SENSE	0x03
#define SCSI_INQUIRY		0x12
#define SCSI_READ_CAPACITY_10	0x25
#define SCSI_READ_10		0x28
#define SCSI_WRITE_10		0x2a

#define MSC_XFER_TIMEOUT_MS	5000
#define MSC_READY_RETRY_MS	500

struct msc_cbw {
	uint32_t signature;
	uint32_t tag;
	uint32_t data_len;
	uint8_t flags;
	uint8_t lun;
	uint8_t cb_len;
	uint8_t cb[16];
} __packed;

struct msc_csw {
	uint32_t signature;
	uint32_t tag;
	uint32_t residue;
	uint8_t status;
} __packed;

BUILD_ASSERT(sizeof(struct msc_cbw) == 31);
BUILD_ASSERT(sizeof(struct msc_csw) == 13);

enum msc_state {
	MSC_ABSENT,
	MSC_PROBING,
	MSC_READY,
	/* the device answered badly while initialising: unusable until it is unplugged */
	MSC_FAILED,
};

struct msc_data {
	struct usb_device *udev;
	struct k_mutex io_lock;
	struct k_sem sync;
	struct k_work init_work;
	atomic_t state;
	uint32_t tag;
	uint32_t sector_count;
	uint32_t sector_size;
	uint8_t iface;
	uint8_t ep_in;
	uint8_t ep_out;
};

static struct msc_data msc;
static struct k_work_q msc_work_q;
static K_THREAD_STACK_DEFINE(msc_stack, CONFIG_USBH_MSC_STACK_SIZE);

static int msc_xfer_cb(struct usb_device *const udev, struct uhc_transfer *const xfer)
{
	ARG_UNUSED(udev);

	k_sem_give(&((struct msc_data *)xfer->priv)->sync);

	return 0;
}

/* One bulk transfer, synchronous. IN data is copied to @p data, OUT data from it. */
static int msc_xfer(struct msc_data *d, uint8_t ep, void *data, size_t len, size_t *actual)
{
	struct usb_device *udev;
	struct uhc_transfer *xfer;
	struct net_buf *buf;
	int ret;

	/* d->udev is only valid while the device is present: do not read it before this check */
	if (atomic_get(&d->state) == MSC_ABSENT) {
		return -ENODEV;
	}
	udev = d->udev;

	xfer = usbh_xfer_alloc(udev, ep, msc_xfer_cb, d);
	if (xfer == NULL) {
		return -ENOMEM;
	}

	buf = usbh_xfer_buf_alloc(udev, len);
	if (buf == NULL) {
		(void)uhc_xfer_unref(xfer);
		return -ENOMEM;
	}

	if (USB_EP_DIR_IS_OUT(ep)) {
		net_buf_add_mem(buf, data, len);
	}

	xfer->buf = buf;
	k_sem_reset(&d->sync);

	ret = usbh_xfer_enqueue(udev, xfer);
	if (ret != 0) {
		goto out;
	}

	if (k_sem_take(&d->sync, K_MSEC(MSC_XFER_TIMEOUT_MS)) != 0) {
		LOG_ERR("Bulk transfer on 0x%02x timed out", ep);
		(void)usbh_xfer_dequeue(udev, xfer);
		/* The controller still owns the buffer until it returns it. */
		if (k_sem_take(&d->sync, K_MSEC(MSC_XFER_TIMEOUT_MS)) != 0) {
			/* never returned: freeing it could corrupt memory the controller still uses, so leak it */
			LOG_ERR("Transfer on 0x%02x not returned, buffer leaked", ep);
			return -ETIMEDOUT;
		}
		ret = -ETIMEDOUT;
		goto out;
	}

	ret = xfer->err;
	if (ret == 0 && USB_EP_DIR_IS_IN(ep)) {
		size_t n = MIN(buf->len, len);

		memcpy(data, buf->data, n);
		if (actual != NULL) {
			*actual = n;
		}
	}
out:
	usbh_xfer_buf_free(udev, buf);
	(void)uhc_xfer_unref(xfer);

	return ret;
}

static int msc_clear_halt(struct msc_data *d, uint8_t ep)
{
	/* d->udev is gone with the device: check before every request */
	if (atomic_get(&d->state) == MSC_ABSENT) {
		return -ENODEV;
	}
	return usbh_req_clear_sfs_halt(d->udev, ep);
}

/* Bulk-Only Mass Storage Reset followed by clearing both halts (BOT 5.3.4). */
static int msc_reset_recovery(struct msc_data *d)
{
	int ret;

	if (atomic_get(&d->state) == MSC_ABSENT) {
		return -ENODEV;
	}
	LOG_WRN("Reset recovery");

	ret = usbh_req_setup(d->udev,
			     USB_REQTYPE_DIR_TO_DEVICE | USB_REQTYPE_TYPE_CLASS |
			     USB_REQTYPE_RECIPIENT_INTERFACE,
			     MSC_REQ_RESET, 0, d->iface, 0, NULL);
	(void)msc_clear_halt(d, d->ep_in);
	(void)msc_clear_halt(d, d->ep_out);

	return ret;
}

/*
 * One SCSI command through BOT: CBW, optional data stage, CSW.
 * Returns 0, -EIO when the device reports a failed command (sense follows),
 * or another negative errno for transport errors.
 */
static int msc_cmd(struct msc_data *d, const uint8_t *cdb, uint8_t cdb_len, bool in,
		   void *data, size_t data_len)
{
	struct msc_cbw cbw = {
		.signature = sys_cpu_to_le32(CBW_SIGNATURE),
		.tag = sys_cpu_to_le32(++d->tag),
		.data_len = sys_cpu_to_le32(data_len),
		.flags = in ? 0x80 : 0x00,
		.cb_len = cdb_len,
	};
	struct msc_csw csw;
	size_t got = 0;
	size_t csw_len = 0;
	uint32_t residue;
	int ret;

	memcpy(cbw.cb, cdb, cdb_len);

	ret = msc_xfer(d, d->ep_out, &cbw, sizeof(cbw), NULL);
	if (ret != 0) {
		goto recover;
	}

	if (data_len > 0) {
		ret = msc_xfer(d, in ? d->ep_in : d->ep_out, data, data_len, &got);
		if (ret == -EPIPE) {
			(void)msc_clear_halt(d, in ? d->ep_in : d->ep_out);
		} else if (ret != 0) {
			goto recover;
		}
	}

	ret = msc_xfer(d, d->ep_in, &csw, sizeof(csw), &csw_len);
	if (ret == -EPIPE) {
		(void)msc_clear_halt(d, d->ep_in);
		csw_len = 0;
		ret = msc_xfer(d, d->ep_in, &csw, sizeof(csw), &csw_len);
	}
	if (ret != 0) {
		goto recover;
	}
	if (csw_len != sizeof(csw)) {
		LOG_ERR("Short CSW: %zu bytes", csw_len);
		ret = -EPROTO;
		goto recover;
	}

	if (sys_le32_to_cpu(csw.signature) != CSW_SIGNATURE ||
	    sys_le32_to_cpu(csw.tag) != d->tag) {
		LOG_ERR("Bad CSW");
		ret = -EPROTO;
		goto recover;
	}

	residue = sys_le32_to_cpu(csw.residue);
	if (residue > data_len) {
		LOG_ERR("CSW residue %u of %zu", residue, data_len);
		ret = -EPROTO;
		goto recover;
	}
	if (csw.status == CSW_PASSED) {
		/* what arrived must match what the device says it moved (reads only: writes count nothing) */
		if (in && data_len > 0 && got != data_len - residue) {
			LOG_ERR("Data stage %zu bytes, CSW says %zu", got, data_len - residue);
			ret = -EPROTO;
			goto recover;
		}
		if (residue != 0) {
			LOG_ERR("Short transfer, residue %u", residue);
			return -EIO;
		}
		return 0;
	}
	if (csw.status == CSW_FAILED) {
		return -EIO;
	}
	ret = -EPROTO;

recover:
	if (ret != -ENODEV && ret != -ECONNRESET && atomic_get(&d->state) != MSC_ABSENT) {
		(void)msc_reset_recovery(d);
	}

	return ret;
}

static int msc_request_sense(struct msc_data *d, uint8_t *key, uint8_t *asc)
{
	static const uint8_t cdb[6] = {SCSI_REQUEST_SENSE, 0, 0, 0, 18, 0};
	uint8_t sense[18] = {0};
	int ret;

	ret = msc_cmd(d, cdb, sizeof(cdb), true, sense, sizeof(sense));
	if (ret == 0) {
		*key = sense[2] & 0x0f;
		*asc = sense[12];
	}

	return ret;
}

static int msc_rw(struct msc_data *d, bool write, uint8_t *data, uint32_t lba, uint32_t count)
{
	const uint32_t per = CONFIG_USBH_MSC_XFER_SIZE / d->sector_size;

	while (count > 0) {
		uint32_t n = MIN(count, per);
		uint8_t cdb[10] = {write ? SCSI_WRITE_10 : SCSI_READ_10};
		int ret;

		sys_put_be32(lba, &cdb[2]);
		sys_put_be16(n, &cdb[7]);

		ret = msc_cmd(d, cdb, sizeof(cdb), !write, data, n * d->sector_size);
		if (ret != 0) {
			return ret;
		}

		data += n * d->sector_size;
		lba += n;
		count -= n;
	}

	return 0;
}

static void msc_init_work(struct k_work *work)
{
	struct msc_data *d = CONTAINER_OF(work, struct msc_data, init_work);
	static const uint8_t cdb_inq[6] = {SCSI_INQUIRY, 0, 0, 0, 36, 0};
	static const uint8_t cdb_tur[6] = {SCSI_TEST_UNIT_READY};
	static const uint8_t cdb_cap[10] = {SCSI_READ_CAPACITY_10};
	uint8_t buf[36] = {0};
	char vendor[9], product[17];
	int64_t end = k_uptime_get() + CONFIG_USBH_MSC_READY_TIMEOUT_MS;
	int ret;

	k_mutex_lock(&d->io_lock, K_FOREVER);

	ret = msc_cmd(d, cdb_inq, sizeof(cdb_inq), true, buf, sizeof(buf));
	if (ret != 0) {
		LOG_ERR("INQUIRY failed: %d", ret);
		goto fail;
	}
	memcpy(vendor, &buf[8], 8);
	vendor[8] = '\0';
	memcpy(product, &buf[16], 16);
	product[16] = '\0';
	LOG_INF("Device type 0x%02x, %s %s", buf[0] & 0x1f, vendor, product);

	do {
		uint8_t key, asc;

		ret = msc_cmd(d, cdb_tur, sizeof(cdb_tur), false, NULL, 0);
		if (ret == 0) {
			break;
		}
		if (ret != -EIO) {
			goto fail;
		}
		if (msc_request_sense(d, &key, &asc) == 0) {
			LOG_DBG("Not ready: sense key %u asc 0x%02x", key, asc);
		}
		k_sleep(K_MSEC(MSC_READY_RETRY_MS));
	} while (k_uptime_get() < end && atomic_get(&d->state) != MSC_ABSENT);
	if (ret != 0) {
		LOG_ERR("Medium not ready");
		goto fail;
	}

	ret = msc_cmd(d, cdb_cap, sizeof(cdb_cap), true, buf, 8);
	if (ret != 0) {
		LOG_ERR("READ CAPACITY failed: %d", ret);
		goto fail;
	}

	d->sector_count = sys_get_be32(&buf[0]) + 1U;
	d->sector_size = sys_get_be32(&buf[4]);
	if (d->sector_size < 512 || d->sector_size > CONFIG_USBH_MSC_XFER_SIZE ||
	    !IS_POWER_OF_TWO(d->sector_size)) {
		LOG_ERR("Unsupported sector size %u", d->sector_size);
		goto fail;
	}

	LOG_INF("%u sectors of %u bytes", d->sector_count, d->sector_size);
	if (!atomic_cas(&d->state, MSC_PROBING, MSC_READY)) {
		/* removed while initialising: the state stays MSC_ABSENT */
		LOG_WRN("Device removed during initialization");
	}
	k_mutex_unlock(&d->io_lock);

	return;
fail:
	if (atomic_cas(&d->state, MSC_PROBING, MSC_FAILED)) {
		LOG_ERR("Mass storage initialisation failed, the disk is unusable until the device is replugged");
	}
	k_mutex_unlock(&d->io_lock);
}

/* Disk access glue */

static int msc_disk_init(struct disk_info *disk)
{
	ARG_UNUSED(disk);

	return atomic_get(&msc.state) == MSC_READY ? 0 : -ENODEV;
}

static int msc_disk_status(struct disk_info *disk)
{
	ARG_UNUSED(disk);

	return atomic_get(&msc.state) == MSC_READY ? DISK_STATUS_OK : DISK_STATUS_NOMEDIA;
}

static int msc_disk_rw(bool write, uint8_t *data, uint32_t sector, uint32_t count)
{
	int ret;

	if (atomic_get(&msc.state) != MSC_READY) {
		return -ENODEV;
	}
	if ((uint64_t)sector + count > msc.sector_count) {
		return -EINVAL;
	}

	k_mutex_lock(&msc.io_lock, K_FOREVER);
	ret = msc_rw(&msc, write, data, sector, count);
	k_mutex_unlock(&msc.io_lock);

	return ret;
}

static int msc_disk_read(struct disk_info *disk, uint8_t *data, uint32_t sector, uint32_t count)
{
	ARG_UNUSED(disk);

	return msc_disk_rw(false, data, sector, count);
}

static int msc_disk_write(struct disk_info *disk, const uint8_t *data, uint32_t sector,
			  uint32_t count)
{
	ARG_UNUSED(disk);

	return msc_disk_rw(true, (uint8_t *)data, sector, count);
}

static int msc_disk_ioctl(struct disk_info *disk, uint8_t cmd, void *buff)
{
	ARG_UNUSED(disk);

	if (atomic_get(&msc.state) != MSC_READY) {
		return -ENODEV;
	}

	switch (cmd) {
	case DISK_IOCTL_CTRL_INIT:
	case DISK_IOCTL_CTRL_DEINIT:
	case DISK_IOCTL_CTRL_SYNC:
		return 0;
	case DISK_IOCTL_GET_SECTOR_COUNT:
		*(uint32_t *)buff = msc.sector_count;
		return 0;
	case DISK_IOCTL_GET_SECTOR_SIZE:
		*(uint32_t *)buff = msc.sector_size;
		return 0;
	case DISK_IOCTL_GET_ERASE_BLOCK_SZ:
		*(uint32_t *)buff = 1;
		return 0;
	default:
		return -ENOTSUP;
	}
}

static const struct disk_operations msc_disk_ops = {
	.init = msc_disk_init,
	.status = msc_disk_status,
	.read = msc_disk_read,
	.write = msc_disk_write,
	.ioctl = msc_disk_ioctl,
};

static struct disk_info msc_disk = {
	.name = CONFIG_USBH_MSC_DISK_NAME,
	.ops = &msc_disk_ops,
};

/* Host class glue */

static int usbh_msc_init(struct usbh_class_data *const c_data)
{
	ARG_UNUSED(c_data);

	k_mutex_init(&msc.io_lock);
	k_sem_init(&msc.sync, 0, 1);
	k_work_init(&msc.init_work, msc_init_work);
	k_work_queue_start(&msc_work_q, msc_stack, K_THREAD_STACK_SIZEOF(msc_stack),
			   CONFIG_SYSTEM_WORKQUEUE_PRIORITY, NULL);
	k_thread_name_set(k_work_queue_thread_get(&msc_work_q), "usbh_msc");

	return disk_access_register(&msc_disk);
}

static int usbh_msc_probe(struct usbh_class_data *const c_data, struct usb_device *const udev,
			  const uint8_t iface)
{
	const struct usb_if_descriptor *if_desc;
	const struct usb_desc_header *desc;
	uint8_t ep_in = 0, ep_out = 0;

	ARG_UNUSED(c_data);

	if (udev == NULL || udev->state != USB_STATE_CONFIGURED) {
		return -ENODEV;
	}
	if (iface == USBH_CLASS_IFNUM_DEVICE) {
		return -ENOTSUP;
	}
	if (atomic_get(&msc.state) != MSC_ABSENT) {
		LOG_WRN("Only one mass storage device is supported");
		return -EBUSY;
	}

	if_desc = usbh_desc_get_iface(udev, iface);
	if (if_desc == NULL) {
		return -ENODEV;
	}

	for (desc = usbh_desc_get_next(if_desc); desc != NULL; desc = usbh_desc_get_next(desc)) {
		const struct usb_ep_descriptor *ep = (const void *)desc;

		if (desc->bDescriptorType == USB_DESC_INTERFACE) {
			break;
		}
		if (desc->bDescriptorType != USB_DESC_ENDPOINT ||
		    (ep->bmAttributes & USB_EP_TRANSFER_TYPE_MASK) != USB_EP_TYPE_BULK) {
			continue;
		}
		if (USB_EP_DIR_IS_IN(ep->bEndpointAddress)) {
			ep_in = ep->bEndpointAddress;
		} else {
			ep_out = ep->bEndpointAddress;
		}
	}

	if (ep_in == 0 || ep_out == 0) {
		LOG_ERR("Bulk endpoints not found");
		return -ENODEV;
	}

	msc.udev = udev;
	msc.iface = iface;
	msc.ep_in = ep_in;
	msc.ep_out = ep_out;
	msc.tag = 0;
	atomic_set(&msc.state, MSC_PROBING);
	LOG_INF("Mass storage device, iface %u, IN 0x%02x OUT 0x%02x", iface, ep_in, ep_out);

	/* SCSI commands sleep and block on transfers: keep them off the hub thread. */
	k_work_submit_to_queue(&msc_work_q, &msc.init_work);

	return 0;
}

static int usbh_msc_removed(struct usbh_class_data *const c_data)
{
	ARG_UNUSED(c_data);

	atomic_set(&msc.state, MSC_ABSENT);
	/*
	 * An in-flight command sees MSC_ABSENT at its next step, and the controller returns a pending transfer with
	 * an error on disconnect, so it ends within the transfer timeouts and releases io_lock. Wait for that before
	 * the class returns and udev goes away. No deadlock: the holder never waits for this (hub) thread, only for
	 * the controller's completion, and every wait is bounded.
	 */
	if (k_mutex_lock(&msc.io_lock, K_MSEC(3 * MSC_XFER_TIMEOUT_MS)) == 0) {
		k_mutex_unlock(&msc.io_lock);
	} else {
		LOG_ERR("Command still in flight at removal");
	}
	LOG_INF("Mass storage device removed");

	return 0;
}

static struct usbh_class_api usbh_msc_class_api = {
	.init = usbh_msc_init,
	.probe = usbh_msc_probe,
	.removed = usbh_msc_removed,
};

static struct usbh_class_filter usbh_msc_filters[] = {
	{
		.flags = USBH_CLASS_MATCH_CODE_TRIPLE,
		.class = USB_BCC_MASS_STORAGE,
		.sub = MSC_SUBCLASS_SCSI,
		.proto = MSC_PROTO_BOT,
	},
	{0},
};

USBH_DEFINE_CLASS(usbh_msc_class, &usbh_msc_class_api, &msc, usbh_msc_filters);
