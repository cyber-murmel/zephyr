/*
 * Copyright (c) 2024 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT zephyr_cdc_ncm_ethernet

#include <zephyr/net/net_pkt.h>
#include <zephyr/net/ethernet.h>

#include <eth.h>

#include <zephyr/usb/usbd.h>
#include <zephyr/usb/usb_ch9.h>
#include <zephyr/usb/class/usb_cdc.h>
#include <zephyr/usb/class/usbd_cdc_ncm_fast.h>
#include <zephyr/drivers/usb/udc.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(cdc_ncm, CONFIG_USBD_CDC_NCM_LOG_LEVEL);

/* Set to 1 if you want to see hexdump of the packet in debug log level */
#define DUMP_PKT 0

#define CDC_NCM_ALIGNMENT          4U
#define CDC_NCM_EP_MPS_INT         64U
#define CDC_NCM_INTERVAL_DEFAULT   50000UL
#define CDC_NCM_FS_INT_EP_INTERVAL USB_FS_INT_EP_INTERVAL(10000U)
#define CDC_NCM_HS_INT_EP_INTERVAL USB_HS_INT_EP_INTERVAL(10000U)

#define NCM_USB_SPEED_FS 12000000UL
#define NCM_USB_SPEED_HS 480000000UL

enum {
	CDC_NCM_IFACE_UP,
	CDC_NCM_DATA_IFACE_ENABLED,
	CDC_NCM_CLASS_SUSPENDED,
	CDC_NCM_OUT_ENGAGED,
};

/* Chapter 6.2.7 table 6-4 */
#define CDC_NCM_RECV_MAX_DATAGRAMS_PER_NTB CONFIG_USBD_CDC_NCM_MAX_DGRAM_PER_NTB
#define CDC_NCM_RECV_NTB_MAX_SIZE CONFIG_USBD_CDC_NCM_RECV_NTB_MAX_SIZE

#define CDC_NCM_RX_COPY_SIZE CONFIG_USBD_CDC_NCM_RX_COPY_SIZE

#define CDC_NCM_SEND_MAX_DATAGRAMS_PER_NTB CONFIG_USBD_CDC_NCM_SEND_MAX_DGRAM_PER_NTB
#define CDC_NCM_SEND_NTB_MAX_SIZE CONFIG_USBD_CDC_NCM_SEND_NTB_MAX_SIZE

#define CDC_NCM_TX_TIMEOUT                                                                         \
	((CONFIG_USBD_CDC_NCM_TX_TIMEOUT_MS == 0) ? K_FOREVER                                      \
						    : K_MSEC(CONFIG_USBD_CDC_NCM_TX_TIMEOUT_MS))

/* Chapter 6.3 table 6-5 and 6-6 */
struct cdc_ncm_notification {
	union {
		uint8_t bmRequestType;
		struct usb_req_type_field RequestType;
	};
	uint8_t bNotificationType;
	uint16_t wValue;
	uint16_t wIndex;
	uint16_t wLength;
} __packed;

enum ncm_notification_code {
	NETWORK_CONNECTION      = 0x00,
	RESPONSE_AVAILABLE      = 0x01,
	CONNECTION_SPEED_CHANGE = 0x2A,
};

/* Chapter 3.2.1 table 3-1 */
#define NTH16_SIGNATURE 0x484D434E /* HMCN */

struct nth16 {
	uint32_t dwSignature;
	uint16_t wHeaderLength;
	uint16_t wSequence;
	uint16_t wBlockLength;
	uint16_t wNdpIndex;
} __packed;

/* Chapter 3.2.2 table 3-2 */
#define NTH32_SIGNATURE 0x686D636E /* hmcn */

struct nth32 {
	uint32_t dwSignature;
	uint16_t wHeaderLength;
	uint16_t wSequence;
	uint32_t wBlockLength;
	uint32_t wNdpIndex;
} __packed;

/* Chapter 3.3.1 table 3-3 */
#define NDP16_SIGNATURE_NCM0 0x304D434E /* 0MCN */
#define NDP16_SIGNATURE_NCM1 0x314D434E /* 1MCN */

struct ndp16_datagram {
	uint16_t wDatagramIndex;
	uint16_t wDatagramLength;
} __packed;

/* Chapter 3.3.2 table 3-4 */
#define NDP32_SIGNATURE_NCM0 0x306D636E /* 0mcn */
#define NDP32_SIGNATURE_NCM1 0x316D636E /* 1mcn */

struct ndp32_datagram {
	uint32_t wDatagramIndex;
	uint32_t wDatagramLength;
} __packed;

struct ndp16 {
	uint32_t dwSignature;
	uint16_t wLength;
	uint16_t wNextNdpIndex;
	struct ndp16_datagram datagram[];
} __packed;

/* Chapter 6.2.1 table 6-3 */
struct ntb_parameters {
	uint16_t wLength;
	uint16_t bmNtbFormatsSupported;
	uint32_t dwNtbInMaxSize;
	uint16_t wNdbInDivisor;
	uint16_t wNdbInPayloadRemainder;
	uint16_t wNdbInAlignment;
	uint16_t wReserved;
	uint32_t dwNtbOutMaxSize;
	uint16_t wNdbOutDivisor;
	uint16_t wNdbOutPayloadRemainder;
	uint16_t wNdbOutAlignment;
	uint16_t wNtbOutMaxDatagrams;
} __packed;

/* Chapter 6.2.7 table 6-4 */
struct ntb_input_size {
	uint32_t dwNtbInMaxSize;
	uint16_t wNtbInMaxDatagrams;
	uint16_t wReserved;
} __packed;

#define NTB16_FORMAT_SUPPORTED BIT(0)
#define NTB32_FORMAT_SUPPORTED BIT(1)

#define NTB_FORMAT_SUPPORTED (NTB16_FORMAT_SUPPORTED | \
			      COND_CODE_1(CONFIG_USBD_CDC_NCM_SUPPORT_NTB32, \
					  (NTB32_FORMAT_SUPPORTED), (0)))

BUILD_ASSERT(!IS_ENABLED(CONFIG_USBD_CDC_NCM_SUPPORT_NTB32), "NTB32 not yet supported!");

struct ncm_notify_network_connection {
	struct usb_setup_packet header;
} __packed;

struct ncm_notify_connection_speed_change {
	struct usb_setup_packet header;
	uint32_t downlink;
	uint32_t uplink;
} __packed;

union send_ntb {
	struct {
		struct nth16 nth;
		struct ndp16 ndp;
		struct ndp16_datagram ndp_datagram[CDC_NCM_SEND_MAX_DATAGRAMS_PER_NTB + 1];
	};

	uint8_t data[CDC_NCM_SEND_NTB_MAX_SIZE];
} __packed;

union recv_ntb {
	struct {
		struct nth16 nth;
	};

	uint8_t data[CDC_NCM_RECV_NTB_MAX_SIZE];
} __packed;

/*
 * One OUT buffer per instance. IN takes a second buffer when an NTB may hold
 * more than one datagram: it collects datagrams while the first is in flight.
 */
#define CDC_NCM_SEND_NTB_BUFFERS (CDC_NCM_SEND_MAX_DATAGRAMS_PER_NTB > 1 ? 2 : 1)

UDC_BUF_POOL_DEFINE(cdc_ncm_ep_in_pool,
		    DT_NUM_INST_STATUS_OKAY(DT_DRV_COMPAT) * CDC_NCM_SEND_NTB_BUFFERS,
		    CDC_NCM_SEND_NTB_MAX_SIZE,
		    sizeof(struct udc_buf_info), NULL);
UDC_BUF_POOL_DEFINE(cdc_ncm_ep_out_pool,
		    DT_NUM_INST_STATUS_OKAY(DT_DRV_COMPAT),
		    CDC_NCM_RECV_NTB_MAX_SIZE,
		    sizeof(struct udc_buf_info), NULL);

/*
 * Collection of descriptors used to assemble specific function descriptors.
 * This structure is used by CDC NCM implementation to update and fetch
 * properties at runtime. We currently support full and high speed.
 */
struct usbd_cdc_ncm_desc {
	struct usb_association_descriptor iad;

	struct usb_if_descriptor if0;
	struct cdc_header_descriptor if0_header;
	struct cdc_union_descriptor if0_union;
	struct cdc_ecm_descriptor if0_ecm;
	struct cdc_ncm_descriptor if0_ncm;
	struct usb_ep_descriptor if0_int_ep;
	struct usb_ep_descriptor if0_hs_int_ep;

	struct usb_if_descriptor if1_0;

	struct usb_if_descriptor if1_1;
	struct usb_ep_descriptor if1_1_in_ep;
	struct usb_ep_descriptor if1_1_out_ep;
	struct usb_ep_descriptor if1_1_hs_in_ep;
	struct usb_ep_descriptor if1_1_hs_out_ep;

	struct usb_desc_header nil_desc;
};

enum iface_state {
	IF_STATE_INIT,
	IF_STATE_CONNECTION_STATUS_SUBMITTED,
	IF_STATE_CONNECTION_STATUS_SENT,
	IF_STATE_SPEED_CHANGE_SUBMITTED,
	IF_STATE_SPEED_CHANGE_SENT,
	IF_STATE_DONE,
};

struct cdc_ncm_eth_data {
	struct usbd_class_data *c_data;
	struct usbd_desc_node *const mac_desc_data;
	struct usbd_cdc_ncm_desc *const desc;
	const struct usb_desc_header *const *const fs_desc;
	const struct usb_desc_header *const *const hs_desc;

	struct net_if *iface;
	uint8_t mac_addr[6];

	atomic_t state;
	enum iface_state if_state;
	uint16_t tx_seq;
	uint16_t rx_seq;

	/* Guards the IN NTB being filled and the number of transfers in flight. */
	struct k_mutex tx_lock;
	struct net_buf *tx_ntb;
	uint16_t tx_count;
	uint8_t tx_inflight;
	struct k_sem sync_sem;

	struct k_work_delayable notif_work;

#if CDC_NCM_RX_COPY_SIZE > 0
	/* A small OUT NTB, parsed after the OUT buffer went back to the endpoint. */
	uint8_t rx_copy[CDC_NCM_RX_COPY_SIZE] __aligned(4);
#endif

#ifdef CONFIG_USBD_CDC_NCM_FAST
	/* Held while a fast path callback runs, so removing them waits for it. */
	struct k_mutex fast_lock;
	usbd_cdc_ncm_rx_hook_t rx_hook;
	usbd_cdc_ncm_tx_ready_t tx_ready;
	void *fast_user;
#endif
};

#ifdef CONFIG_USBD_CDC_NCM_FAST
#define CDC_NCM_FAST_INIT(n) .fast_lock = Z_MUTEX_INITIALIZER(eth_data_##n.fast_lock),
#else
#define CDC_NCM_FAST_INIT(n)
#endif

static uint8_t cdc_ncm_get_ctrl_if(struct cdc_ncm_eth_data *const data)
{
	struct usbd_cdc_ncm_desc *desc = data->desc;

	return desc->if0.bInterfaceNumber;
}

static uint8_t cdc_ncm_get_int_in(struct usbd_class_data *const c_data)
{
	struct usbd_context *uds_ctx = usbd_class_get_ctx(c_data);
	const struct device *dev = usbd_class_get_private(c_data);
	struct cdc_ncm_eth_data *data = dev->data;
	struct usbd_cdc_ncm_desc *desc = data->desc;

	if (USBD_SUPPORTS_HIGH_SPEED &&
	    usbd_bus_speed(uds_ctx) == USBD_SPEED_HS) {
		return desc->if0_hs_int_ep.bEndpointAddress;
	}

	return desc->if0_int_ep.bEndpointAddress;
}

static uint8_t cdc_ncm_get_bulk_in(struct usbd_class_data *const c_data)
{
	struct usbd_context *uds_ctx = usbd_class_get_ctx(c_data);
	const struct device *dev = usbd_class_get_private(c_data);
	struct cdc_ncm_eth_data *data = dev->data;
	struct usbd_cdc_ncm_desc *desc = data->desc;

	if (USBD_SUPPORTS_HIGH_SPEED &&
	    usbd_bus_speed(uds_ctx) == USBD_SPEED_HS) {
		return desc->if1_1_hs_in_ep.bEndpointAddress;
	}

	return desc->if1_1_in_ep.bEndpointAddress;
}

static uint16_t cdc_ncm_get_bulk_in_mps(struct usbd_class_data *const c_data)
{
	struct usbd_context *uds_ctx = usbd_class_get_ctx(c_data);

	if (USBD_SUPPORTS_HIGH_SPEED &&
	    usbd_bus_speed(uds_ctx) == USBD_SPEED_HS) {
		return 512U;
	}

	return 64U;
}

/* The host ends its read of an NTB on a short packet or after the NTB input
 * size (dwNtbInMaxSize as advertised). An NTB of exactly that size needs no
 * ZLP, any other whole number of packets does.
 */
static bool cdc_ncm_ntb_needs_zlp(const size_t len, const uint16_t mps)
{
	return len < CDC_NCM_SEND_NTB_MAX_SIZE && len % mps == 0;
}

static uint8_t cdc_ncm_get_bulk_out(struct usbd_class_data *const c_data)
{
	struct usbd_context *uds_ctx = usbd_class_get_ctx(c_data);
	const struct device *dev = usbd_class_get_private(c_data);
	struct cdc_ncm_eth_data *data = dev->data;
	struct usbd_cdc_ncm_desc *desc = data->desc;

	if (USBD_SUPPORTS_HIGH_SPEED &&
	    usbd_bus_speed(uds_ctx) == USBD_SPEED_HS) {
		return desc->if1_1_hs_out_ep.bEndpointAddress;
	}

	return desc->if1_1_out_ep.bEndpointAddress;
}

static struct net_buf *cdc_ncm_buf_alloc(const uint8_t ep)
{
	struct net_buf *buf = NULL;
	struct udc_buf_info *bi;

	buf = net_buf_alloc(USB_EP_DIR_IS_IN(ep) ? &cdc_ncm_ep_in_pool : &cdc_ncm_ep_out_pool,
			    K_NO_WAIT);
	if (!buf) {
		return NULL;
	}

	bi = udc_get_buf_info(buf);
	bi->ep = ep;

	return buf;
}

static int cdc_ncm_out_start(struct usbd_class_data *const c_data)
{
	const struct device *dev = usbd_class_get_private(c_data);
	struct cdc_ncm_eth_data *data = dev->data;
	struct net_buf *buf;
	uint8_t ep;
	int ret;

	if (atomic_test_and_set_bit(&data->state, CDC_NCM_OUT_ENGAGED)) {
		return -EBUSY;
	}

	ep = cdc_ncm_get_bulk_out(c_data);
	buf = cdc_ncm_buf_alloc(ep);
	if (buf == NULL) {
		atomic_clear_bit(&data->state, CDC_NCM_OUT_ENGAGED);
		return -ENOMEM;
	}

	ret = usbd_ep_enqueue(c_data, buf);
	if (ret) {
		LOG_ERR("Failed to enqueue net_buf for 0x%02x", ep);
		net_buf_unref(buf);
		atomic_clear_bit(&data->state, CDC_NCM_OUT_ENGAGED);
	} else {
		LOG_DBG("enqueue out %u", buf->size);
	}

	return  ret;
}

static int verify_nth16(struct cdc_ncm_eth_data *const data,
			const union recv_ntb *const ntb, const uint16_t len)
{
	const struct nth16 *nthdr16 = &ntb->nth;
	const struct ndp16 *ndphdr16;

	if (len < sizeof(ntb->nth)) {
		LOG_DBG("DROP: %s len %d", "", len);
		return -EINVAL;
	}

	if (sys_le16_to_cpu(nthdr16->wHeaderLength) != sizeof(struct nth16)) {
		LOG_DBG("DROP: %s len %d", "nth16",
			sys_le16_to_cpu(nthdr16->wHeaderLength));
		return -EINVAL;
	}

	if (sys_le32_to_cpu(nthdr16->dwSignature) != NTH16_SIGNATURE) {
		LOG_DBG("DROP: %s signature 0x%04x", "nth16",
			(unsigned int)sys_le32_to_cpu(nthdr16->dwSignature));
		return -EINVAL;
	}

	if (sys_le16_to_cpu(nthdr16->wSequence) != data->rx_seq) {
		LOG_WRN("OUT NTH wSequence %u mismatch expected %u",
			sys_le16_to_cpu(nthdr16->wSequence), data->rx_seq);
		data->rx_seq = sys_le16_to_cpu(nthdr16->wSequence);
	}

	data->rx_seq++;

	if (len < (sizeof(struct nth16) + sizeof(struct ndp16) +
		   2U * sizeof(struct ndp16_datagram))) {
		LOG_DBG("DROP: %s len %d", "min", len);
		return -EINVAL;
	}

	if (sys_le16_to_cpu(nthdr16->wBlockLength) != len) {
		LOG_DBG("DROP: %s len %d", "block",
			sys_le16_to_cpu(nthdr16->wBlockLength));
		return -EINVAL;
	}

	if (sys_le16_to_cpu(nthdr16->wBlockLength) > CDC_NCM_RECV_NTB_MAX_SIZE) {
		LOG_DBG("DROP: %s len %d", "block max",
			sys_le16_to_cpu(nthdr16->wBlockLength));
		return -EINVAL;
	}

	if ((sys_le16_to_cpu(nthdr16->wNdpIndex) < sizeof(struct nth16)) ||
	    (sys_le16_to_cpu(nthdr16->wNdpIndex) >
	     (len - (sizeof(struct ndp16) + 2U * sizeof(struct ndp16_datagram))))) {
		LOG_DBG("DROP: ndp pos %d (%d)",
			sys_le16_to_cpu(nthdr16->wNdpIndex), len);
		return -EINVAL;
	}

	ndphdr16 = (const struct ndp16 *)(ntb->data +
					   sys_le16_to_cpu(nthdr16->wNdpIndex));

	if (sys_le16_to_cpu(ndphdr16->wLength) <
	    (sizeof(struct ndp16) + 2U * sizeof(struct ndp16_datagram))) {
		LOG_DBG("DROP: %s len %d", "ndp16",
			sys_le16_to_cpu(ndphdr16->wLength));
		return -EINVAL;
	}

	/* The datagram pointers are read up to wLength, so they must lie within the NTB. */
	if (sys_le16_to_cpu(nthdr16->wNdpIndex) + sys_le16_to_cpu(ndphdr16->wLength) > len) {
		LOG_DBG("DROP: %s len %d", "ndp16 end",
			sys_le16_to_cpu(ndphdr16->wLength));
		return -EINVAL;
	}

	if ((sys_le32_to_cpu(ndphdr16->dwSignature) != NDP16_SIGNATURE_NCM0) &&
	    (sys_le32_to_cpu(ndphdr16->dwSignature) != NDP16_SIGNATURE_NCM1)) {
		LOG_DBG("DROP: %s signature 0x%04x", "ndp16",
			(unsigned int)sys_le32_to_cpu(ndphdr16->dwSignature));
		return -EINVAL;
	}

	if (sys_le16_to_cpu(ndphdr16->wNextNdpIndex) != 0) {
		LOG_DBG("DROP: wNextNdpIndex %d",
			sys_le16_to_cpu(ndphdr16->wNextNdpIndex));
		return -EINVAL;
	}

	return 0;
}

static int check_frame(struct cdc_ncm_eth_data *data, const union recv_ntb *const ntb,
		       const uint16_t len)
{
	const struct nth16 *nthdr16 = &ntb->nth;
	int ndx = 0;
	const struct ndp16_datagram *ndp_datagram;
	const struct ndp16 *ndptr16;
	uint16_t max_ndx;
	int ret;

	/* TODO: support nth32 */
	ret = verify_nth16(data, ntb, len);
	if (ret < 0) {
		LOG_ERR("Failed to verify NTH16");
		return ret;
	}

	ndp_datagram = (const struct ndp16_datagram *)
		(ntb->data + sys_le16_to_cpu(nthdr16->wNdpIndex) +
		 sizeof(struct ndp16));

	ndptr16 = (const struct ndp16 *)(ntb->data + sys_le16_to_cpu(nthdr16->wNdpIndex));

	max_ndx = (uint16_t)((sys_le16_to_cpu(ndptr16->wLength) - sizeof(struct ndp16)) /
			     sizeof(struct ndp16_datagram));

	if (max_ndx > (CDC_NCM_RECV_MAX_DATAGRAMS_PER_NTB + 1)) {
		LOG_DBG("DROP: dgram count %d (%d)", max_ndx - 1,
			sys_le16_to_cpu(ntb->nth.wBlockLength));
		return -EINVAL;
	}

	if ((sys_le16_to_cpu(ndp_datagram[max_ndx-1].wDatagramIndex) != 0) ||
	    (sys_le16_to_cpu(ndp_datagram[max_ndx-1].wDatagramLength) != 0)) {
		LOG_DBG("DROP: max_ndx");
		return -EINVAL;
	}

	while (sys_le16_to_cpu(ndp_datagram[ndx].wDatagramIndex) != 0 &&
	       sys_le16_to_cpu(ndp_datagram[ndx].wDatagramLength) != 0) {

		LOG_DBG("idx %d len %d",
			sys_le16_to_cpu(ndp_datagram[ndx].wDatagramIndex),
			sys_le16_to_cpu(ndp_datagram[ndx].wDatagramLength));

		if (sys_le16_to_cpu(ndp_datagram[ndx].wDatagramIndex) > len) {
			LOG_DBG("DROP: %s datagram[%d] %d (%d)", "start",
				ndx,
				sys_le16_to_cpu(ndp_datagram[ndx].wDatagramIndex),
				len);
			return -EINVAL;
		}

		if (sys_le16_to_cpu(ndp_datagram[ndx].wDatagramIndex) +
		    sys_le16_to_cpu(ndp_datagram[ndx].wDatagramLength) > len) {
			LOG_DBG("DROP: %s datagram[%d] %d (%d)", "stop",
				ndx,
				sys_le16_to_cpu(ndp_datagram[ndx].wDatagramIndex) +
				sys_le16_to_cpu(ndp_datagram[ndx].wDatagramLength),
				len);
			return -EINVAL;
		}

		ndx++;
	}

	if (DUMP_PKT) {
		LOG_HEXDUMP_DBG(ntb->data, len, "NTB");
	}

	return 0;
}

#ifdef CONFIG_USBD_CDC_NCM_FAST
/* A datagram of an OUT NTB to the hook, if there is one. True if it claimed the frame. */
static bool cdc_ncm_fast_rx(const struct device *dev, struct cdc_ncm_eth_data *const data,
			    const uint8_t *frame, uint16_t len)
{
	bool claimed = false;

	k_mutex_lock(&data->fast_lock, K_FOREVER);
	if (data->rx_hook != NULL) {
		claimed = data->rx_hook(dev, frame, len, data->fast_user);
	}
	k_mutex_unlock(&data->fast_lock);

	return claimed;
}

static void cdc_ncm_fast_tx_ready(const struct device *dev,
				  struct cdc_ncm_eth_data *const data)
{
	k_mutex_lock(&data->fast_lock, K_FOREVER);
	if (data->tx_ready != NULL) {
		data->tx_ready(dev, data->fast_user);
	}
	k_mutex_unlock(&data->fast_lock);
}
#else
static inline bool cdc_ncm_fast_rx(const struct device *dev, struct cdc_ncm_eth_data *const data,
				   const uint8_t *frame, uint16_t len)
{
	return false;
}

static inline void cdc_ncm_fast_tx_ready(const struct device *dev,
					 struct cdc_ncm_eth_data *const data)
{
}
#endif

/* Pass the datagrams of an NTB on: to the hook first, then to the network stack. */
static void cdc_ncm_rx_ntb(const struct device *dev, struct cdc_ncm_eth_data *const data,
			   const union recv_ntb *const ntb, const uint16_t ntb_len)
{
	const struct ndp16_datagram *ndp_datagram;
	const struct nth16 *nthdr16;
	const struct ndp16 *ndp;
	struct net_pkt *pkt;
	uint16_t start, len;
	uint16_t count;
	int ret;

	ret = check_frame(data, ntb, ntb_len);
	if (ret < 0) {
		LOG_ERR("check frame failed (%d)", ret);
		return;
	}

	nthdr16 = &ntb->nth;
	LOG_DBG("NTH16: wSequence %u wBlockLength %u wNdpIndex %u",
		nthdr16->wSequence, nthdr16->wBlockLength, nthdr16->wNdpIndex);

	/* NDP may be anywhere in the transfer buffer. Offsets, like wNdpIndex
	 * or wDatagramIndex are always of from byte zero of the NTB.
	 */
	ndp = (const struct ndp16 *)(ntb->data + sys_le16_to_cpu(nthdr16->wNdpIndex));
	LOG_DBG("NDP16: wLength %u", sys_le16_to_cpu(ndp->wLength));

	ndp_datagram = (struct ndp16_datagram *)&ndp->datagram[0];

	/* There is one (terminating zero) or more datagram pointer
	 * entries starting after 8 bytes of header information.
	 */
	count = (sys_le16_to_cpu(ndp->wLength) - 8U) / 4U;
	LOG_DBG("%u datagram%s received", count, count == 1 ? "" : "s");

	for (int i = 0; i < count; i++) {
		start = sys_le16_to_cpu(ndp_datagram[i].wDatagramIndex);
		len = sys_le16_to_cpu(ndp_datagram[i].wDatagramLength);

		LOG_DBG("[%d] start %u len %u", i, start, len);
		if (start == 0 || len == 0) {
			LOG_DBG("Terminating zero datagram %u", i);
			break;
		}

		if (cdc_ncm_fast_rx(dev, data, ntb->data + start, len)) {
			continue;
		}

		pkt = net_pkt_rx_alloc_with_buffer(data->iface, len, NET_AF_UNSPEC, 0, K_FOREVER);
		if (!pkt) {
			LOG_ERR("No memory for net_pkt");
			continue;
		}

		ret = net_pkt_write(pkt, ntb->data + start, len);
		if (ret < 0) {
			LOG_ERR("Cannot copy data (%d)", ret);
			net_pkt_unref(pkt);
			continue;
		}

		LOG_DBG("Received packet len %zu", net_pkt_get_len(pkt));

		if (net_recv_data(data->iface, pkt) < 0) {
			LOG_ERR("Packet %p dropped by network stack", pkt);
			net_pkt_unref(pkt);
		}
	}
}

/* Give the OUT buffer back and queue the next transfer. */
static int cdc_ncm_out_rearm(struct usbd_class_data *const c_data,
			     struct cdc_ncm_eth_data *const data, struct net_buf *const buf)
{
	net_buf_unref(buf);

	atomic_clear_bit(&data->state, CDC_NCM_OUT_ENGAGED);
	if (atomic_test_bit(&data->state, CDC_NCM_DATA_IFACE_ENABLED)) {
		return cdc_ncm_out_start(c_data);
	}

	return 0;
}

static int cdc_ncm_acl_out_cb(struct usbd_class_data *const c_data,
			      struct net_buf *const buf, const int err)
{
	const struct device *dev = usbd_class_get_private(c_data);
	struct cdc_ncm_eth_data *data = dev->data;
	uint16_t len = buf->len;
	const union recv_ntb *ntb = (const union recv_ntb *)buf->data;
	bool rearmed = false;
	int ret = 0;

	if (err || len == 0) {
		if (err != -ECONNABORTED) {
			LOG_ERR("Bulk OUT transfer error (%d) or zero length", err);
		}

		return cdc_ncm_out_rearm(c_data, data, buf);
	}

#if CDC_NCM_RX_COPY_SIZE > 0
	if (len <= CDC_NCM_RX_COPY_SIZE) {
		/* The next completion is handled by the USB device thread after this one
		 * returns, so the copy is not overwritten while it is parsed. The same holds
		 * for update() and disable() called by the stack. An application calling
		 * usbd_disable() from its own thread can run disable() during the parse, which
		 * only clears state bits, drops the carrier and drops queued transmit data.
		 */
		memcpy(data->rx_copy, buf->data, len);
		ntb = (const union recv_ntb *)data->rx_copy;
		ret = cdc_ncm_out_rearm(c_data, data, buf);
		rearmed = true;
	}
#endif

	/* One call site lets the compiler inline the parser into the callback, which an
	 * application may relocate to RAM.
	 */
	cdc_ncm_rx_ntb(dev, data, ntb, len);

	if (!rearmed) {
		ret = cdc_ncm_out_rearm(c_data, data, buf);
	}

	return ret;
}

static void ncm_handle_notifications(const struct device *dev, const int err)
{
	struct cdc_ncm_eth_data *data = dev->data;

	if (err != 0) {
		LOG_WRN("Notification request %s",
			err == -ECONNABORTED ? "cancelled" : "failed");
		data->if_state = IF_STATE_INIT;
	}

	if (data->if_state == IF_STATE_SPEED_CHANGE_SUBMITTED) {
		data->if_state = IF_STATE_SPEED_CHANGE_SENT;
		LOG_INF("Speed change sent");
		(void)k_work_reschedule(&data->notif_work, K_MSEC(1));
	}

	if (data->if_state == IF_STATE_CONNECTION_STATUS_SUBMITTED) {
		data->if_state = IF_STATE_CONNECTION_STATUS_SENT;
		LOG_INF("Connection status sent");
	}
}

/* Drop the NTB being filled, its datagrams belong to a closed session. */
static void cdc_ncm_tx_drop(struct cdc_ncm_eth_data *const data)
{
	k_mutex_lock(&data->tx_lock, K_FOREVER);
	if (data->tx_ntb != NULL) {
		net_buf_unref(data->tx_ntb);
		data->tx_ntb = NULL;
	}
	k_mutex_unlock(&data->tx_lock);
}

/* Empty IN NTB: NTH16, then an NDP16 with room for every datagram entry. */
static struct net_buf *cdc_ncm_ntb_alloc(struct usbd_class_data *const c_data,
					 struct cdc_ncm_eth_data *const data)
{
	struct net_buf *buf;
	union send_ntb *ntb;

	buf = cdc_ncm_buf_alloc(cdc_ncm_get_bulk_in(c_data));
	if (buf == NULL) {
		return NULL;
	}

	ntb = (union send_ntb *)buf->data;
	memset(ntb, 0, sizeof(ntb->nth) + sizeof(ntb->ndp) + sizeof(ntb->ndp_datagram));
	ntb->nth.dwSignature = sys_cpu_to_le32(NTH16_SIGNATURE);
	ntb->nth.wHeaderLength = sys_cpu_to_le16(sizeof(struct nth16));
	ntb->nth.wNdpIndex = sys_cpu_to_le16(sizeof(struct nth16));
	ntb->ndp.dwSignature = sys_cpu_to_le32(NDP16_SIGNATURE_NCM0);
	/* Unused entries stay zero: the first one terminates the list. */
	ntb->ndp.wLength = sys_cpu_to_le16(sizeof(struct ndp16) +
					   (CDC_NCM_SEND_MAX_DATAGRAMS_PER_NTB + 1) *
					   sizeof(struct ndp16_datagram));
	net_buf_add(buf, sizeof(struct nth16) + sys_le16_to_cpu(ntb->ndp.wLength));
	data->tx_count = 0;

	return buf;
}

BUILD_ASSERT(sizeof(struct nth16) + sizeof(struct ndp16) +
	     (CDC_NCM_SEND_MAX_DATAGRAMS_PER_NTB + 1) * sizeof(struct ndp16_datagram) +
	     NET_ETH_MAX_FRAME_SIZE <= CDC_NCM_SEND_NTB_MAX_SIZE,
	     "IN NTB too small for a single frame");

static bool cdc_ncm_ntb_fits(const struct cdc_ncm_eth_data *const data, const size_t len)
{
	return data->tx_count < CDC_NCM_SEND_MAX_DATAGRAMS_PER_NTB &&
	       ROUND_UP(data->tx_ntb->len, CDC_NCM_ALIGNMENT) + len <= CDC_NCM_SEND_NTB_MAX_SIZE;
}

/* Datagrams start at multiples of wNdpInDivisor (4) with no payload remainder. */
static int cdc_ncm_ntb_append(struct cdc_ncm_eth_data *const data, struct net_pkt *const pkt,
			      const size_t len)
{
	struct net_buf *buf = data->tx_ntb;
	union send_ntb *ntb = (union send_ntb *)buf->data;
	uint16_t start = ROUND_UP(buf->len, CDC_NCM_ALIGNMENT);

	memset(net_buf_add(buf, start - buf->len), 0, start - buf->len);
	if (net_pkt_read(pkt, buf->data + start, len)) {
		LOG_ERR("Failed copy net_pkt");
		buf->len = start;
		return -ENOBUFS;
	}

	net_buf_add(buf, len);
	ntb->ndp_datagram[data->tx_count].wDatagramIndex = sys_cpu_to_le16(start);
	ntb->ndp_datagram[data->tx_count].wDatagramLength = sys_cpu_to_le16(len);
	data->tx_count++;

	return 0;
}

/* Start the IN transfer of the NTB being filled, unless limit transfers are in flight.
 * A full NTB passes CDC_NCM_SEND_NTB_BUFFERS and is queued behind the one on the wire, so the
 * controller driver starts it on completion. A partial NTB passes 1: it only goes out when the
 * wire is idle, the completion of the last transfer sends it otherwise. Lock held.
 */
static int cdc_ncm_tx_kick(struct usbd_class_data *const c_data,
			   struct cdc_ncm_eth_data *const data, uint8_t limit)
{
	struct net_buf *buf = data->tx_ntb;
	union send_ntb *ntb;
	int ret;

	if (data->tx_inflight >= limit || buf == NULL) {
		return 0;
	}

	data->tx_ntb = NULL;
	if (!atomic_test_bit(&data->state, CDC_NCM_DATA_IFACE_ENABLED)) {
		net_buf_unref(buf);
		return -EACCES;
	}

	ntb = (union send_ntb *)buf->data;
	ntb->nth.wSequence = sys_cpu_to_le16(++data->tx_seq);
	ntb->nth.wBlockLength = sys_cpu_to_le16(buf->len);

	/* Assigned, not only set: a kept NTB grew since the last kick. */
	udc_get_buf_info(buf)->zlp =
		cdc_ncm_ntb_needs_zlp(buf->len, cdc_ncm_get_bulk_in_mps(c_data));

	data->tx_inflight++;
	ret = usbd_ep_enqueue(c_data, buf);
	if (ret == -EPERM) {
		/* usbd_ep_enqueue() refuses transfers while the bus is suspended. The NTB with
		 * its datagrams is kept: resumed() queues it, drop() frees it on alternate 0,
		 * bus reset and disable.
		 */
		data->tx_inflight--;
		--data->tx_seq;
		data->tx_ntb = buf;
	} else if (ret != 0) {
		LOG_ERR("Failed to enqueue net_buf for 0x%02x",
			cdc_ncm_get_bulk_in(c_data));
		data->tx_inflight--;
		net_buf_unref(buf);
	}

	return ret;
}

/* After appending: an NTB with no room for another frame is queued behind the one on the wire, a
 * partial one waits for the wire to be idle. Lock held.
 */
static int cdc_ncm_tx_kick_filled(struct usbd_class_data *const c_data,
				  struct cdc_ncm_eth_data *const data)
{
	const bool full = data->tx_ntb != NULL && !cdc_ncm_ntb_fits(data, NET_ETH_MAX_FRAME_SIZE);

	return cdc_ncm_tx_kick(c_data, data, full ? CDC_NCM_SEND_NTB_BUFFERS : 1U);
}

static int usbd_cdc_ncm_request(struct usbd_class_data *const c_data,
				struct net_buf *buf, int err)
{
	struct usbd_context *uds_ctx = usbd_class_get_ctx(c_data);
	const struct device *dev = usbd_class_get_private(c_data);
	struct cdc_ncm_eth_data *data = dev->data;
	struct udc_buf_info *bi;

	bi = udc_get_buf_info(buf);
	LOG_DBG("finished %x len %u", bi->ep, buf->len);

	if (bi->ep == cdc_ncm_get_bulk_out(c_data)) {
		return cdc_ncm_acl_out_cb(c_data, buf, err);
	}

	if (bi->ep == cdc_ncm_get_bulk_in(c_data)) {
		k_mutex_lock(&data->tx_lock, K_FOREVER);
		net_buf_unref(buf);
		data->tx_inflight--;
		/* Datagrams collected meanwhile go out once the wire is idle. */
		(void)cdc_ncm_tx_kick_filled(c_data, data);
		k_mutex_unlock(&data->tx_lock);
		k_sem_give(&data->sync_sem);
		cdc_ncm_fast_tx_ready(dev, data);
		return 0;
	}

	if (bi->ep == cdc_ncm_get_int_in(c_data)) {
		ncm_handle_notifications(dev, err);
		net_buf_unref(buf);
		return 0;
	}

	return usbd_ep_buf_free(uds_ctx, buf);
}

static int cdc_ncm_send_notification(const struct device *dev,
				     void *notification, size_t notification_size)
{
	struct cdc_ncm_eth_data *data = dev->data;
	struct usbd_class_data *c_data = data->c_data;
	struct net_buf *buf;
	uint8_t ep;
	int ret;

	if (!atomic_test_bit(&data->state, CDC_NCM_DATA_IFACE_ENABLED)) {
		LOG_INF("USB configuration is not enabled");
		return -EBUSY;
	}

	if (atomic_test_bit(&data->state, CDC_NCM_CLASS_SUSPENDED)) {
		LOG_INF("USB device is suspended (FIXME)");
		return -EBUSY;
	}

	ep = cdc_ncm_get_int_in(c_data);

	buf = usbd_ep_buf_alloc(c_data, ep, notification_size);
	if (buf == NULL) {
		return -ENOMEM;
	}

	net_buf_add_mem(buf, notification, notification_size);

	ret = usbd_ep_enqueue(c_data, buf);
	if (ret) {
		LOG_ERR("Failed to enqueue net_buf for 0x%02x", ep);
		net_buf_unref(buf);
	}

	return ret;
}

static int cdc_ncm_send_connected(const struct device *dev,
				  const bool connected)
{
	struct cdc_ncm_eth_data *data = dev->data;
	struct cdc_ncm_notification notify_connection = {
		.RequestType = {
			.direction = USB_REQTYPE_DIR_TO_HOST,
			.type = USB_REQTYPE_TYPE_CLASS,
			.recipient = USB_REQTYPE_RECIPIENT_INTERFACE,
		},
		.bNotificationType = USB_CDC_NETWORK_CONNECTION,
		.wValue = sys_cpu_to_le16((uint16_t)connected),
		.wIndex = sys_cpu_to_le16(cdc_ncm_get_ctrl_if(data)),
		.wLength = 0,
	};
	int ret;

	ret = cdc_ncm_send_notification(dev, &notify_connection,
					sizeof(notify_connection));
	if (ret < 0) {
		LOG_DBG("Cannot send %s (%d)",
			connected ? "connected" : "disconnected", ret);
	}

	return ret;
}

static int cdc_ncm_send_speed_change(const struct device *dev)
{
	struct cdc_ncm_eth_data *data = dev->data;
	struct usbd_class_data *c_data = data->c_data;
	struct usbd_context *uds_ctx = usbd_class_get_ctx(c_data);
	uint32_t usb_speed = (usbd_bus_speed(uds_ctx) == USBD_SPEED_FS) ?
		NCM_USB_SPEED_FS : NCM_USB_SPEED_HS;
	struct ncm_notify_connection_speed_change notify_speed_change = {
		.header = {
			.RequestType = {
				.recipient = USB_REQTYPE_RECIPIENT_INTERFACE,
				.type      = USB_REQTYPE_TYPE_CLASS,
				.direction = USB_REQTYPE_DIR_TO_HOST
			},
			.bRequest = CONNECTION_SPEED_CHANGE,
			.wLength  = sys_cpu_to_le16(8),
			.wIndex = sys_cpu_to_le16(cdc_ncm_get_ctrl_if(data)),
		},
		.downlink = sys_cpu_to_le32(usb_speed),
		.uplink   = sys_cpu_to_le32(usb_speed),
	};
	int ret;

	ret = cdc_ncm_send_notification(dev,
					&notify_speed_change,
					sizeof(notify_speed_change));
	if (ret < 0) {
		LOG_DBG("Cannot send %s (%d)", "speed change", ret);
		return ret;
	}

	return ret;
}


static int ncm_send_notification_sequence(const struct device *dev)
{
	struct cdc_ncm_eth_data *data = dev->data;
	int ret;

	/* Speed change must be sent first, chapter 7.1 */
	if (data->if_state == IF_STATE_INIT) {
		/* The request may complete before the enqueue call returns */
		data->if_state = IF_STATE_SPEED_CHANGE_SUBMITTED;
		ret = cdc_ncm_send_speed_change(dev);
		if (ret < 0) {
			LOG_INF("Cannot send %s (%d)", "speed change", ret);
			data->if_state = IF_STATE_INIT;
			return ret;
		}

		LOG_INF("Speed change submitted");
		return -EAGAIN;
	}

	if (data->if_state == IF_STATE_SPEED_CHANGE_SENT) {
		data->if_state = IF_STATE_CONNECTION_STATUS_SUBMITTED;
		ret = cdc_ncm_send_connected(dev, true);
		if (ret < 0) {
			LOG_INF("Cannot send %s (%d)", "connected status", ret);
			data->if_state = IF_STATE_SPEED_CHANGE_SENT;
			return ret;
		}

		LOG_INF("Connected status submitted");
		return -EAGAIN;
	}

	if (data->if_state == IF_STATE_CONNECTION_STATUS_SENT) {
		LOG_INF("Connected status done");
		data->if_state = IF_STATE_DONE;
	}

	return 0;
}

static void send_notification_work(struct k_work *work)
{
	struct k_work_delayable *notif_work = k_work_delayable_from_work(work);
	struct cdc_ncm_eth_data *data;
	struct device *dev;
	int ret;

	data = CONTAINER_OF(notif_work, struct cdc_ncm_eth_data, notif_work);
	dev = usbd_class_get_private(data->c_data);

	if (atomic_test_bit(&data->state, CDC_NCM_IFACE_UP)) {
		ret = ncm_send_notification_sequence(dev);
	} else {
		data->if_state = IF_STATE_INIT;
		ret = cdc_ncm_send_connected(dev, false);
	}

	if (ret) {
		(void)k_work_reschedule(&data->notif_work, K_MSEC(100));
	}
}

static void usbd_cdc_ncm_update(struct usbd_class_data *const c_data,
				const uint8_t iface, const uint8_t alternate)
{
	const struct device *dev = usbd_class_get_private(c_data);
	struct cdc_ncm_eth_data *data = dev->data;
	struct usbd_cdc_ncm_desc *desc = data->desc;
	uint8_t data_iface = desc->if1_1.bInterfaceNumber;
	int ret;

	LOG_INF("New configuration, interface %u alternate %u",
		iface, alternate);

	if (data_iface == iface && alternate == 0) {
		atomic_clear_bit(&data->state, CDC_NCM_DATA_IFACE_ENABLED);
		net_if_carrier_off(data->iface);
		cdc_ncm_tx_drop(data);
		data->tx_seq = 0;
		data->rx_seq = 0;
	}

	if (data_iface == iface && alternate == 1) {
		atomic_set_bit(&data->state, CDC_NCM_DATA_IFACE_ENABLED);
		/* A suspended() racing with disable() may have set it again. */
		atomic_clear_bit(&data->state, CDC_NCM_CLASS_SUSPENDED);
		if (atomic_test_bit(&data->state, CDC_NCM_IFACE_UP)) {
			net_if_carrier_on(data->iface);
			/* usbd_disable() of an application thread may have run disable() between
			 * the two tests, with the carrier still off: take it down again. What this
			 * does not cover: disable() running completely before the stack enables
			 * the endpoints and calls update() leaves the bit set. Only serialising
			 * usbd_disable() with the USB device thread would close that.
			 */
			if (!atomic_test_bit(&data->state, CDC_NCM_DATA_IFACE_ENABLED)) {
				net_if_carrier_off(data->iface);
			}
		}

		data->if_state = IF_STATE_INIT;
		(void)k_work_reschedule(&data->notif_work, K_MSEC(100));
		ret = cdc_ncm_out_start(c_data);
		if (ret < 0) {
			LOG_ERR("Failed to start OUT transfer (%d)", ret);
		}
	}
}

static void usbd_cdc_ncm_enable(struct usbd_class_data *const c_data)
{
	LOG_INF("Enabled %s", c_data->name);
}

static void usbd_cdc_ncm_disable(struct usbd_class_data *const c_data)
{
	const struct device *dev = usbd_class_get_private(c_data);
	struct cdc_ncm_eth_data *data = dev->data;

	atomic_clear_bit(&data->state, CDC_NCM_DATA_IFACE_ENABLED);
	atomic_clear_bit(&data->state, CDC_NCM_CLASS_SUSPENDED);
	net_if_carrier_off(data->iface);
	cdc_ncm_tx_drop(data);

	LOG_INF("Disabled %s", c_data->name);
}

/* The carrier stays on while suspended: the host keeps alternate 1 selected and resumes into it, so
 * dropping it would make every consumer of the interface down event renew its addresses. The cost:
 * a cable pull that the controller reports as a plain suspend (no reset, no alternate 0) leaves the
 * carrier on until the next bus reset.
 */
static void usbd_cdc_ncm_suspended(struct usbd_class_data *const c_data)
{
	const struct device *dev = usbd_class_get_private(c_data);
	struct cdc_ncm_eth_data *data = dev->data;

	/* With tx_lock held, so that a sender that tested the bit does not append after it is
	 * set. The give wakes a sender that waits for a transfer in flight: it tests the bit
	 * again and returns -EBUSY. A give left over after resume only ends one wait early, the
	 * senders test their condition again and wait on.
	 */
	k_mutex_lock(&data->tx_lock, K_FOREVER);
	atomic_set_bit(&data->state, CDC_NCM_CLASS_SUSPENDED);
	k_mutex_unlock(&data->tx_lock);
	k_sem_give(&data->sync_sem);
}

static void usbd_cdc_ncm_resumed(struct usbd_class_data *const c_data)
{
	const struct device *dev = usbd_class_get_private(c_data);
	struct cdc_ncm_eth_data *data = dev->data;

	atomic_clear_bit(&data->state, CDC_NCM_CLASS_SUSPENDED);

	/* An NTB kept by cdc_ncm_tx_kick() goes out now, then the sender may send again. */
	k_mutex_lock(&data->tx_lock, K_FOREVER);
	(void)cdc_ncm_tx_kick_filled(c_data, data);
	k_mutex_unlock(&data->tx_lock);
	cdc_ncm_fast_tx_ready(dev, data);
}

static int usbd_cdc_ncm_ctd(struct usbd_class_data *const c_data,
			    const struct usb_setup_packet *const setup,
			    const struct net_buf *const buf)
{
	if (setup->wLength && (buf == NULL)) {
		if (setup->RequestType.recipient == USB_REQTYPE_RECIPIENT_INTERFACE &&
		    setup->bRequest == SET_NTB_INPUT_SIZE &&
		    (setup->wLength == 4 || setup->wLength == 8)) {
			/* Data OUT can be received */
			return 0;
		}

		LOG_DBG("bmRequestType 0x%02x bRequest 0x%02x wLength %u unsupported",
			setup->bmRequestType, setup->bRequest, setup->wLength);
		return -ENOTSUP;
	}

	if (setup->RequestType.recipient == USB_REQTYPE_RECIPIENT_INTERFACE) {
		if (setup->bRequest == SET_ETHERNET_PACKET_FILTER) {
			LOG_DBG("bRequest 0x%02x (%s) not implemented",
				setup->bRequest, "SetPacketFilter");
			return 0;
		}

		if (setup->bRequest == SET_NTB_INPUT_SIZE) {
			LOG_DBG("bRequest 0x%02x (%s) not implemented",
				setup->bRequest, "SetNtbInputSize");
			return 0;
		}

		if (setup->bRequest == SET_NTB_FORMAT) {
			LOG_DBG("bRequest 0x%02x (%s) not implemented",
				setup->bRequest, "SetNtbFormat");
			return 0;
		}
	}

	LOG_DBG("bmRequestType 0x%02x bRequest 0x%02x unsupported",
		setup->bmRequestType, setup->bRequest);
	return -ENOTSUP;
}

static struct net_buf *cdc_ncm_cth_response(struct usbd_class_data *const c_data,
					    const struct usb_setup_packet *const setup,
					    const void *data, uint16_t data_len)
{
	struct net_buf *buf;
	uint16_t len = MIN(setup->wLength, data_len);

	buf = usbd_ep_ctrl_data_in_alloc(usbd_class_get_ctx(c_data), len);
	if (buf == NULL) {
		return NULL;
	}

	net_buf_add_mem(buf, data, len);
	return buf;
}

static struct net_buf *usbd_cdc_ncm_cth(struct usbd_class_data *const c_data,
					const struct usb_setup_packet *const setup)
{
	LOG_DBG("%d: %d %d %d %d", setup->RequestType.type, setup->bRequest,
		setup->wLength, setup->wIndex, setup->wValue);

	if (setup->RequestType.type != USB_REQTYPE_TYPE_CLASS) {
		return NULL;
	}

	switch (setup->bRequest) {
	case GET_NTB_PARAMETERS: {
		struct ntb_parameters ntb_params = {
			.wLength = sys_cpu_to_le16(sizeof(struct ntb_parameters)),
			.bmNtbFormatsSupported = sys_cpu_to_le16(NTB_FORMAT_SUPPORTED),
			.dwNtbInMaxSize = sys_cpu_to_le32(CDC_NCM_SEND_NTB_MAX_SIZE),
			.wNdbInDivisor = sys_cpu_to_le16(4),
			.wNdbInPayloadRemainder = sys_cpu_to_le16(0),
			.wNdbInAlignment = sys_cpu_to_le16(CDC_NCM_ALIGNMENT),
			.wReserved = sys_cpu_to_le16(0),
			.dwNtbOutMaxSize = sys_cpu_to_le32(CDC_NCM_RECV_NTB_MAX_SIZE),
			.wNdbOutDivisor = sys_cpu_to_le16(4),
			.wNdbOutPayloadRemainder = sys_cpu_to_le16(0),
			.wNdbOutAlignment = sys_cpu_to_le16(CDC_NCM_ALIGNMENT),
			.wNtbOutMaxDatagrams = sys_cpu_to_le16(CDC_NCM_RECV_MAX_DATAGRAMS_PER_NTB),
		};

		LOG_DBG("GET_NTB_PARAMETERS");
		return cdc_ncm_cth_response(c_data, setup, &ntb_params, sizeof(ntb_params));
	}

	case GET_NTB_INPUT_SIZE: {
		struct ntb_input_size input_size = {
			.dwNtbInMaxSize = sys_cpu_to_le32(CDC_NCM_SEND_NTB_MAX_SIZE),
			.wNtbInMaxDatagrams = sys_cpu_to_le16(CDC_NCM_SEND_MAX_DATAGRAMS_PER_NTB),
			.wReserved = sys_cpu_to_le16(0),
		};

		LOG_DBG("GET_NTB_INPUT_SIZE");
		return cdc_ncm_cth_response(c_data, setup, &input_size, sizeof(input_size));
	}

	default:
		LOG_DBG("bRequest 0x%02x not supported", setup->bRequest);
	}

	return NULL;
}

static int usbd_cdc_ncm_init(struct usbd_class_data *const c_data)
{
	struct usbd_context *uds_ctx = usbd_class_get_ctx(c_data);
	const struct device *dev = usbd_class_get_private(c_data);
	struct cdc_ncm_eth_data *const data = dev->data;
	struct usbd_cdc_ncm_desc *desc = data->desc;
	uint8_t if_num = desc->if0.bInterfaceNumber;

	/* Update relevant b*Interface fields */
	desc->iad.bFirstInterface = if_num;
	desc->if0_union.bControlInterface = if_num;
	desc->if0_union.bSubordinateInterface0 = if_num + 1;

	LOG_DBG("CDC NCM class initialized");

	if (desc->if0_ecm.iMACAddress == 0) {
		if (usbd_add_descriptor(uds_ctx, data->mac_desc_data)) {
			LOG_ERR("Failed to add iMACAddress string descriptor");
		} else {
			desc->if0_ecm.iMACAddress = usbd_str_desc_get_idx(data->mac_desc_data);
		}
	}

	return 0;
}

static void usbd_cdc_ncm_shutdown(struct usbd_class_data *const c_data)
{
	const struct device *dev = usbd_class_get_private(c_data);
	struct cdc_ncm_eth_data *const data = dev->data;
	struct usbd_cdc_ncm_desc *desc = data->desc;

	desc->if0_ecm.iMACAddress = 0;
	/* Unregistering before usbd_init() shuts down a class that never added it. */
	if (sys_dnode_is_linked(&data->mac_desc_data->node)) {
		sys_dlist_remove(&data->mac_desc_data->node);
	}
}

static const void *usbd_cdc_ncm_get_desc(struct usbd_class_data *const c_data,
					 const enum usbd_speed speed)
{
	const struct device *dev = usbd_class_get_private(c_data);
	struct cdc_ncm_eth_data *const data = dev->data;

	if (USBD_SUPPORTS_HIGH_SPEED && speed == USBD_SPEED_HS) {
		return data->hs_desc;
	}

	return data->fs_desc;
}

static int cdc_ncm_send(const struct device *dev, struct net_pkt *const pkt)
{
	struct cdc_ncm_eth_data *const data = dev->data;
	struct usbd_class_data *c_data = data->c_data;
	size_t len = net_pkt_get_len(pkt);
	int ret;

	if (len > NET_ETH_MAX_FRAME_SIZE) {
		LOG_WRN("Trying to send too large packet, drop");
		return -ENOMEM;
	}

	if (!atomic_test_bit(&data->state, CDC_NCM_DATA_IFACE_ENABLED) ||
	    !atomic_test_bit(&data->state, CDC_NCM_IFACE_UP)) {
		LOG_DBG("Configuration is not enabled or interface not ready (%d / %d)",
			atomic_test_bit(&data->state, CDC_NCM_DATA_IFACE_ENABLED),
			atomic_test_bit(&data->state, CDC_NCM_IFACE_UP));
		return -EACCES;
	}

	k_mutex_lock(&data->tx_lock, K_FOREVER);

	/* Tested with the lock held, and again after every wait below, so that no frame is appended
	 * once CDC_NCM_CLASS_SUSPENDED is set: one kept for resume would be sent after the error.
	 */
	if (atomic_test_bit(&data->state, CDC_NCM_CLASS_SUSPENDED)) {
		ret = -EBUSY;
		goto out;
	}

	while (data->tx_ntb == NULL || !cdc_ncm_ntb_fits(data, len)) {
		if (data->tx_ntb == NULL) {
			data->tx_ntb = cdc_ncm_ntb_alloc(c_data, data);
			if (data->tx_ntb != NULL) {
				continue;
			}
			if (data->tx_inflight == 0U) {
				LOG_ERR("Failed to allocate buffer");
				ret = -ENOMEM;
				goto out;
			}
		} else if (data->tx_inflight < CDC_NCM_SEND_NTB_BUFFERS) {
			ret = cdc_ncm_tx_kick(c_data, data, CDC_NCM_SEND_NTB_BUFFERS);
			if (ret) {
				goto out;
			}
			continue;
		}

		/* NTB full or no buffer left: wait for the transfer in flight. */
		k_mutex_unlock(&data->tx_lock);
		ret = k_sem_take(&data->sync_sem, CDC_NCM_TX_TIMEOUT);
		k_mutex_lock(&data->tx_lock, K_FOREVER);

		if (ret != 0) {
			LOG_DBG("IN transfer did not complete, drop");
			ret = -EAGAIN;
			goto out;
		}

		if (!atomic_test_bit(&data->state, CDC_NCM_DATA_IFACE_ENABLED)) {
			ret = -EACCES;
			goto out;
		}

		if (atomic_test_bit(&data->state, CDC_NCM_CLASS_SUSPENDED)) {
			ret = -EBUSY;
			goto out;
		}
	}

	ret = cdc_ncm_ntb_append(data, pkt, len);
	if (ret == 0) {
		/* Immediately if idle, else on completion of the last one in flight. */
		ret = cdc_ncm_tx_kick_filled(c_data, data);
		if (ret == -EPERM) {
			/* The USB device core refuses transfers while the bus is suspended: the
			 * frame is in the kept NTB, resumed() queues it.
			 */
			ret = 0;
		}
	}

out:
	k_mutex_unlock(&data->tx_lock);

	return ret;
}

#ifdef CONFIG_USBD_CDC_NCM_FAST
BUILD_ASSERT(CDC_NCM_SEND_MAX_DATAGRAMS_PER_NTB > 1,
	     "the fast send needs an IN NTB for more than one datagram");

/* Append the frame as cdc_ncm_ntb_append() does, from two pieces. */
static void cdc_ncm_ntb_append_frame(struct cdc_ncm_eth_data *const data,
				     const struct usbd_cdc_ncm_frame *const frame)
{
	struct net_buf *buf = data->tx_ntb;
	union send_ntb *ntb = (union send_ntb *)buf->data;
	const uint16_t start = ROUND_UP(buf->len, CDC_NCM_ALIGNMENT);
	const uint16_t len = frame->l1 + frame->l2;

	memset(net_buf_add(buf, start - buf->len), 0, start - buf->len);
	memcpy(net_buf_add(buf, frame->l1), frame->b1, frame->l1);
	if (frame->l2 != 0U) {
		memcpy(net_buf_add(buf, frame->l2), frame->b2, frame->l2);
	}

	ntb->ndp_datagram[data->tx_count].wDatagramIndex = sys_cpu_to_le16(start);
	ntb->ndp_datagram[data->tx_count].wDatagramLength = sys_cpu_to_le16(len);
	data->tx_count++;
}

int usbd_cdc_ncm_send_frames(const struct device *dev, const struct usbd_cdc_ncm_frame *frames,
			     unsigned int n)
{
	struct cdc_ncm_eth_data *const data = dev->data;
	struct usbd_class_data *c_data = data->c_data;
	unsigned int taken = 0U;
	int ret = 0;
	int err;

	if (!atomic_test_bit(&data->state, CDC_NCM_DATA_IFACE_ENABLED) ||
	    !atomic_test_bit(&data->state, CDC_NCM_IFACE_UP)) {
		return -EACCES;
	}

	k_mutex_lock(&data->tx_lock, K_FOREVER);
	/* With the lock held: no frame is appended once CDC_NCM_CLASS_SUSPENDED is set. */
	if (atomic_test_bit(&data->state, CDC_NCM_CLASS_SUSPENDED)) {
		k_mutex_unlock(&data->tx_lock);
		return 0;
	}
	while (taken < n) {
		const size_t len = (size_t)frames[taken].l1 + frames[taken].l2;

		if (len > NET_ETH_MAX_FRAME_SIZE) {
			ret = taken == 0U ? -EMSGSIZE : 0;
			break;
		}
		if (data->tx_ntb == NULL) {
			data->tx_ntb = cdc_ncm_ntb_alloc(c_data, data);
			if (data->tx_ntb == NULL) {
				break;
			}
		}
		if (!cdc_ncm_ntb_fits(data, len)) {
			if (data->tx_inflight >= CDC_NCM_SEND_NTB_BUFFERS) {
				break;
			}
			err = cdc_ncm_tx_kick(c_data, data, CDC_NCM_SEND_NTB_BUFFERS);
			if (err != 0) {
				ret = (taken == 0U && err != -EPERM) ? -EACCES : 0;
				break;
			}
			continue;
		}
		cdc_ncm_ntb_append_frame(data, &frames[taken]);
		taken++;
	}
	/* Immediately if idle, else on completion of the last one in flight. */
	err = cdc_ncm_tx_kick_filled(c_data, data);
	if (err != 0 && err != -EPERM && taken == 0U) {
		ret = -EACCES;
	}
	k_mutex_unlock(&data->tx_lock);

	return ret < 0 ? ret : (int)taken;
}

unsigned int usbd_cdc_ncm_tx_free(const struct device *dev)
{
	struct cdc_ncm_eth_data *const data = dev->data;
	const size_t slot = ROUND_UP(NET_ETH_MAX_FRAME_SIZE, CDC_NCM_ALIGNMENT);
	size_t used = sizeof(struct nth16) + sizeof(struct ndp16) +
		      (CDC_NCM_SEND_MAX_DATAGRAMS_PER_NTB + 1) * sizeof(struct ndp16_datagram);
	unsigned int count = 0U;

	if (atomic_test_bit(&data->state, CDC_NCM_CLASS_SUSPENDED)) {
		return 0U;
	}

	k_mutex_lock(&data->tx_lock, K_FOREVER);
	if (data->tx_ntb != NULL) {
		used = data->tx_ntb->len;
		count = data->tx_count;
	} else {
		/* An empty NTB is only free when the pool has one: try it (the lock keeps others off). */
		struct net_buf *probe = cdc_ncm_buf_alloc(cdc_ncm_get_bulk_in(data->c_data));

		if (probe == NULL) {
			k_mutex_unlock(&data->tx_lock);
			return 0U;
		}
		net_buf_unref(probe);
	}
	k_mutex_unlock(&data->tx_lock);

	return MIN(CDC_NCM_SEND_MAX_DATAGRAMS_PER_NTB - count,
		   (CDC_NCM_SEND_NTB_MAX_SIZE - ROUND_UP(used, CDC_NCM_ALIGNMENT)) / slot);
}

int usbd_cdc_ncm_fast_set(const struct device *dev, usbd_cdc_ncm_rx_hook_t rx_hook,
			  usbd_cdc_ncm_tx_ready_t tx_ready, void *user)
{
	struct cdc_ncm_eth_data *const data = dev->data;
	const bool set = rx_hook != NULL || tx_ready != NULL;
	int ret = 0;

	k_mutex_lock(&data->fast_lock, K_FOREVER);
	if (set && (data->rx_hook != NULL || data->tx_ready != NULL)) {
		ret = -EBUSY;
	} else {
		data->rx_hook = rx_hook;
		data->tx_ready = tx_ready;
		data->fast_user = user;
	}
	k_mutex_unlock(&data->fast_lock);

	return ret;
}
#endif /* CONFIG_USBD_CDC_NCM_FAST */

static int cdc_ncm_set_config(const struct device *dev,
			      struct net_if *iface __unused,
			      const enum ethernet_config_type type,
			      const struct ethernet_config *config)
{
	struct cdc_ncm_eth_data *data = dev->data;

	switch (type) {
	case ETHERNET_CONFIG_TYPE_MAC_ADDRESS:
		memcpy(data->mac_addr, config->mac_address.addr,
		       sizeof(data->mac_addr));
		return 0;
	case ETHERNET_CONFIG_TYPE_PROMISC_MODE:
		/* nothing to do */
		return 0;
	default:
		return -ENOTSUP;
	}
}

static enum ethernet_hw_caps cdc_ncm_get_capabilities(const struct device *dev __unused,
						     struct net_if *iface __unused)
{
	ARG_UNUSED(dev);

	return ETHERNET_LINK_10BASE | ETHERNET_PROMISC_MODE;
}

static int cdc_ncm_iface_start(const struct device *dev, struct net_if *iface)
{
	struct cdc_ncm_eth_data *data = dev->data;

	LOG_DBG("Start interface %d", net_if_get_by_iface(iface));

	atomic_set_bit(&data->state, CDC_NCM_IFACE_UP);

	if (atomic_test_bit(&data->state, CDC_NCM_DATA_IFACE_ENABLED)) {
		net_if_carrier_on(iface);
		(void)k_work_reschedule(&data->notif_work, K_MSEC(1));
	}

	return 0;
}

static int cdc_ncm_iface_stop(const struct device *dev, struct net_if *iface)
{
	struct cdc_ncm_eth_data *data = dev->data;

	LOG_DBG("Stop interface %d", net_if_get_by_iface(iface));

	atomic_clear_bit(&data->state, CDC_NCM_IFACE_UP);

	if (atomic_test_bit(&data->state, CDC_NCM_DATA_IFACE_ENABLED)) {
		(void)k_work_reschedule(&data->notif_work, K_MSEC(1));
	}

	return 0;
}

static void cdc_ncm_iface_init(struct net_if *const iface)
{
	const struct device *dev = net_if_get_device(iface);
	struct cdc_ncm_eth_data *data = dev->data;

	data->iface = iface;
	ethernet_init(iface);
	net_if_set_link_addr(iface, data->mac_addr,
			     sizeof(data->mac_addr),
			     NET_LINK_ETHERNET);

	net_if_carrier_off(iface);

	LOG_DBG("CDC NCM interface initialized");
}

static int usbd_cdc_ncm_preinit(const struct device *dev)
{
	struct cdc_ncm_eth_data *data = dev->data;

	k_work_init_delayable(&data->notif_work, send_notification_work);

	if (sys_get_le48(data->mac_addr) == sys_cpu_to_le48(0)) {
		gen_random_mac(data->mac_addr, 0, 0, 0);
	}

	LOG_DBG("CDC NCM device initialized");

	return 0;
}

static const struct usbd_class_api usbd_cdc_ncm_api = {
	.request = usbd_cdc_ncm_request,
	.update = usbd_cdc_ncm_update,
	.enable = usbd_cdc_ncm_enable,
	.disable = usbd_cdc_ncm_disable,
	.suspended = usbd_cdc_ncm_suspended,
	.resumed = usbd_cdc_ncm_resumed,
	.control_to_dev = usbd_cdc_ncm_ctd,
	.control_to_host = usbd_cdc_ncm_cth,
	.init = usbd_cdc_ncm_init,
	.shutdown = usbd_cdc_ncm_shutdown,
	.get_desc = usbd_cdc_ncm_get_desc,
};

static const struct ethernet_api cdc_ncm_eth_api = {
	.iface_api.init = cdc_ncm_iface_init,
	.set_config = cdc_ncm_set_config,
	.get_capabilities = cdc_ncm_get_capabilities,
	.send = cdc_ncm_send,
	.start = cdc_ncm_iface_start,
	.stop = cdc_ncm_iface_stop,
};

#define CDC_NCM_DEFINE_DESCRIPTOR(n)						\
static struct usbd_cdc_ncm_desc cdc_ncm_desc_##n = {				\
	.iad = {								\
		.bLength = sizeof(struct usb_association_descriptor),		\
		.bDescriptorType = USB_DESC_INTERFACE_ASSOC,			\
		.bFirstInterface = 0,						\
		.bInterfaceCount = 0x02,					\
		.bFunctionClass = USB_BCC_CDC_CONTROL,				\
		.bFunctionSubClass = NCM_SUBCLASS,				\
		.bFunctionProtocol = 0,						\
		.iFunction = 0,							\
	},									\
										\
	.if0 = {								\
		.bLength = sizeof(struct usb_if_descriptor),			\
		.bDescriptorType = USB_DESC_INTERFACE,				\
		.bInterfaceNumber = 0,						\
		.bAlternateSetting = 0,						\
		.bNumEndpoints = 1,						\
		.bInterfaceClass = USB_BCC_CDC_CONTROL,				\
		.bInterfaceSubClass = NCM_SUBCLASS,				\
		.bInterfaceProtocol = 0,					\
		.iInterface = 0,						\
	},									\
										\
	.if0_header = {								\
		.bFunctionLength = sizeof(struct cdc_header_descriptor),	\
		.bDescriptorType = USB_DESC_CS_INTERFACE,			\
		.bDescriptorSubtype = HEADER_FUNC_DESC,				\
		.bcdCDC = sys_cpu_to_le16(USB_SRN_1_1),				\
	},									\
										\
	.if0_union = {								\
		.bFunctionLength = sizeof(struct cdc_union_descriptor),		\
		.bDescriptorType = USB_DESC_CS_INTERFACE,			\
		.bDescriptorSubtype = UNION_FUNC_DESC,				\
		.bControlInterface = 0,						\
		.bSubordinateInterface0 = 1,					\
	},									\
										\
	.if0_ecm = {								\
		.bFunctionLength = sizeof(struct cdc_ecm_descriptor),		\
		.bDescriptorType = USB_DESC_CS_INTERFACE,			\
		.bDescriptorSubtype = ETHERNET_FUNC_DESC,			\
		.iMACAddress = 0,						\
		.bmEthernetStatistics = sys_cpu_to_le32(0),			\
		.wMaxSegmentSize = sys_cpu_to_le16(NET_ETH_MAX_FRAME_SIZE),	\
		.wNumberMCFilters = sys_cpu_to_le16(0),				\
		.bNumberPowerFilters = 0,					\
	},									\
										\
	.if0_ncm = {								\
		.bFunctionLength = sizeof(struct cdc_ncm_descriptor),		\
		.bDescriptorType = USB_DESC_CS_INTERFACE,			\
		.bDescriptorSubtype = ETHERNET_FUNC_DESC_NCM,			\
		.bcdNcmVersion = sys_cpu_to_le16(0x100),			\
		.bmNetworkCapabilities = USB_CDC_NCM_NCAP_ETH_FILTER,		\
	},									\
										\
	.if0_int_ep = {								\
		.bLength = sizeof(struct usb_ep_descriptor),			\
		.bDescriptorType = USB_DESC_ENDPOINT,				\
		.bEndpointAddress = 0x81,					\
		.bmAttributes = USB_EP_TYPE_INTERRUPT,				\
		.wMaxPacketSize = sys_cpu_to_le16(CDC_NCM_EP_MPS_INT),		\
		.bInterval = CDC_NCM_FS_INT_EP_INTERVAL,			\
	},									\
										\
	.if0_hs_int_ep = {							\
		.bLength = sizeof(struct usb_ep_descriptor),			\
		.bDescriptorType = USB_DESC_ENDPOINT,				\
		.bEndpointAddress = 0x82,					\
		.bmAttributes = USB_EP_TYPE_INTERRUPT,				\
		.wMaxPacketSize = sys_cpu_to_le16(CDC_NCM_EP_MPS_INT),		\
		.bInterval = CDC_NCM_HS_INT_EP_INTERVAL,			\
	},									\
										\
	.if1_0 = {								\
		.bLength = sizeof(struct usb_if_descriptor),			\
		.bDescriptorType = USB_DESC_INTERFACE,				\
		.bInterfaceNumber = 1,						\
		.bAlternateSetting = 0,						\
		.bNumEndpoints = 0,						\
		.bInterfaceClass = USB_BCC_CDC_DATA,				\
		.bInterfaceSubClass = 0,					\
		.bInterfaceProtocol = NCM_DATA_PROTOCOL,			\
		.iInterface = 0,						\
	},									\
										\
	.if1_1 = {								\
		.bLength = sizeof(struct usb_if_descriptor),			\
		.bDescriptorType = USB_DESC_INTERFACE,				\
		.bInterfaceNumber = 1,						\
		.bAlternateSetting = 1,						\
		.bNumEndpoints = 2,						\
		.bInterfaceClass = USB_BCC_CDC_DATA,				\
		.bInterfaceSubClass = 0,					\
		.bInterfaceProtocol = NCM_DATA_PROTOCOL,			\
		.iInterface = 0,						\
	},									\
										\
	.if1_1_in_ep = {							\
		.bLength = sizeof(struct usb_ep_descriptor),			\
		.bDescriptorType = USB_DESC_ENDPOINT,				\
		.bEndpointAddress = 0x81,					\
		.bmAttributes = USB_EP_TYPE_BULK,				\
		.wMaxPacketSize = sys_cpu_to_le16(64U),				\
		.bInterval = 0,							\
	},									\
										\
	.if1_1_out_ep = {							\
		.bLength = sizeof(struct usb_ep_descriptor),			\
		.bDescriptorType = USB_DESC_ENDPOINT,				\
		.bEndpointAddress = 0x01,					\
		.bmAttributes = USB_EP_TYPE_BULK,				\
		.wMaxPacketSize = sys_cpu_to_le16(64U),				\
		.bInterval = 0,							\
	},									\
										\
	.if1_1_hs_in_ep = {							\
		.bLength = sizeof(struct usb_ep_descriptor),			\
		.bDescriptorType = USB_DESC_ENDPOINT,				\
		.bEndpointAddress = 0x82,					\
		.bmAttributes = USB_EP_TYPE_BULK,				\
		.wMaxPacketSize = sys_cpu_to_le16(512U),			\
		.bInterval = 0,							\
	},									\
										\
	.if1_1_hs_out_ep = {							\
		.bLength = sizeof(struct usb_ep_descriptor),			\
		.bDescriptorType = USB_DESC_ENDPOINT,				\
		.bEndpointAddress = 0x02,					\
		.bmAttributes = USB_EP_TYPE_BULK,				\
		.wMaxPacketSize = sys_cpu_to_le16(512U),			\
		.bInterval = 0,							\
	},									\
										\
	.nil_desc = {								\
		.bLength = 0,							\
		.bDescriptorType = 0,						\
	},									\
};										\
										\
const static struct usb_desc_header *const cdc_ncm_fs_desc_##n[] = {		\
	(struct usb_desc_header *) &cdc_ncm_desc_##n.iad,			\
	(struct usb_desc_header *) &cdc_ncm_desc_##n.if0,			\
	(struct usb_desc_header *) &cdc_ncm_desc_##n.if0_header,		\
	(struct usb_desc_header *) &cdc_ncm_desc_##n.if0_union,			\
	(struct usb_desc_header *) &cdc_ncm_desc_##n.if0_ecm,			\
	(struct usb_desc_header *) &cdc_ncm_desc_##n.if0_ncm,			\
	(struct usb_desc_header *) &cdc_ncm_desc_##n.if0_int_ep,		\
	(struct usb_desc_header *) &cdc_ncm_desc_##n.if1_0,			\
	(struct usb_desc_header *) &cdc_ncm_desc_##n.if1_1,			\
	(struct usb_desc_header *) &cdc_ncm_desc_##n.if1_1_in_ep,		\
	(struct usb_desc_header *) &cdc_ncm_desc_##n.if1_1_out_ep,		\
	(struct usb_desc_header *) &cdc_ncm_desc_##n.nil_desc,			\
};										\
										\
const static struct usb_desc_header *const cdc_ncm_hs_desc_##n[] = {		\
	(struct usb_desc_header *) &cdc_ncm_desc_##n.iad,			\
	(struct usb_desc_header *) &cdc_ncm_desc_##n.if0,			\
	(struct usb_desc_header *) &cdc_ncm_desc_##n.if0_header,		\
	(struct usb_desc_header *) &cdc_ncm_desc_##n.if0_union,			\
	(struct usb_desc_header *) &cdc_ncm_desc_##n.if0_ecm,			\
	(struct usb_desc_header *) &cdc_ncm_desc_##n.if0_ncm,			\
	(struct usb_desc_header *) &cdc_ncm_desc_##n.if0_hs_int_ep,		\
	(struct usb_desc_header *) &cdc_ncm_desc_##n.if1_0,			\
	(struct usb_desc_header *) &cdc_ncm_desc_##n.if1_1,			\
	(struct usb_desc_header *) &cdc_ncm_desc_##n.if1_1_hs_in_ep,		\
	(struct usb_desc_header *) &cdc_ncm_desc_##n.if1_1_hs_out_ep,		\
	(struct usb_desc_header *) &cdc_ncm_desc_##n.nil_desc,			\
}

#define USBD_CDC_NCM_DT_DEVICE_DEFINE(n)					\
	CDC_NCM_DEFINE_DESCRIPTOR(n);						\
	USBD_DESC_STRING_DEFINE(mac_desc_data_##n,				\
				DT_INST_PROP(n, remote_mac_address),		\
				USBD_DUT_STRING_INTERFACE);			\
										\
	USBD_DEFINE_CLASS(cdc_ncm_##n,						\
			  &usbd_cdc_ncm_api,					\
			  (void *)DEVICE_DT_GET(DT_DRV_INST(n)), NULL);		\
										\
	static struct cdc_ncm_eth_data eth_data_##n = {				\
		.c_data = &cdc_ncm_##n,						\
		.mac_addr = DT_INST_PROP_OR(n, local_mac_address, {0}),		\
		.tx_lock = Z_MUTEX_INITIALIZER(eth_data_##n.tx_lock),		\
		.sync_sem = Z_SEM_INITIALIZER(eth_data_##n.sync_sem, 0, 1),	\
		CDC_NCM_FAST_INIT(n)						\
		.mac_desc_data = &mac_desc_data_##n,				\
		.desc = &cdc_ncm_desc_##n,					\
		.fs_desc = cdc_ncm_fs_desc_##n,					\
		.hs_desc = cdc_ncm_hs_desc_##n,					\
	};									\
										\
	ETH_NET_DEVICE_DT_INST_DEFINE(n, usbd_cdc_ncm_preinit, NULL,		\
		&eth_data_##n, NULL,						\
		CONFIG_ETH_INIT_PRIORITY,					\
		&cdc_ncm_eth_api,						\
		NET_ETH_MTU);

DT_INST_FOREACH_STATUS_OKAY(USBD_CDC_NCM_DT_DEVICE_DEFINE);
