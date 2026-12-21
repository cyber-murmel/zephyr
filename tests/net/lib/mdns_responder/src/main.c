/*
 * Copyright (c) 2024 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_LEVEL LOG_LEVEL_DBG
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(mdns_resp_test);

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <ipv6.h>

#include <zephyr/net/dns_sd.h>
#include <zephyr/net/dummy.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/mdns_responder.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/net_event.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/udp.h>
#include <zephyr/ztest.h>

#include "dns_pack.h"

#define NULL_CHAR_SIZE 1
#define EXT_RECORDS_NUM 3
#define MAX_RESP_PKTS 8
#define MAX_TXT_SIZE 128
#define RESPONSE_TIMEOUT (K_MSEC(250))

struct service_info {
	bool used;
	char instance[DNS_SD_INSTANCE_MAX_SIZE + NULL_CHAR_SIZE];
	char service[DNS_SD_SERVICE_MAX_SIZE + NULL_CHAR_SIZE];
	char proto[DNS_SD_PROTO_SIZE + NULL_CHAR_SIZE];
	char domain[DNS_SD_DOMAIN_MAX_SIZE + NULL_CHAR_SIZE];
	char text[MAX_TXT_SIZE];
	uint16_t port;
	struct dns_sd_rec *record;
};

static struct net_if *iface1;

static struct net_if_test {
	uint8_t idx; /* not used for anything, just a dummy value */
	uint8_t mac_addr[sizeof(struct net_eth_addr)];
	struct net_linkaddr ll_addr;
} net_iface1_data;

static const uint8_t ipv6_hdr_start[] = {
0x60, 0x05, 0xe7, 0x00
};

static const uint8_t ipv6_hdr_rest[] = {
0x11, 0xff, 0xfe, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x9f, 0x74, 0x88,
0x9c, 0x1b, 0x44, 0x72, 0x39, 0xff, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xfb
};

static const uint8_t dns_sd_service_enumeration_query[] = {
0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x09,
0x5f, 0x73, 0x65, 0x72, 0x76, 0x69, 0x63, 0x65, 0x73, 0x07, 0x5f, 0x64, 0x6e,
0x73, 0x2d, 0x73, 0x64, 0x04, 0x5f, 0x75, 0x64, 0x70, 0x05, 0x6c, 0x6f, 0x63,
0x61, 0x6c, 0x00, 0x00, 0x0c, 0x00, 0x01
};

static const uint8_t service_enum_start[] = {
0x00, 0x00, 0x84, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x09,
0x5f, 0x73, 0x65, 0x72, 0x76, 0x69, 0x63, 0x65, 0x73, 0x07, 0x5f, 0x64, 0x6e,
0x73, 0x2d, 0x73, 0x64, 0x04, 0x5f, 0x75, 0x64, 0x70, 0x05, 0x6c, 0x6f, 0x63,
0x61, 0x6c, 0x00, 0x00, 0x0c, 0x00, 0x01, 0x00, 0x00, 0x11, 0x94
};

static const uint8_t payload_bar_udp_local[] = {
0x00, 0x0c, 0x04, 0x5f, 0x62, 0x61, 0x72, 0x04, 0x5f, 0x75, 0x64, 0x70, 0xc0,
0x23
};

static const uint8_t payload_custom_tcp_local[] = {
0x00, 0x0f, 0x07, 0x5f, 0x63, 0x75, 0x73, 0x74, 0x6f, 0x6d, 0x04,
0x5f, 0x74, 0x63, 0x70, 0xc0, 0x23
};

static const uint8_t payload_foo_tcp_local[] = {
0x00, 0x0c, 0x04, 0x5f, 0x66, 0x6f, 0x6f, 0x04, 0x5f, 0x74, 0x63, 0x70, 0xc0,
0x23
};

static const uint8_t payload_foo_udp_local[] = {
0x00, 0x0c, 0x04, 0x5f, 0x66, 0x6f, 0x6f, 0x04, 0x5f, 0x75, 0x64, 0x70, 0xc0,
0x23
};

static uint8_t mdns_server_ipv6_addr[] = {
0xff, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xfb
};

static struct net_in6_addr ll_addr = {{{
0xfe, 0x80, 0x43, 0xb8, 0, 0, 0, 0, 0x9f, 0x74, 0x88, 0x9c, 0x1b, 0x44, 0x72, 0x39
}}};

static struct net_in6_addr sender_ll_addr = {{{
0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0x9f, 0x74, 0x88, 0x9c, 0x1b, 0x44, 0x72, 0x39
}}};

static struct net_in6_addr extra_addr = { { { 0x20, 0x01, 0x0d, 0xb8, 1, 0, 0, 0,
					      0, 0, 0, 0, 0, 0, 0, 0x1 } } };

static bool test_started;
static struct k_sem wait_data;
static struct net_pkt *response_pkts[MAX_RESP_PKTS];
static size_t responses_count;

/* Count of IGMP membership reports for 224.0.0.251 seen leaving the interface.
 * This lets us verify that a fresh report is actually put on the wire on
 * recovery (an IGMP-snooping switch needs it), not just that the local maddr
 * is flagged as joined.
 */
static int igmp_report_count;

/* Scenario net.mdns.shared_name_probe: the queries (probes) the responder sends, kept apart
 * from its responses, so that the other tests do not see them.
 */
#define MAX_PROBE_PKTS 24
/* A copy of the DNS message: holding the packets would starve the TX pool. */
struct probe_copy {
	uint8_t dns[128];
	size_t len;
};
static struct probe_copy probe_pkts[MAX_PROBE_PKTS];
static size_t probe_count;
#if defined(CONFIG_MDNS_RESPONDER_SHARED_NAME_PROBE)
extern void mdns_test_restart_name_claim(void);
extern bool mdns_test_name_is_claimed(void);
#endif
static struct service_info services[EXT_RECORDS_NUM];
static struct dns_sd_rec records[EXT_RECORDS_NUM];

/*
 * Multi-homed mDNS test topology
 *
 *   iface1 (default route)
 *   iface2 (query ingress)
 *
 * A/AAAA answers must come from iface2 (per-socket BINDTODEVICE), not from
 * net_if_ipv6_select_src_iface() toward the querier.
 */
static struct net_in6_addr mh_iface2_gua = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
					    0x28, 0x61, 0x82, 0x56, 0x28, 0x61, 0x82, 0x56 } } };
						/* 2001:db8::2861:8256:2861:8256 */
static struct net_in6_addr mh_iface2_ll = { { { 0xfe, 0x80, 0, 0, 0, 0, 0, 0,
					    0, 0, 0, 0, 0, 0, 0, 0x2 } } }; /* fe80::2 */
static struct net_in6_addr mh_querier_ll = { { { 0xfe, 0x80, 0, 0, 0, 0, 0, 0,
					      0, 0, 0, 0, 0, 0, 0, 0x99 } } }; /* fe80::99 */
static struct net_in6_addr mh_iface1_prefix = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
						    0, 0, 0, 0, 0, 0, 0, 0 } } };
						    /* 2001:db8::/64 */
static struct net_in6_addr mh_iface2_prefix = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
						    0x28, 0x61, 0x82, 0x56, 0, 0, 0, 0 } } };
						    /* 2001:db8:0:2861:8256::/96 */

/* Capture the first mDNS response pkt while mh_capture_active (see sender_iface). */
static bool mh_capture_active;
static K_SEM_DEFINE(mh_response_sem, 0, 1);
static struct net_pkt *mh_response_pkt;

static void mh_reset_capture(void)
{
	mh_capture_active = false;

	if (mh_response_pkt != NULL) {
		net_pkt_unref(mh_response_pkt);
		mh_response_pkt = NULL;
	}

	while (k_sem_take(&mh_response_sem, K_NO_WAIT) == 0) {
		/* NOP */
	}
}

static bool mh_mdns_udp_pkt(struct net_pkt *pkt)
{
	struct net_udp_hdr *udp;

	if (!IS_ENABLED(CONFIG_NET_UDP) || net_pkt_family(pkt) != NET_AF_INET6) {
		return false;
	}

	udp = net_udp_get_hdr(pkt, NULL);

	return udp != NULL &&
	       (net_ntohs(udp->src_port) == 5353U || net_ntohs(udp->dst_port) == 5353U);
}

static uint8_t *net_iface_get_mac(const struct device *dev)
{
	struct net_if_test *data = dev->data;

	if (data->mac_addr[2] == 0x00) {
		/* 00-00-5E-00-53-xx Documentation RFC 7042 */
		data->mac_addr[0] = 0x00;
		data->mac_addr[1] = 0x00;
		data->mac_addr[2] = 0x5E;
		data->mac_addr[3] = 0x00;
		data->mac_addr[4] = 0x53;
		data->mac_addr[5] = 0x01;
	}

	memcpy(data->ll_addr.addr, data->mac_addr, sizeof(data->mac_addr));
	data->ll_addr.len = 6U;

	return data->mac_addr;
}

static void net_iface_init(struct net_if *iface)
{
	uint8_t *mac = net_iface_get_mac(net_if_get_device(iface));

	net_if_set_link_addr(iface, mac, sizeof(struct net_eth_addr),
			     NET_LINK_ETHERNET);
	net_if_flag_set(iface, NET_IF_IPV6_NO_ND);
}

/* Keeps a DNS query of the responder (QR bit clear) and says whether it was one. */
static bool capture_dns_query(struct net_pkt *pkt)
{
	const uint8_t *dns = pkt->buffer->data + NET_IPV6UDPH_LEN;

	if (pkt->buffer->len < NET_IPV6UDPH_LEN + DNS_MSG_HEADER_SIZE || (dns[2] & 0x80) != 0) {
		return false;
	}

	if (probe_count < MAX_PROBE_PKTS) {
		struct probe_copy *copy = &probe_pkts[probe_count++];

		/* The message may span several fragments. */
		copy->len = net_buf_linearize(copy->dns, sizeof(copy->dns), pkt->buffer,
					      NET_IPV6UDPH_LEN, sizeof(copy->dns));
	}

	return true;
}

static int sender_iface(const struct device *dev, struct net_pkt *pkt)
{
	struct net_ipv6_hdr *hdr;

	if (!pkt->buffer) {
		return -ENODATA;
	}

	if (test_started && net_pkt_family(pkt) == NET_AF_INET) {
		struct net_ipv4_hdr *ip4 = NET_IPV4_HDR(pkt);

		/* Count outgoing IGMP membership reports (the mDNS responder
		 * only joins 224.0.0.251 here, so any IGMP report is for it).
		 */
		if (ip4->proto == NET_IPPROTO_IGMP) {
			igmp_report_count++;
		}

		return 0;
	}

	if (test_started) {
		hdr = NET_IPV6_HDR(pkt);

		/* Answers to a query from port 5353 go to the group; an answer
		 * to a one-off lookup goes back to the querier alone, so both
		 * destinations have to be picked up here.
		 */
		if (net_ipv6_addr_cmp_raw(hdr->dst, mdns_server_ipv6_addr) ||
		    net_ipv6_addr_cmp_raw(hdr->dst, (const uint8_t *)&sender_ll_addr)) {
			if (IS_ENABLED(CONFIG_MDNS_RESPONDER_SHARED_NAME_PROBE) &&
			    capture_dns_query(pkt)) {
				return 0;
			}

			/* Multi-homed test: grab the outgoing mDNS response separately. */
			if (mh_capture_active && mh_response_pkt == NULL &&
			    mh_mdns_udp_pkt(pkt)) {
				net_pkt_ref(pkt);
				mh_response_pkt = pkt;
				k_sem_give(&mh_response_sem);
			} else if (responses_count < MAX_RESP_PKTS) {
				net_pkt_ref(pkt);
				response_pkts[responses_count++] = pkt;
				k_sem_give(&wait_data);
			}
		}
	}

	return 0;
}

static struct dummy_api net_iface_api = {
	.iface_api.init = net_iface_init,
	.send = sender_iface,
};

#define _ETH_L2_LAYER DUMMY_L2
#define _ETH_L2_CTX_TYPE NET_L2_GET_CTX_TYPE(DUMMY_L2)

NET_DEVICE_INIT_INSTANCE(net_iface1_test,
			 "iface1",
			 iface1,
			 NULL,
			 NULL,
			 &net_iface1_data,
			 NULL,
			 CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,
			 &net_iface_api,
			 _ETH_L2_LAYER,
			 _ETH_L2_CTX_TYPE,
			 127);

/* A second interface is used to check that the responder recovers its mDNS
 * multicast groups on interfaces other than the first one. This exercises the
 * interface handling that used to index a per-interface array with a value
 * derived from the interface index.
 */
static struct net_if_test net_iface2_data;

static void net_iface_init2(struct net_if *iface)
{
	struct net_if_test *data = net_if_get_device(iface)->data;

	/* Give the second interface a distinct link address. */
	data->mac_addr[0] = 0x00;
	data->mac_addr[1] = 0x00;
	data->mac_addr[2] = 0x5E;
	data->mac_addr[3] = 0x00;
	data->mac_addr[4] = 0x53;
	data->mac_addr[5] = 0x02;

	net_if_set_link_addr(iface, data->mac_addr, sizeof(struct net_eth_addr),
			     NET_LINK_ETHERNET);
	net_if_flag_set(iface, NET_IF_IPV6_NO_ND);
}

static struct dummy_api net_iface_api2 = {
	.iface_api.init = net_iface_init2,
	.send = sender_iface,
};

NET_DEVICE_INIT_INSTANCE(net_iface2_test,
			 "iface2",
			 iface2,
			 NULL,
			 NULL,
			 &net_iface2_data,
			 NULL,
			 CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,
			 &net_iface_api2,
			 _ETH_L2_LAYER,
			 _ETH_L2_CTX_TYPE,
			 127);

static void *test_setup(void)
{
	struct net_if_addr *ifaddr;
	int idx;

	memset(response_pkts, 0, sizeof(response_pkts));
	memset(services, 0, sizeof(services));
	memset(records, 0, sizeof(records));

	/* Cross assign records and buffers to entries for allocation */
	for (int i = 0; i < EXT_RECORDS_NUM; ++i) {
		services[i].record = &records[i];

		records[i].instance = services[i].instance;
		records[i].service = services[i].service;
		records[i].proto = services[i].proto;
		records[i].domain = services[i].domain;
		records[i].text = services[i].text;
		records[i].port = &services[i].port;
	}

	mdns_responder_set_ext_records(records, EXT_RECORDS_NUM);

	/* The semaphore is there to wait the data to be received. */
	k_sem_init(&wait_data, 0, UINT_MAX);

	iface1 = net_if_get_by_index(1);

	zassert_not_null(iface1, "Iface1 is NULL");

	((struct net_if_test *) net_if_get_device(iface1)->data)->idx =
		net_if_get_by_iface(iface1);

	idx = net_if_get_by_iface(iface1);
	zassert_equal(idx, 1, "Invalid index iface1");

	zassert_not_null(iface1, "Interface 1");

	ifaddr = net_if_ipv6_addr_add(iface1, &ll_addr,
				      NET_ADDR_MANUAL, 0);

	net_ipv6_nbr_add(iface1, &sender_ll_addr, net_if_get_link_addr(iface1), false,
			 NET_IPV6_NBR_STATE_STATIC);

	zassert_not_null(ifaddr, "Failed to add LL-addr");

	/* we need to set the addresses preferred */
	ifaddr->addr_state = NET_ADDR_PREFERRED;

	ifaddr = net_if_ipv6_addr_add(iface1, &extra_addr,
				      NET_ADDR_MANUAL, 0);
	zassert_not_null(ifaddr, "Failed to add second addr");
	ifaddr->addr_state = NET_ADDR_PREFERRED;

	net_if_up(iface1);

	return NULL;
}

static void free_service(struct service_info *service)
{
	service->used = false;
	service->instance[0] = '\0';
	service->service[0] = '\0';
	service->proto[0] = '\0';
	service->domain[0] = '\0';
	service->port = 0;

}

static void free_ext_record(struct dns_sd_rec *rec)
{
	for (int i = 0; i < EXT_RECORDS_NUM; ++i) {
		if (services[i].record == rec) {
			free_service(&services[i]);
			return;
		}
	}
}

/* The responder claims its shared name a second or so after the link came up and announces
 * it, which a test must not mistake for the response it waits for.
 */
static void wait_for_name_claim_and_announcement(void)
{
#if defined(CONFIG_MDNS_RESPONDER_SHARED_NAME_PROBE)
	for (int i = 0; i < 60 && !mdns_test_name_is_claimed(); i++) {
		k_sleep(K_MSEC(50));
	}

	k_sleep(K_MSEC(100));
#endif
}

static void before(void *d)
{
	ARG_UNUSED(d);

	wait_for_name_claim_and_announcement();

	responses_count = 0;
	test_started = true;
}

static void cleanup(void *d)
{
	ARG_UNUSED(d);

	test_started = false;

	for (size_t i = 0; i < responses_count; ++i) {
		if (response_pkts[i]) {
			net_pkt_unref(response_pkts[i]);
			response_pkts[i] = NULL;
		}
	}

	probe_count = 0;

	/* Clear semaphore counter */
	while (k_sem_take(&wait_data, K_NO_WAIT) == 0) {
		/* NOP */
	}

	for (int i = 0; i < EXT_RECORDS_NUM; ++i) {
		if (services[i].used) {
			free_service(&services[i]);
		}
	}

	mh_reset_capture();
}

/* A query from port 5353 is one multicast DNS responder talking to another; a
 * query from anywhere else is a one-off lookup, which RFC 6762 6.7 answers
 * differently. Tests that care say which they are sending.
 */
static void send_msg_from_port(const uint8_t *data, size_t len, uint16_t src_port)
{
	struct net_pkt *pkt;
	int res;

	pkt = net_pkt_alloc_with_buffer(iface1, NET_IPV6UDPH_LEN + len, NET_AF_UNSPEC,
					0, K_FOREVER);
	zassert_not_null(pkt, "PKT is null");

	res = net_pkt_write(pkt, ipv6_hdr_start, sizeof(ipv6_hdr_start));
	zassert_equal(res, 0, "pkt write for header start failed");

	res = net_pkt_write_be16(pkt, len + NET_UDPH_LEN);
	zassert_equal(res, 0, "pkt write for header length failed");

	res = net_pkt_write(pkt, ipv6_hdr_rest, sizeof(ipv6_hdr_rest));
	zassert_equal(res, 0, "pkt write for rest of the header failed");

	res = net_pkt_write_be16(pkt, src_port);
	zassert_equal(res, 0, "pkt write for UDP src port failed");

	res = net_pkt_write_be16(pkt, 5353);
	zassert_equal(res, 0, "pkt write for UDP dst port failed");

	res = net_pkt_write_be16(pkt, len + NET_UDPH_LEN);
	zassert_equal(res, 0, "pkt write for UDP length failed");

	/* to simplify testing checking of UDP checksum is disabled in prj.conf */
	res = net_pkt_write_be16(pkt, 0);
	zassert_equal(res, 0, "net_pkt_write_be16() for UDP checksum failed");

	res = net_pkt_write(pkt, data, len);
	zassert_equal(res, 0, "net_pkt_write() for data failed");

	res = net_recv_data(iface1, pkt);
	zassert_equal(res, 0, "net_recv_data() failed");
}

static void send_msg(const uint8_t *data, size_t len)
{
	send_msg_from_port(data, len, 5353);
}

static struct dns_sd_rec *alloc_ext_record(const char *instance, const char *service,
					   const char *proto, const char *domain, uint8_t *txt,
					   size_t txt_len, uint16_t port)
{
	for (int i = 0; i < EXT_RECORDS_NUM; ++i) {
		if (!services[i].used) {
			services[i].used = true;

			strcpy(services[i].instance, instance);
			strcpy(services[i].service, service);
			strcpy(services[i].proto, proto);
			strcpy(services[i].domain, domain);

			if (txt && txt_len) {
				memcpy(services[i].text, txt, txt_len);
			}

			services[i].port = net_htons(port);
			services[i].record->text_size = txt_len;

			return services[i].record;
		}
	}

	return NULL;
}

static void check_service_type_enum_resp(struct net_pkt *pkt, const uint8_t *payload, size_t len)
{
	int res;

	net_pkt_cursor_init(pkt);

	net_pkt_set_overwrite(pkt, true);
	net_pkt_skip(pkt, NET_IPV6UDPH_LEN);

	res = net_buf_data_match(pkt->cursor.buf, pkt->cursor.pos - pkt->cursor.buf->data,
				 service_enum_start, sizeof(service_enum_start));

	zassert_equal(res, sizeof(service_enum_start),
		      "mDNS content beginning does not match");

	net_pkt_skip(pkt, sizeof(service_enum_start));

	res = net_pkt_get_len(pkt) - net_pkt_get_current_offset(pkt);
	zassert_equal(res, len, "Remaining packet's length does match payload's length");

	res = net_buf_data_match(pkt->cursor.buf, pkt->cursor.pos - pkt->cursor.buf->data, payload,
				 len);
	zassert_equal(res, len, "Payload does not match");
}

/* mDNS responder can advertise only ports that are bound - reuse its own port */
DNS_SD_REGISTER_UDP_SERVICE(foo, "zephyr", "_foo", "local", DNS_SD_EMPTY_TXT, 5353);

ZTEST(test_mdns_responder, test_external_records)
{
	int res;
	struct dns_sd_rec *records[EXT_RECORDS_NUM];

	records[0] = alloc_ext_record("test_rec", "_custom", "_tcp", "local", NULL, 0, 5353);
	zassert_not_null(records[0], "Failed to alloc the record");

	records[1] = alloc_ext_record("foo", "_bar", "_udp", "local", NULL, 0, 5353);
	zassert_not_null(records[1], "Failed to alloc the record");

	records[2] = alloc_ext_record("bar", "_foo", "_tcp", "local", NULL, 0, 5353);
	zassert_not_null(records[2], "Failed to alloc the record");

	/* Request service type enumeration */
	send_msg(dns_sd_service_enumeration_query, sizeof(dns_sd_service_enumeration_query));

	/* Expect 4 packets */
	for (int i = 0; i < 4; ++i) {
		res = k_sem_take(&wait_data, RESPONSE_TIMEOUT);
		zassert_equal(res, 0, "Did not receive a response number %d", i + 1);
	}

	/* Responder always starts with statically allocated services */
	check_service_type_enum_resp(response_pkts[0], payload_foo_udp_local,
				     sizeof(payload_foo_udp_local));

	/* Responder iterates through external records backwards so check responses in LIFO seq. */
	check_service_type_enum_resp(response_pkts[1], payload_foo_tcp_local,
				     sizeof(payload_foo_tcp_local));
	check_service_type_enum_resp(response_pkts[2], payload_bar_udp_local,
				     sizeof(payload_bar_udp_local));
	check_service_type_enum_resp(response_pkts[3], payload_custom_tcp_local,
				     sizeof(payload_custom_tcp_local));

	/* Remove record from the middle */
	free_ext_record(records[1]);

	/* Repeat service type enumeration */
	send_msg(dns_sd_service_enumeration_query, sizeof(dns_sd_service_enumeration_query));

	/* Expect 3 packets */
	for (int i = 0; i < 3; ++i) {
		res = k_sem_take(&wait_data, RESPONSE_TIMEOUT);
		zassert_equal(res, 0, "Did not receive a response number %d", i + 1);
	}

	/* Repeat checks without the removed record */
	check_service_type_enum_resp(response_pkts[4], payload_foo_udp_local,
				     sizeof(payload_foo_udp_local));
	check_service_type_enum_resp(response_pkts[5], payload_foo_tcp_local,
				     sizeof(payload_foo_tcp_local));
	check_service_type_enum_resp(response_pkts[6], payload_custom_tcp_local,
				     sizeof(payload_custom_tcp_local));
}

static void skip_labels(struct net_pkt *pkt)
{
	uint8_t label_len;

	while (true) {
		zassert_ok(net_pkt_read_u8(pkt, &label_len), "net_pkt read failed");
		if (label_len == 0) {
			break;
		}

		if ((label_len & NS_CMPRSFLGS) == NS_CMPRSFLGS) {
			zassert_ok(net_pkt_skip(pkt, 1), "net_pkt skip failed");
			break;
		}

		zassert_ok(net_pkt_skip(pkt, label_len), "net_pkt skip failed");
	}
}

static void validate_label(struct net_pkt *pkt, const char *label, bool last)
{
	uint8_t temp_buf[32];
	uint8_t label_len;

	zassert_ok(net_pkt_read_u8(pkt, &label_len), "net_pkt read failed");
	zassert_equal(label_len, strlen(label), "Invalid label");

	zassert_ok(net_pkt_read(pkt, &temp_buf, label_len), "net_pkt read failed");
	zassert_mem_equal(temp_buf, label, label_len);

	if (last) {
		zassert_ok(net_pkt_read_u8(pkt, &label_len), "net_pkt read failed");
		zassert_equal(label_len, 0, "Invalid label");
	}
}

static void check_basic_query_resp(struct net_pkt *pkt)
{
	struct dns_header resp_header;
	struct dns_rr resp_record;
	struct net_in6_addr resp_addr[2];

	net_pkt_cursor_init(pkt);
	net_pkt_set_overwrite(pkt, true);

	/* Jump to DNS payload */
	zassert_ok(net_pkt_skip(pkt, NET_IPV6UDPH_LEN), "net_pkt skip failed");

	/* Header */
	zassert_ok(net_pkt_read(pkt, &resp_header, sizeof(resp_header)), "net_pkt read failed");
	zassert_equal(net_ntohs(resp_header.ancount), 2, "Invalid record count");

	validate_label(pkt, "zephyr", false);
	validate_label(pkt, "local", true);

	/* First AAAA record */
	zassert_ok(net_pkt_read(pkt, &resp_record, sizeof(resp_record)), "net_pkt read failed");
	zassert_equal(net_ntohs(resp_record.type), DNS_RR_TYPE_AAAA, "Invalid record type");
	zassert_equal(net_ntohs(resp_record.rdlength), sizeof(struct net_in6_addr),
		      "Invalid record len");
	zassert_ok(net_pkt_read(pkt, &resp_addr[0], sizeof(struct net_in6_addr)),
		   "net_pkt read failed");

	/* Second AAAA record */
	skip_labels(pkt);
	zassert_ok(net_pkt_read(pkt, &resp_record, sizeof(resp_record)), "net_pkt read failed");
	zassert_equal(net_ntohs(resp_record.type), DNS_RR_TYPE_AAAA, "Invalid record type");
	zassert_equal(net_ntohs(resp_record.rdlength), sizeof(struct net_in6_addr),
		      "Invalid record len");
	zassert_ok(net_pkt_read(pkt, &resp_addr[1], sizeof(struct net_in6_addr)),
		   "net_pkt read failed");

	/* Verify both addresses belong to the network interface. */
	zassert_false(net_ipv6_addr_cmp(&resp_addr[0], &resp_addr[1]), "Got same address twice");
	zassert_not_null(net_if_ipv6_addr_lookup_by_iface(iface1, &resp_addr[0]),
			 "Address 1 not found");
	zassert_not_null(net_if_ipv6_addr_lookup_by_iface(iface1, &resp_addr[1]),
			 "Address 2 not found");
}

ZTEST(test_mdns_responder, test_basic_query)
{
	static uint8_t zephyr_local_query[] = {
		/* Header */
		0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		/* zephyr.local */
		0x06, 0x7a, 0x65, 0x70, 0x68, 0x79, 0x72, 0x05, 0x6c, 0x6f, 0x63, 0x61, 0x6c, 0x00,
		/* AAAA record */
		0x00, 0x1c, 0x00, 0x01
	};
	int res;

	/* It expects both addresses; test_link_local_* cover the rule that leaves one out. */
	Z_TEST_SKIP_IFDEF(CONFIG_MDNS_RESPONDER_SKIP_LINK_LOCAL);

	/* Send basic mDNS query for zephyr.local */
	send_msg(zephyr_local_query, sizeof(zephyr_local_query));

	/* Expect response */
	res = k_sem_take(&wait_data, RESPONSE_TIMEOUT);
	zassert_ok(res, "Did not receive a response");

	check_basic_query_resp(response_pkts[0]);
}

/* RFC 6762 6.7: a query that did not come from port 5353 is a one-off lookup,
 * and the answer to it has to be one a conventional resolver understands. It
 * repeats the identifier and the question, leaves the cache flush bit clear,
 * and carries a short time to live, because whatever caches it is not a
 * multicast DNS cache.
 */
ZTEST(test_mdns_responder, test_legacy_unicast_query)
{
	static const uint16_t query_id = 0x1234;
	static uint8_t zephyr_local_query[] = {
		/* Header, with an identifier the answer has to repeat */
		0x12, 0x34, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		/* zephyr.local */
		0x06, 0x7a, 0x65, 0x70, 0x68, 0x79, 0x72, 0x05, 0x6c, 0x6f, 0x63, 0x61, 0x6c, 0x00,
		/* AAAA record */
		0x00, 0x1c, 0x00, 0x01
	};
	struct dns_header resp_header;
	struct dns_rr resp_record;
	uint16_t qtype;
	uint16_t qclass;
	struct net_pkt *pkt;

	/* Anything other than 5353 makes this a one-off lookup */
	send_msg_from_port(zephyr_local_query, sizeof(zephyr_local_query), 45678);

	zassert_ok(k_sem_take(&wait_data, RESPONSE_TIMEOUT), "Did not receive a response");

	pkt = response_pkts[0];
	net_pkt_cursor_init(pkt);
	net_pkt_set_overwrite(pkt, true);
	zassert_ok(net_pkt_skip(pkt, NET_IPV6UDPH_LEN), "net_pkt skip failed");

	zassert_ok(net_pkt_read(pkt, &resp_header, sizeof(resp_header)), "net_pkt read failed");
	zassert_equal(net_ntohs(resp_header.id), query_id,
		      "Answer carries id 0x%04x, the query used 0x%04x",
		      net_ntohs(resp_header.id), query_id);
	zassert_equal(net_ntohs(resp_header.qdcount), 1,
		      "Answer does not repeat the question");
	zassert_true(net_ntohs(resp_header.ancount) >= 1, "Answer carries no records");

	/* The repeated question */
	validate_label(pkt, "zephyr", false);
	validate_label(pkt, "local", true);
	zassert_ok(net_pkt_read_be16(pkt, &qtype), "net_pkt read failed");
	zassert_equal(qtype, DNS_RR_TYPE_AAAA, "Repeated question has the wrong type");
	zassert_ok(net_pkt_read_be16(pkt, &qclass), "net_pkt read failed");
	zassert_equal(qclass, DNS_CLASS_IN, "Repeated question has the wrong class");

	/* The first answer, which names the question rather than repeating it */
	skip_labels(pkt);
	zassert_ok(net_pkt_read(pkt, &resp_record, sizeof(resp_record)), "net_pkt read failed");
	zassert_equal(net_ntohs(resp_record.type), DNS_RR_TYPE_AAAA, "Invalid record type");
	zassert_equal(net_ntohs(resp_record.class_), DNS_CLASS_IN,
		      "Answer class is 0x%04x; the cache flush bit does not belong here",
		      net_ntohs(resp_record.class_));
	zassert_true(net_ntohl(resp_record.ttl) <= 10,
		     "Answer TTL is %u, which is too long to hand to a cache that "
		     "knows nothing of multicast DNS", net_ntohl(resp_record.ttl));
}

static void check_basic_dns_sd_query_resp(struct net_pkt *pkt)
{
	struct dns_header resp_header;
	struct dns_rr resp_record;
	struct net_in6_addr resp_addr[2];

	net_pkt_cursor_init(pkt);
	net_pkt_set_overwrite(pkt, true);

	/* Jump to DNS payload */
	zassert_ok(net_pkt_skip(pkt, NET_IPV6UDPH_LEN), "net_pkt skip failed");

	/* Header */
	zassert_ok(net_pkt_read(pkt, &resp_header, sizeof(resp_header)), "net_pkt read failed");
	zassert_equal(net_ntohs(resp_header.ancount), 1, "Invalid record count");
	zassert_equal(net_ntohs(resp_header.arcount), 4, "Invalid record count");

	validate_label(pkt, "_foo", false);
	validate_label(pkt, "_udp", false);
	validate_label(pkt, "local", true);

	/* PTR answer record */
	zassert_ok(net_pkt_read(pkt, &resp_record, sizeof(resp_record)), "net_pkt read failed");
	zassert_equal(net_ntohs(resp_record.type), DNS_RR_TYPE_PTR, "Invalid record type");
	zassert_ok(net_pkt_skip(pkt, net_ntohs(resp_record.rdlength)), "net_pkt skip failed");

	/* TXT additional record */
	skip_labels(pkt);
	zassert_ok(net_pkt_read(pkt, &resp_record, sizeof(resp_record)), "net_pkt read failed");
	zassert_equal(net_ntohs(resp_record.type), DNS_RR_TYPE_TXT, "Invalid record type");
	zassert_ok(net_pkt_skip(pkt, net_ntohs(resp_record.rdlength)), "net_pkt skip failed");

	/* SRV additional record */
	skip_labels(pkt);
	zassert_ok(net_pkt_read(pkt, &resp_record, sizeof(resp_record)), "net_pkt read failed");
	zassert_equal(net_ntohs(resp_record.type), DNS_RR_TYPE_SRV, "Invalid record type");
	zassert_ok(net_pkt_skip(pkt, net_ntohs(resp_record.rdlength)), "net_pkt skip failed");

	/* First AAAA additional record */
	skip_labels(pkt);
	zassert_ok(net_pkt_read(pkt, &resp_record, sizeof(resp_record)), "net_pkt read failed");
	zassert_equal(net_ntohs(resp_record.type), DNS_RR_TYPE_AAAA, "Invalid record type");
	zassert_equal(net_ntohs(resp_record.rdlength), sizeof(struct net_in6_addr),
		      "Invalid record len");
	zassert_ok(net_pkt_read(pkt, &resp_addr[0], sizeof(struct net_in6_addr)),
		   "net_pkt read failed");

	/* Second AAAA additional record */
	skip_labels(pkt);
	zassert_ok(net_pkt_read(pkt, &resp_record, sizeof(resp_record)), "net_pkt read failed");
	zassert_equal(net_ntohs(resp_record.type), DNS_RR_TYPE_AAAA, "Invalid record type");
	zassert_equal(net_ntohs(resp_record.rdlength), sizeof(struct net_in6_addr),
		      "Invalid record len");
	zassert_ok(net_pkt_read(pkt, &resp_addr[1], sizeof(struct net_in6_addr)),
		   "net_pkt read failed");

	/* Verify both addresses belong to the network interface. */
	zassert_false(net_ipv6_addr_cmp(&resp_addr[0], &resp_addr[1]), "Got same address twice");
	zassert_not_null(net_if_ipv6_addr_lookup_by_iface(iface1, &resp_addr[0]),
			 "Address 1 not found");
	zassert_not_null(net_if_ipv6_addr_lookup_by_iface(iface1, &resp_addr[1]),
			 "Address 2 not found");
}

ZTEST(test_mdns_responder, test_basic_dns_sd_query)
{
	static uint8_t dns_sd_query[] = {
		/* Header */
		0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		/* _foo._udp.local */
		0x04, 0x5f, 0x66, 0x6f, 0x6f, 0x04, 0x5f, 0x75, 0x64, 0x70, 0x05, 0x6c,
		0x6f, 0x63, 0x61, 0x6c, 0x00,
		/* PTR record */
		0x00, 0x0c, 0x00, 0x01
	};
	int res;

	/* Send basic DNS SD query  */
	send_msg(dns_sd_query, sizeof(dns_sd_query));

	/* Expect response */
	res = k_sem_take(&wait_data, RESPONSE_TIMEOUT);
	zassert_ok(res, "Did not receive a response");

	check_basic_dns_sd_query_resp(response_pkts[0]);
}

static void check_direct_dns_sd_query_resp(struct net_pkt *pkt, enum dns_rr_type qtype,
					   uint16_t additional_count)
{
	struct dns_header resp_header;
	struct dns_rr resp_record;

	net_pkt_cursor_init(pkt);
	net_pkt_set_overwrite(pkt, true);

	zassert_ok(net_pkt_skip(pkt, NET_IPV6UDPH_LEN), "net_pkt skip failed");
	zassert_ok(net_pkt_read(pkt, &resp_header, sizeof(resp_header)), "net_pkt read failed");
	zassert_equal(net_ntohs(resp_header.ancount), 1, "Invalid answer count");
	zassert_equal(net_ntohs(resp_header.arcount), additional_count,
		      "Invalid additional record count");

	validate_label(pkt, "zephyr", false);
	validate_label(pkt, "_foo", false);
	validate_label(pkt, "_udp", false);
	validate_label(pkt, "local", true);

	zassert_ok(net_pkt_read(pkt, &resp_record, sizeof(resp_record)), "net_pkt read failed");
	zassert_equal(net_ntohs(resp_record.type), qtype, "Invalid record type");
}

ZTEST(test_mdns_responder, test_direct_dns_sd_srv_query)
{
	static const uint8_t query[] = {
		/* Header */
		0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		/* zephyr._foo._udp.local */
		0x06, 0x7a, 0x65, 0x70, 0x68, 0x79, 0x72,
		0x04, 0x5f, 0x66, 0x6f, 0x6f,
		0x04, 0x5f, 0x75, 0x64, 0x70,
		0x05, 0x6c, 0x6f, 0x63, 0x61, 0x6c, 0x00,
		/* SRV record */
		0x00, 0x21, 0x00, 0x01,
	};

	send_msg(query, sizeof(query));

	zassert_ok(k_sem_take(&wait_data, RESPONSE_TIMEOUT), "Did not receive an SRV response");
	check_direct_dns_sd_query_resp(response_pkts[0], DNS_RR_TYPE_SRV, 2U);
}

ZTEST(test_mdns_responder, test_direct_dns_sd_txt_query)
{
	static const uint8_t query[] = {
		/* Header */
		0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		/* zephyr._foo._udp.local */
		0x06, 0x7a, 0x65, 0x70, 0x68, 0x79, 0x72,
		0x04, 0x5f, 0x66, 0x6f, 0x6f,
		0x04, 0x5f, 0x75, 0x64, 0x70,
		0x05, 0x6c, 0x6f, 0x63, 0x61, 0x6c, 0x00,
		/* TXT record */
		0x00, 0x10, 0x00, 0x01,
	};

	send_msg(query, sizeof(query));

	zassert_ok(k_sem_take(&wait_data, RESPONSE_TIMEOUT), "Did not receive a TXT response");
	check_direct_dns_sd_query_resp(response_pkts[0], DNS_RR_TYPE_TXT, 0U);
}

ZTEST(test_mdns_responder, test_service_type_srv_txt_queries_have_no_response)
{
	uint8_t query[] = {
		/* Header */
		0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		/* _foo._udp.local */
		0x04, 0x5f, 0x66, 0x6f, 0x6f,
		0x04, 0x5f, 0x75, 0x64, 0x70,
		0x05, 0x6c, 0x6f, 0x63, 0x61, 0x6c, 0x00,
		/* SRV record, IN class */
		0x00, 0x21, 0x00, 0x01,
	};

	send_msg(query, sizeof(query));
	zassert_equal(k_sem_take(&wait_data, RESPONSE_TIMEOUT), -EAGAIN,
		      "Unexpected SRV response for a service type");

	query[sizeof(query) - 3] = 0x10;
	send_msg(query, sizeof(query));
	zassert_equal(k_sem_take(&wait_data, RESPONSE_TIMEOUT), -EAGAIN,
		      "Unexpected TXT response for a service type");
}

/* Verify a PTR answer's name is exactly service.proto.domain (three labels,
 * uncompressed) -- used to confirm which service a response packet answers.
 */
static void check_ptr_answer_name(struct net_pkt *pkt, const char *service, const char *proto,
				  const char *domain)
{
	struct dns_header resp_header;
	struct dns_rr resp_record;

	net_pkt_cursor_init(pkt);
	net_pkt_set_overwrite(pkt, true);

	zassert_ok(net_pkt_skip(pkt, NET_IPV6UDPH_LEN), "net_pkt skip failed");
	zassert_ok(net_pkt_read(pkt, &resp_header, sizeof(resp_header)), "net_pkt read failed");
	zassert_true(net_ntohs(resp_header.ancount) >= 1, "Invalid record count");

	validate_label(pkt, service, false);
	validate_label(pkt, proto, false);
	validate_label(pkt, domain, true);

	zassert_ok(net_pkt_read(pkt, &resp_record, sizeof(resp_record)), "net_pkt read failed");
	zassert_equal(net_ntohs(resp_record.type), DNS_RR_TYPE_PTR, "Invalid record type");
}

/* Regression test: avahi and other real-world clients batch several PTR
 * questions into one mDNS packet, and every question after the first uses DNS
 * name compression (RFC 1035 4.1.4) to reference an earlier question's labels
 * instead of spelling them out again. send_sd_response() used to always parse
 * from the start of the whole message (dns_sd_query_extract()), so it only
 * ever matched Question #1 and had no compression-pointer support at all --
 * anything after the first question was silently never answered. This sends a
 * 2-question packet where Question #2 ("_zephyr._tcp.local") points its
 * trailing "local" label back at Question #1's ("_foo._udp.local"), and
 * expects a distinct, correct answer for *both* questions.
 */
ZTEST(test_mdns_responder, test_multi_question_compressed_dns_sd_query)
{
	static uint8_t multi_question_query[] = {
		/* Header, QDCOUNT = 2 */
		0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		/* Question 1: _foo._udp.local, PTR */
		0x04, 0x5f, 0x66, 0x6f, 0x6f, 0x04, 0x5f, 0x75, 0x64, 0x70, 0x05, 0x6c, 0x6f, 0x63,
		0x61, 0x6c, 0x00, 0x00, 0x0c, 0x00, 0x01,
		/* Question 2: _zephyr._tcp, then a compression pointer (0xC0 0x16) back
		 * to the "local" label inside Question 1 (byte offset 22 from the start
		 * of the message, i.e. right after the DNS header), PTR
		 */
		0x07, 0x5f, 0x7a, 0x65, 0x70, 0x68, 0x79, 0x72, 0x04, 0x5f, 0x74, 0x63, 0x70, 0xc0,
		0x16, 0x00, 0x0c, 0x00, 0x01};
	int res;

	/* Question 2 targets a second service, registered as an external record
	 * here (rather than a compile-time DNS_SD_REGISTER_*_SERVICE) so it's
	 * scoped to this test and doesn't shift the statically-registered service
	 * count that test_external_records' service-type-enumeration checks rely on.
	 */
	zassert_not_null(alloc_ext_record("zephyr", "_zephyr", "_tcp", "local", NULL, 0, 5353),
			 "Failed to alloc the record");

	send_msg(multi_question_query, sizeof(multi_question_query));

	/* Expect two separate response packets, one per question. */
	res = k_sem_take(&wait_data, RESPONSE_TIMEOUT);
	zassert_ok(res, "Did not receive a response to Question 1");
	res = k_sem_take(&wait_data, RESPONSE_TIMEOUT);
	zassert_ok(res, "Did not receive a response to Question 2 (the compressed one)");

	zassert_equal(responses_count, 2, "Expected exactly 2 responses, got %zu", responses_count);

	check_ptr_answer_name(response_pkts[0], "_foo", "_udp", "local");
	check_ptr_answer_name(response_pkts[1], "_zephyr", "_tcp", "local");
}

/* Basic mDNS query for zephyr.local (AAAA), used to probe whether the
 * responder is currently reachable.
 */
static const uint8_t recovery_probe_query[] = {
	/* Header */
	0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	/* zephyr.local */
	0x06, 0x7a, 0x65, 0x70, 0x68, 0x79, 0x72, 0x05, 0x6c, 0x6f, 0x63, 0x61, 0x6c, 0x00,
	/* AAAA record */
	0x00, 0x1c, 0x00, 0x01
};

/* Send a zephyr.local query and tell whether the responder answered. The
 * query is sent to the ff02::fb multicast address, so it is only delivered to
 * the responder's socket if the interface is still a member of that group.
 */
static bool responder_answers_query(void)
{
	/* Start from a clean slate so we only observe the response to the
	 * query we are about to send.
	 */
	responses_count = 0;
	while (k_sem_take(&wait_data, K_NO_WAIT) == 0) {
		/* drain stale responses */
	}

	send_msg(recovery_probe_query, sizeof(recovery_probe_query));

	return k_sem_take(&wait_data, RESPONSE_TIMEOUT) == 0;
}

/* Regression test for GitHub issue #112266: the mDNS responder must keep
 * answering queries after the network interface goes down and comes back up
 * (e.g. Ethernet cable removed and reattached). Bringing the interface down
 * makes the stack leave the ff02::fb multicast group; if the responder does
 * not rejoin it when the interface comes back up, subsequent queries are
 * dropped at the IPv6 input as "packet for unjoined multicast address".
 */
ZTEST(test_mdns_responder, test_recovery_after_iface_down_up)
{
	zassert_true(responder_answers_query(),
		     "Responder did not answer before the link went down");

	/* Simulate the Ethernet cable being removed and reattached. */
	zassert_ok(net_if_down(iface1), "Cannot bring the interface down");
	zassert_ok(net_if_up(iface1), "Cannot bring the interface back up");

	/* Let the NET_EVENT_IF_UP handler run so it can rejoin the mDNS
	 * multicast groups.
	 */
	k_sleep(K_MSEC(100));

	zassert_true(responder_answers_query(),
		     "Responder did not recover after the interface came back up");
}

/* Whether the interface is currently a member of the mDNS multicast groups.
 * A query is only delivered to the responder's socket while the group is
 * joined, so these mirror what the responder needs to keep working.
 */
static bool ipv4_group_joined(struct net_if *iface)
{
	const struct net_in_addr mcast = { { { 224, 0, 0, 251 } } };
	struct net_if_mcast_addr *maddr;

	maddr = net_if_ipv4_maddr_lookup(&mcast, &iface);

	return maddr != NULL && net_if_ipv4_maddr_is_joined(maddr);
}

static bool ipv6_group_joined(struct net_if *iface)
{
	struct net_in6_addr mcast;
	struct net_if_mcast_addr *maddr;

	net_ipv6_addr_create(&mcast, 0xff02, 0, 0, 0, 0, 0, 0, 0x00fb);
	maddr = net_if_ipv6_maddr_lookup(&mcast, &iface);

	return maddr != NULL && net_if_ipv6_maddr_is_joined(maddr);
}

/* Same scenario as test_recovery_after_iface_down_up, but checking the IPv4
 * IGMP group. Bringing the interface fully down leaves the group; the
 * responder must rejoin it (224.0.0.251) when the interface comes back up.
 */
ZTEST(test_mdns_responder, test_ipv4_group_recovery_after_iface_down_up)
{
	zassert_true(ipv4_group_joined(iface1),
		     "IPv4 mDNS group not joined before the link went down");

	zassert_ok(net_if_down(iface1), "Cannot bring the interface down");
	zassert_ok(net_if_up(iface1), "Cannot bring the interface back up");

	k_sleep(K_MSEC(100));

	zassert_true(ipv4_group_joined(iface1),
		     "IPv4 mDNS group not rejoined after the interface came back up");
}

/* Recovery must put a fresh IGMP membership report on the wire, not just flip
 * the local is_joined flag. An IGMP-snooping switch that dropped its state
 * during the outage needs that report to resume forwarding the mDNS multicast.
 * This is the case that the connection-manager AUTO_IF_DOWN reporter hit:
 * net_if_down() followed by net_if_up().
 */
ZTEST(test_mdns_responder, test_ipv4_igmp_report_reemitted_on_iface_down_up)
{
	zassert_true(ipv4_group_joined(iface1),
		     "IPv4 mDNS group not joined before the link went down");

	zassert_ok(net_if_down(iface1), "Cannot bring the interface down");
	k_sleep(K_MSEC(50));

	/* Count only what is emitted from here on (i.e. on the way back up). */
	igmp_report_count = 0;

	zassert_ok(net_if_up(iface1), "Cannot bring the interface back up");
	k_sleep(K_MSEC(200));

	zassert_true(ipv4_group_joined(iface1),
		     "IPv4 mDNS group not rejoined after the interface came back up");
	zassert_true(igmp_report_count > 0,
		     "No IGMP report was re-emitted for 224.0.0.251 on recovery");
}

/* Multicast addresses are reference counted. Recovery on NET_EVENT_IF_UP must
 * not take a new reference on every cycle, otherwise repeated link bounces
 * would leak references and the group could never actually be left. Cycle the
 * interface many times and verify the reference count stays bounded.
 */
static long ipv4_group_refcount(struct net_if *iface)
{
	const struct net_in_addr mcast = { { { 224, 0, 0, 251 } } };
	struct net_if_mcast_addr *maddr;

	maddr = net_if_ipv4_maddr_lookup(&mcast, &iface);
	if (maddr == NULL) {
		return -1;
	}

	return atomic_get(&maddr->atomic_ref);
}

ZTEST(test_mdns_responder, test_ipv4_group_ref_not_leaked_on_cycles)
{
	long ref_before, ref_after;

	ref_before = ipv4_group_refcount(iface1);
	zassert_true(ref_before > 0, "IPv4 mDNS group not joined at start");

	for (int i = 0; i < 5; i++) {
		zassert_ok(net_if_down(iface1), "Cannot bring the interface down");
		zassert_ok(net_if_up(iface1), "Cannot bring the interface back up");
		k_sleep(K_MSEC(50));
	}

	for (int i = 0; i < 5; i++) {
		net_if_carrier_off(iface1);
		net_if_carrier_on(iface1);
		k_sleep(K_MSEC(50));
	}

	ref_after = ipv4_group_refcount(iface1);
	zassert_true(ref_after > 0, "IPv4 mDNS group not joined after cycling");
	zassert_equal(ref_after, ref_before,
		      "IPv4 mDNS group reference count leaked across cycles "
		      "(%ld -> %ld)", ref_before, ref_after);
}

static long ipv6_group_refcount(struct net_if *iface)
{
	struct net_in6_addr mcast;
	struct net_if_mcast_addr *maddr;

	net_ipv6_addr_create(&mcast, 0xff02, 0, 0, 0, 0, 0, 0, 0x00fb);

	maddr = net_if_ipv6_maddr_lookup(&mcast, &iface);
	if (maddr == NULL) {
		return -1;
	}

	return atomic_get(&maddr->atomic_ref);
}

ZTEST(test_mdns_responder, test_ipv6_group_ref_not_leaked_on_cycles)
{
	long ref_before, ref_after;

	ref_before = ipv6_group_refcount(iface1);
	zassert_true(ref_before > 0, "IPv6 mDNS group not joined at start");

	for (int i = 0; i < 5; i++) {
		zassert_ok(net_if_down(iface1), "Cannot bring the interface down");
		zassert_ok(net_if_up(iface1), "Cannot bring the interface back up");
		k_sleep(K_MSEC(50));
	}

	for (int i = 0; i < 5; i++) {
		net_if_carrier_off(iface1);
		net_if_carrier_on(iface1);
		k_sleep(K_MSEC(50));
	}

	ref_after = ipv6_group_refcount(iface1);
	zassert_true(ref_after > 0, "IPv6 mDNS group not joined after cycling");
	zassert_equal(ref_after, ref_before,
		      "IPv6 mDNS group reference count leaked across cycles "
		      "(%ld -> %ld)", ref_before, ref_after);
}

/* Same, but for a carrier loss (Ethernet cable unplugged/replugged) without an
 * administrative down.
 */
ZTEST(test_mdns_responder, test_ipv4_igmp_report_reemitted_on_carrier_off_on)
{
	zassert_true(ipv4_group_joined(iface1),
		     "IPv4 mDNS group not joined before carrier off");

	net_if_carrier_off(iface1);
	k_sleep(K_MSEC(50));

	igmp_report_count = 0;

	net_if_carrier_on(iface1);
	k_sleep(K_MSEC(200));

	zassert_true(ipv4_group_joined(iface1),
		     "IPv4 mDNS group not rejoined after carrier came back");
	zassert_true(igmp_report_count > 0,
		     "No IGMP report was re-emitted for 224.0.0.251 after carrier came back");
}

/* A carrier loss (Ethernet cable unplugged) without an administrative down
 * only marks the multicast groups as not joined; the responder must still be
 * a member of both the IPv4 and IPv6 mDNS groups once the carrier returns.
 */
ZTEST(test_mdns_responder, test_group_recovery_after_carrier_off_on)
{
	zassert_true(ipv4_group_joined(iface1),
		     "IPv4 mDNS group not joined before carrier off");
	zassert_true(ipv6_group_joined(iface1),
		     "IPv6 mDNS group not joined before carrier off");

	net_if_carrier_off(iface1);
	net_if_carrier_on(iface1);

	k_sleep(K_MSEC(100));

	zassert_true(ipv4_group_joined(iface1),
		     "IPv4 mDNS group not rejoined after carrier came back");
	zassert_true(ipv6_group_joined(iface1),
		     "IPv6 mDNS group not rejoined after carrier came back");

	/* The responder must still answer queries after a carrier cycle. */
	zassert_true(responder_answers_query(),
		     "Responder did not recover after carrier came back");
}

/* The next two tests verify which interfaces the configured responder policy enables.
 * iface1 is dummy0 and iface2 is dummy1 (default names for the two dummy interfaces).
 * The policy test scenarios use allowlist "dummy0" and denylist "dummy1", so in both cases
 * iface1 runs mDNS while iface2 does not. Under the default ALL policy both
 * interfaces run mDNS.
 */

/* Recovery must also work on interfaces other than the first one. The old
 * NET_EVENT_IF_UP handler never rejoined the IPv6 MLD group (ff02::fb) for
 * any interface, so a second interface lost mDNS after a down/up cycle. (Its
 * IPv4 handling worked for in-bounds interface indices, so the IPv4 checks
 * here mainly guard against regressions in the reworked handler.) Verify both
 * groups are restored on the second interface after a down/up cycle.
 */
ZTEST(test_mdns_responder, test_second_iface_group_recovery_after_down_up)
{
	struct net_if *iface2 = net_if_get_by_index(2);

	Z_TEST_SKIP_IFNDEF(CONFIG_MDNS_RESPONDER_IFACE_POLICY_ALL);

	zassert_not_null(iface2, "Second interface is NULL");

	zexpect_true(ipv4_group_joined(iface2),
		     "iface2 IPv4 mDNS group not joined before the link went down");
	zexpect_true(ipv6_group_joined(iface2),
		     "iface2 IPv6 mDNS group not joined before the link went down");

	zassert_ok(net_if_down(iface2), "Cannot bring the second interface down");
	zassert_ok(net_if_up(iface2), "Cannot bring the second interface back up");

	k_sleep(K_MSEC(100));

	zexpect_true(ipv4_group_joined(iface2),
		     "iface2 IPv4 mDNS group not rejoined after the interface came back up");
	zexpect_true(ipv6_group_joined(iface2),
		     "iface2 IPv6 mDNS group not rejoined after the interface came back up");
}

/* With a non-default interface policy in effect, the responder must operate on
 * the allowed interface (iface1) and stay off the excluded one (iface2). The
 * excluded interface must never join the mDNS multicast groups, not even after
 * a link recovery that would otherwise rejoin them.
 */
ZTEST(test_mdns_responder, test_iface_policy_excludes_iface2)
{
	struct net_if *iface2 = net_if_get_by_index(2);

	Z_TEST_SKIP_IFDEF(CONFIG_MDNS_RESPONDER_IFACE_POLICY_ALL);

	zassert_not_null(iface2, "Second interface is NULL");

	/* The allowed interface still runs mDNS. */
	zexpect_true(ipv4_group_joined(iface1),
		     "policy-allowed iface1 not in the IPv4 mDNS group");
	zexpect_true(ipv6_group_joined(iface1),
		     "policy-allowed iface1 not in the IPv6 mDNS group");

	/* The excluded interface must not be a member of either group. */
	zexpect_false(ipv4_group_joined(iface2),
		      "policy-excluded iface2 joined the IPv4 mDNS group");
	zexpect_false(ipv6_group_joined(iface2),
		      "policy-excluded iface2 joined the IPv6 mDNS group");

	zassert_ok(net_if_down(iface2), "Cannot bring the second interface down");
	zassert_ok(net_if_up(iface2), "Cannot bring the second interface back up");

	k_sleep(K_MSEC(100));

	/* A recovery cycle must not sneak the excluded interface into the group. */
	zexpect_false(ipv4_group_joined(iface2),
		      "policy-excluded iface2 joined the IPv4 mDNS group on recovery");
	zexpect_false(ipv6_group_joined(iface2),
		      "policy-excluded iface2 joined the IPv6 mDNS group on recovery");
}

/* The runtime control API must be able to take the responder off an interface
 * that it is currently running on, and put it back. Disabling drops the mDNS
 * multicast memberships (and closes the listener socket); enabling restores
 * them so that the responder answers queries again.
 */
ZTEST(test_mdns_responder, test_runtime_disable_then_enable_iface)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_MDNS_RESPONDER_RUNTIME_IFACE_CONTROL);

	zexpect_true(ipv4_group_joined(iface1),
		     "iface1 not in the IPv4 mDNS group at start");
	zexpect_true(ipv6_group_joined(iface1),
		     "iface1 not in the IPv6 mDNS group at start");

	zexpect_ok(mdns_responder_disable_iface(iface1),
		   "Cannot disable the responder on iface1");
	k_sleep(K_MSEC(100));

	zexpect_false(ipv4_group_joined(iface1),
		      "iface1 still in the IPv4 mDNS group after disable");
	zexpect_false(ipv6_group_joined(iface1),
		      "iface1 still in the IPv6 mDNS group after disable");

	zexpect_ok(mdns_responder_enable_iface(iface1),
		   "Cannot re-enable the responder on iface1");
	k_sleep(K_MSEC(100));

	zexpect_true(ipv4_group_joined(iface1),
		     "iface1 not rejoined the IPv4 mDNS group after enable");
	zexpect_true(ipv6_group_joined(iface1),
		     "iface1 not rejoined the IPv6 mDNS group after enable");
	zexpect_true(responder_answers_query(),
		     "Responder did not answer after being re-enabled");
}

/* Argument validation for the runtime control API. */
ZTEST(test_mdns_responder, test_runtime_iface_control_bad_args)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_MDNS_RESPONDER_RUNTIME_IFACE_CONTROL);

	zexpect_equal(mdns_responder_enable_iface(NULL), -EINVAL,
		      "enable_iface(NULL) should return -EINVAL");
	zexpect_equal(mdns_responder_disable_iface(NULL), -EINVAL,
		      "disable_iface(NULL) should return -EINVAL");
}

/* A runtime enable must override the build-time policy: an interface excluded
 * by the policy (iface2 == dummy1) can still be turned on at runtime, and
 * turned back off again.
 */
ZTEST(test_mdns_responder, test_runtime_enable_overrides_policy)
{
	struct net_if *iface2 = net_if_get_by_index(2);

	Z_TEST_SKIP_IFNDEF(CONFIG_MDNS_RESPONDER_RUNTIME_IFACE_CONTROL);
	Z_TEST_SKIP_IFDEF(CONFIG_MDNS_RESPONDER_IFACE_POLICY_ALL);

	zexpect_not_null(iface2, "Second interface is NULL");

	/* Policy keeps iface2 off. */
	zexpect_false(ipv4_group_joined(iface2),
		      "policy-excluded iface2 is in the IPv4 mDNS group");
	zexpect_false(ipv6_group_joined(iface2),
		      "policy-excluded iface2 is in the IPv6 mDNS group");

	/* Runtime enable overrides the policy. */
	zexpect_ok(mdns_responder_enable_iface(iface2),
		   "Cannot enable the responder on iface2");
	k_sleep(K_MSEC(100));

	zexpect_true(ipv4_group_joined(iface2),
		     "iface2 not in the IPv4 mDNS group after runtime enable");
	zexpect_true(ipv6_group_joined(iface2),
		     "iface2 not in the IPv6 mDNS group after runtime enable");

	/* Turning it back off must drop the memberships again. Leave iface2 in
	 * the off state so the rest of the suite sees the policy default.
	 */
	zexpect_ok(mdns_responder_disable_iface(iface2),
		   "Cannot disable the responder on iface2");
	k_sleep(K_MSEC(100));

	zexpect_false(ipv4_group_joined(iface2),
		      "iface2 still in the IPv4 mDNS group after runtime disable");
	zexpect_false(ipv6_group_joined(iface2),
		      "iface2 still in the IPv6 mDNS group after runtime disable");
}

/* The test-only hooks are compiled together with runtime interface control
 * (they call mdns_close_listeners()), which is also the only configuration
 * where the teardown path this guards against is reachable. That availability
 * gate stays a compile-time #if; the policy applicability gate below is a
 * runtime skip.
 */
#if defined(CONFIG_MDNS_RESPONDER_RUNTIME_IFACE_CONTROL)
extern int mdns_test_get_listener_sock(net_sa_family_t family, unsigned int slot);
extern int mdns_test_reinit_with_stale_slot(unsigned int slot);

/* A listener slot that the setup skips (here iface2 == dummy1 == slot 1, kept
 * off by the allowlist policy) must be marked closed (-1), not left at the
 * zero-initialized fd 0. Otherwise mdns_close_listeners() - run on every
 * runtime reconfigure - would treat the slot as open, unregister a zeroed
 * dispatcher and close(0), silently closing an unrelated descriptor.
 *
 * Reproduce the boot-time "never opened" condition by injecting fd 0 into the
 * excluded slot and re-running the setup, then assert the slot was closed.
 */
ZTEST(test_mdns_responder, test_excluded_listener_slot_marked_closed)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_MDNS_RESPONDER_IFACE_POLICY_ALLOWLIST);

	zexpect_ok(mdns_test_reinit_with_stale_slot(1),
		   "Cannot re-run mDNS listener setup");

	if (IS_ENABLED(CONFIG_NET_IPV4)) {
		zexpect_equal(mdns_test_get_listener_sock(NET_AF_INET, 1), -1,
			      "Excluded IPv4 listener slot left open (stale fd)");
	}

	if (IS_ENABLED(CONFIG_NET_IPV6)) {
		zexpect_equal(mdns_test_get_listener_sock(NET_AF_INET6, 1), -1,
			      "Excluded IPv6 listener slot left open (stale fd)");
	}
}
#endif /* CONFIG_MDNS_RESPONDER_RUNTIME_IFACE_CONTROL */

/*
 * Parse the mDNS response and verify every AAAA answer belongs to expect
 * (the interface that received the query) and not to forbid.
 */
static void mh_check_aaaa_on_iface(struct net_pkt *pkt, struct net_if *expect,
				   struct net_if *forbid)
{
	struct dns_header resp_header;
	struct dns_rr resp_record;
	struct net_in6_addr resp_addr;
	uint16_t ancount;

	net_pkt_cursor_init(pkt);
	net_pkt_set_overwrite(pkt, true);
	zassert_ok(net_pkt_skip(pkt, NET_IPV6UDPH_LEN), "net_pkt skip failed");
	zassert_ok(net_pkt_read(pkt, &resp_header, sizeof(resp_header)), "net_pkt read failed");

	ancount = net_ntohs(resp_header.ancount);
	zassert_true(ancount > 0, "Expected at least one answer");

	for (uint16_t i = 0; i < ancount; i++) {
		skip_labels(pkt);
		zassert_ok(net_pkt_read(pkt, &resp_record, sizeof(resp_record)),
			   "net_pkt read failed");
		zassert_equal(net_ntohs(resp_record.type), DNS_RR_TYPE_AAAA,
			      "Expected AAAA answer only");
		zassert_equal(net_ntohs(resp_record.rdlength), sizeof(struct net_in6_addr),
			      "Invalid AAAA length");
		zassert_ok(net_pkt_read(pkt, &resp_addr, sizeof(resp_addr)),
			   "net_pkt read failed");
		zassert_not_null(net_if_ipv6_addr_lookup_by_iface(expect, &resp_addr),
				 "AAAA should belong to query iface");
		zassert_is_null(net_if_ipv6_addr_lookup_by_iface(forbid, &resp_addr),
				"AAAA must not come from other iface");
	}
}

/*
 * Inject a raw IPv6/UDP mDNS query on iface as if received from the network.
 * The packet is handed to net_recv_data() on that interface.
 */
static void mh_send_query(struct net_if *iface, const struct net_in6_addr *src,
			  const struct net_in6_addr *dst, const uint8_t *data, size_t len)
{
	struct net_pkt *pkt;
	uint8_t v6_buf[40];
	uint16_t payload_len = len + NET_UDPH_LEN;

	pkt = net_pkt_alloc_with_buffer(iface, NET_IPV6UDPH_LEN + len, NET_AF_UNSPEC, 0, K_FOREVER);
	zassert_not_null(pkt, "PKT is null");

	memset(v6_buf, 0, sizeof(v6_buf));
	v6_buf[0] = 0x60;
	memcpy(&v6_buf[8], src->s6_addr, 16);
	memcpy(&v6_buf[24], dst->s6_addr, 16);
	v6_buf[6] = NET_IPPROTO_UDP;
	v6_buf[7] = 255;

	zassert_ok(net_pkt_write(pkt, v6_buf, 4), "pkt write for v6 start failed");
	zassert_ok(net_pkt_write_be16(pkt, payload_len), "pkt write for v6 payload len failed");
	zassert_ok(net_pkt_write(pkt, &v6_buf[6], sizeof(v6_buf) - 6),
		   "pkt write for v6 rest failed");
	zassert_ok(net_pkt_write_be16(pkt, 5353), "pkt write for UDP src port failed");
	zassert_ok(net_pkt_write_be16(pkt, 5353), "pkt write for UDP dst port failed");
	zassert_ok(net_pkt_write_be16(pkt, payload_len), "pkt write for UDP length failed");
	zassert_ok(net_pkt_write_be16(pkt, 0), "pkt write for UDP checksum failed");
	zassert_ok(net_pkt_write(pkt, data, len), "net_pkt_write() for data failed");
	zassert_ok(net_recv_data(iface, pkt), "net_recv_data() failed");
}

/*
 * On a multi-homed host, mDNS AAAA answers must use an address from the
 * interface that received the query (socket BINDTODEVICE / recv iface),
 * not net_if_ipv6_select_src_iface() toward the querier.
 *
 * Layout:
 *   - iface1: default route, 2001:db8::/64
 *   - iface2: on-link /96, hosts the querier (fe80::99) and the GUA to advertise
 *
 * Query is injected on iface2; response AAAA must come from iface2, not iface1.
 */
ZTEST(test_mdns_responder, test_multihomed_aaaa_on_recv_iface)
{
	/* DNS query: zephyr.local, type AAAA, class IN */
	static const uint8_t hostname_query[] = {
		0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		0x06, 0x7a, 0x65, 0x70, 0x68, 0x79, 0x72, 0x05, 0x6c, 0x6f, 0x63, 0x61, 0x6c,
		0x00, 0x00, 0x1c, 0x00, 0x01
	};
	struct net_in6_addr mcast = { { { 0xff, 0x02, 0, 0, 0, 0, 0, 0,
					 0, 0, 0, 0, 0, 0, 0, 0xfb } } }; /* ff02::fb */
	struct net_if *iface2 = net_if_get_by_index(2);
	struct net_if_addr *ifaddr;
	int res;

	Z_TEST_SKIP_IFNDEF(CONFIG_MDNS_RESPONDER_IFACE_POLICY_ALL);

	zassert_not_null(iface2, "iface2 missing");

	mh_response_pkt = NULL;
	mh_capture_active = true;
	test_started = true;

	/* iface1: upstream /64; made default so src selection would prefer it. */
	(void)net_if_ipv6_prefix_add(iface1, &mh_iface1_prefix, 64,
				     NET_IPV6_ND_INFINITE_LIFETIME);
	/* iface2: on-link /96 and the addresses the responder should advertise. */
	(void)net_if_ipv6_prefix_add(iface2, &mh_iface2_prefix, 96,
				     NET_IPV6_ND_INFINITE_LIFETIME);

	ifaddr = net_if_ipv6_addr_add(iface2, &mh_iface2_ll, NET_ADDR_MANUAL, 0);
	zassert_not_null(ifaddr, "Failed to add iface2 LL");
	ifaddr->addr_state = NET_ADDR_PREFERRED;

	ifaddr = net_if_ipv6_addr_add(iface2, &mh_iface2_gua, NET_ADDR_MANUAL, 0);
	zassert_not_null(ifaddr, "Failed to add iface2 GUA");
	ifaddr->addr_state = NET_ADDR_PREFERRED;

	net_ipv6_nbr_add(iface2, &mh_querier_ll, net_if_get_link_addr(iface2), false,
			 NET_IPV6_NBR_STATE_STATIC);

	net_if_set_default(iface1);
	net_if_up(iface2);
	k_sleep(K_MSEC(500));

	/* Query arrives on iface2 from link-local querier fe80::99. */
	mh_send_query(iface2, &mh_querier_ll, &mcast, hostname_query, sizeof(hostname_query));

	res = k_sem_take(&mh_response_sem, RESPONSE_TIMEOUT);
	zassert_ok(res, "Did not receive mDNS response on iface2");

	mh_check_aaaa_on_iface(mh_response_pkt, iface2, iface1);

	mh_reset_capture();
}

/* Scenarios net.mdns.shared_name and net.mdns.skip_link_local. */

/* With the probe the shared name is a unique one: the tests of the probe scenario cover it. */
#define SKIP_UNLESS_SHARED_NAME()                                                                  \
	do {                                                                                       \
		if (sizeof(CONFIG_MDNS_RESPONDER_SHARED_NAME) == 1 ||                              \
		    IS_ENABLED(CONFIG_MDNS_RESPONDER_SHARED_NAME_PROBE)) {                         \
			ztest_test_skip();                                                         \
		}                                                                                  \
	} while (0)
#define HOST_NAME_TTL CONFIG_MDNS_RESPONDER_TTL
#define SHARED_NAME_TTL 10U

/* An AAAA question for "<label>.local", from port 5353; returns its length. */
static size_t build_aaaa_query(uint8_t *buf, const char *label)
{
	static const uint8_t local_and_question[] = {
		0x05, 'l', 'o', 'c', 'a', 'l', 0x00, 0x00, 0x1c, 0x00, 0x01
	};
	size_t pos = DNS_MSG_HEADER_SIZE;

	memset(buf, 0, DNS_MSG_HEADER_SIZE);
	buf[5] = 1; /* one question */
	buf[pos++] = strlen(label);
	memcpy(&buf[pos], label, strlen(label));
	pos += strlen(label);
	memcpy(&buf[pos], local_and_question, sizeof(local_and_question));

	return pos + sizeof(local_and_question);
}

static void send_aaaa_query(const char *label)
{
	uint8_t query[64];

	send_msg(query, build_aaaa_query(query, label));
}

/* Reads the answer count of the response and leaves the cursor at its first answer's rdata. */
static uint16_t read_first_answer(struct net_pkt *pkt, struct dns_rr *record,
				  struct net_in6_addr *addr)
{
	struct dns_header header;

	net_pkt_cursor_init(pkt);
	net_pkt_set_overwrite(pkt, true);
	zassert_ok(net_pkt_skip(pkt, NET_IPV6UDPH_LEN), "net_pkt skip failed");
	zassert_ok(net_pkt_read(pkt, &header, sizeof(header)), "net_pkt read failed");
	skip_labels(pkt);
	zassert_ok(net_pkt_read(pkt, record, sizeof(*record)), "net_pkt read failed");
	zassert_ok(net_pkt_read(pkt, addr, sizeof(*addr)), "net_pkt read failed");

	return net_ntohs(header.ancount);
}

static void expect_answer_flags(const char *label, uint16_t class_, uint32_t ttl)
{
	struct dns_rr record;
	struct net_in6_addr addr;

	send_aaaa_query(label);
	zassert_ok(k_sem_take(&wait_data, RESPONSE_TIMEOUT), "No response to %s.local", label);
	zassert_true(read_first_answer(response_pkts[0], &record, &addr) >= 1, "No answer");
	zassert_equal(net_ntohs(record.class_), class_, "Class 0x%04x of %s.local",
		      net_ntohs(record.class_), label);
	zassert_equal(net_ntohl(record.ttl), ttl, "TTL %u of %s.local", net_ntohl(record.ttl),
		      label);
}

ZTEST(test_mdns_responder, test_shared_name_answered_without_flush)
{
	SKIP_UNLESS_SHARED_NAME();

	expect_answer_flags(CONFIG_MDNS_RESPONDER_SHARED_NAME, DNS_CLASS_IN, SHARED_NAME_TTL);
}

ZTEST(test_mdns_responder, test_shared_name_matches_in_any_case)
{
	SKIP_UNLESS_SHARED_NAME();

	expect_answer_flags("ZsDr", DNS_CLASS_IN, SHARED_NAME_TTL);
}

ZTEST(test_mdns_responder, test_shared_name_look_alikes_not_answered)
{
	static const char *const look_alikes[] = {"zsdr2", "zsd", "xzsdr", "zsdr.zsdr", "zsdrzsdr"};

	SKIP_UNLESS_SHARED_NAME();

	for (size_t i = 0; i < ARRAY_SIZE(look_alikes); i++) {
		send_aaaa_query(look_alikes[i]);
		zassert_not_equal(k_sem_take(&wait_data, RESPONSE_TIMEOUT), 0,
				  "%s.local was answered", look_alikes[i]);
	}
}

ZTEST(test_mdns_responder, test_own_name_keeps_flush_bit_and_ttl)
{
	SKIP_UNLESS_SHARED_NAME();

	expect_answer_flags("zephyr", DNS_CLASS_IN | DNS_CLASS_FLUSH, HOST_NAME_TTL);
}

ZTEST(test_mdns_responder, test_link_local_left_out_when_another_address_exists)
{
	struct dns_rr record;
	struct net_in6_addr addr;

	Z_TEST_SKIP_IFNDEF(CONFIG_MDNS_RESPONDER_SKIP_LINK_LOCAL);

	send_aaaa_query("zephyr");
	zassert_ok(k_sem_take(&wait_data, RESPONSE_TIMEOUT), "Did not receive a response");
	zassert_equal(read_first_answer(response_pkts[0], &record, &addr), 1,
		      "Expected the global address only");
	zassert_false(net_ipv6_is_ll_addr(&addr), "The link-local address was answered");
}

ZTEST(test_mdns_responder, test_link_local_kept_when_it_is_the_only_address)
{
	struct net_if_addr *ifaddr;
	struct dns_rr record;
	struct net_in6_addr addr;

	Z_TEST_SKIP_IFNDEF(CONFIG_MDNS_RESPONDER_SKIP_LINK_LOCAL);

	zassert_true(net_if_ipv6_addr_rm(iface1, &extra_addr), "Cannot remove the global address");

	send_aaaa_query("zephyr");
	zassert_ok(k_sem_take(&wait_data, RESPONSE_TIMEOUT), "Did not receive a response");
	zassert_equal(read_first_answer(response_pkts[0], &record, &addr), 1,
		      "Expected the link-local address");
	zassert_true(net_ipv6_is_ll_addr(&addr), "Not the link-local address");

	ifaddr = net_if_ipv6_addr_add(iface1, &extra_addr, NET_ADDR_MANUAL, 0);
	zassert_not_null(ifaddr, "Cannot restore the global address");
	ifaddr->addr_state = NET_ADDR_PREFERRED;
}


/* Goodbye and announcement of a DNS-SD service (RFC 6762 10.1 and 8.3). */

#define SD_SRV_PORT 7777
#define SD_RECORDS_MAX 8

struct sd_record {
	uint16_t type;
	uint32_t ttl;
	uint16_t port; /* SRV only, host order */
};

/* The answer records of the response, the first count that fit; returns the answer count. */
static uint16_t read_sd_records(struct net_pkt *pkt, struct sd_record *records, size_t max)
{
	struct dns_header header;
	uint16_t ancount;

	/* The capture sees IPv6 only (sender_iface carries no IPv4 address). */
	zassert_equal(net_pkt_family(pkt), NET_AF_INET6, "Not an IPv6 packet");
	net_pkt_cursor_init(pkt);
	net_pkt_set_overwrite(pkt, true);
	zassert_ok(net_pkt_skip(pkt, NET_IPV6UDPH_LEN), "net_pkt skip failed");
	zassert_ok(net_pkt_read(pkt, &header, sizeof(header)), "net_pkt read failed");
	ancount = net_ntohs(header.ancount);

	for (size_t i = 0; i < ancount && i < max; i++) {
		struct dns_rr rr;
		uint8_t rdata[64];
		uint16_t rdlength;

		skip_labels(pkt);
		zassert_ok(net_pkt_read(pkt, &rr, sizeof(rr)), "net_pkt read failed");
		rdlength = net_ntohs(rr.rdlength);
		zassert_true(rdlength <= sizeof(rdata), "Record data too long");
		zassert_ok(net_pkt_read(pkt, rdata, rdlength), "net_pkt read failed");

		records[i].type = net_ntohs(rr.type);
		records[i].ttl = net_ntohl(rr.ttl);
		records[i].port = records[i].type == DNS_RR_TYPE_SRV ?
				  sys_get_be16(&rdata[4]) : 0U;
	}

	return ancount;
}

static const struct sd_record *find_sd_record(const struct sd_record *records, size_t count,
					      uint16_t type)
{
	for (size_t i = 0; i < count; i++) {
		if (records[i].type == type) {
			return &records[i];
		}
	}

	return NULL;
}

/* Name announcements and answers share the capture: pick the packets with a PTR record. */
static bool sd_packet(size_t index)
{
	struct sd_record records[SD_RECORDS_MAX];
	uint16_t count = read_sd_records(response_pkts[index], records, SD_RECORDS_MAX);

	return find_sd_record(records, MIN(count, SD_RECORDS_MAX), DNS_RR_TYPE_PTR) != NULL;
}

static size_t sd_packet_count(void)
{
	size_t count = 0;

	for (size_t i = 0; i < responses_count; i++) {
		count += sd_packet(i) ? 1 : 0;
	}

	return count;
}

ZTEST(test_mdns_responder, test_service_goodbye_has_ttl_zero_and_the_old_port)
{
	/* What a caller keeps after it closed the registered record: a copy with the old port. */
	uint16_t old_port = net_htons(SD_SRV_PORT);
	const struct dns_sd_rec copy = {
		.instance = "zephyr",
		.service = "_foo",
		.proto = "_udp",
		.domain = "local",
		.text = "\x03k=v",
		.text_size = 4,
		.port = &old_port,
	};

	zassert_ok(mdns_responder_service_goodbye(&copy), "No goodbye sent");
	k_sleep(K_MSEC(100));
	zassert_true(sd_packet_count() >= 1, "Nothing on the wire");

	for (size_t i = 0; i < responses_count; i++) {
		struct sd_record records[SD_RECORDS_MAX];
		const struct sd_record *srv;

		if (!sd_packet(i)) {
			continue;
		}

		zassert_equal(read_sd_records(response_pkts[i], records, SD_RECORDS_MAX), 3,
			      "PTR, SRV and TXT, no address");
		zassert_not_null(find_sd_record(records, 3, DNS_RR_TYPE_PTR), "No PTR");
		zassert_not_null(find_sd_record(records, 3, DNS_RR_TYPE_TXT), "No TXT");
		srv = find_sd_record(records, 3, DNS_RR_TYPE_SRV);
		zassert_not_null(srv, "No SRV");
		zassert_equal(srv->port, SD_SRV_PORT, "Not the port of the copy");

		for (size_t j = 0; j < 3; j++) {
			zassert_equal(records[j].ttl, 0U, "Record %zu has a TTL", j);
		}
	}
}

ZTEST(test_mdns_responder, test_service_goodbye_refuses_what_it_cannot_say)
{
	uint16_t closed = 0;
	const struct dns_sd_rec rec = {
		.instance = "zephyr",
		.service = "_foo",
		.proto = "_udp",
		.domain = "local",
		.text = dns_sd_empty_txt,
		.port = &closed,
	};

	zassert_equal(mdns_responder_service_goodbye(&rec), -EINVAL, "Port 0");
	zassert_equal(mdns_responder_service_goodbye(NULL), -EINVAL, "No record");
	zassert_equal(sd_packet_count(), 0, "Something was sent");
}

/* A registered record of a port the responder listens on, so that it counts as bound. */
static const uint16_t sd_bound_port = sys_cpu_to_be16(5353);
static const struct dns_sd_rec sd_bound_rec = {
	.instance = "zephyr",
	.service = "_foo",
	.proto = "_udp",
	.domain = "local",
	.text = dns_sd_empty_txt,
	.port = &sd_bound_port,
};

ZTEST(test_mdns_responder, test_service_announce_sends_twice_one_second_apart)
{
	size_t first_round;

	zassert_ok(mdns_responder_service_announce(&sd_bound_rec), "No announcement sent");
	k_sleep(K_MSEC(100));
	first_round = sd_packet_count();
	zassert_true(first_round >= 1, "Nothing on the wire");

	for (size_t i = 0; i < responses_count; i++) {
		struct sd_record records[SD_RECORDS_MAX];
		const struct sd_record *srv;
		const struct sd_record *ptr;
		uint16_t count;

		if (!sd_packet(i)) {
			continue;
		}

		count = read_sd_records(response_pkts[i], records, SD_RECORDS_MAX);
		zassert_true(count >= 3, "Records missing in the answer section");
		ptr = find_sd_record(records, count, DNS_RR_TYPE_PTR);
		srv = find_sd_record(records, count, DNS_RR_TYPE_SRV);
		zassert_not_null(ptr, "No PTR");
		zassert_not_null(srv, "No SRV");
		zassert_equal(ptr->ttl, 4500U, "PTR TTL");
		zassert_equal(srv->ttl, 120U, "SRV TTL");
		zassert_equal(srv->port, 5353, "Port");
	}

	k_sleep(K_MSEC(600));
	zassert_equal(sd_packet_count(), first_round, "The repeat came early");

	k_sleep(K_MSEC(600));
	zassert_equal(sd_packet_count(), 2 * first_round, "No repeat after one second");

	k_sleep(K_MSEC(1200));
	zassert_equal(sd_packet_count(), 2 * first_round, "A third announcement");
}

ZTEST(test_mdns_responder, test_service_announce_refuses_a_closed_service)
{
	const uint16_t closed = 0;
	const struct dns_sd_rec rec = {
		.instance = "zephyr",
		.service = "_foo",
		.proto = "_udp",
		.domain = "local",
		.text = dns_sd_empty_txt,
		.port = &closed,
	};

	zassert_equal(mdns_responder_service_announce(&rec), -EINVAL, "Port 0");
	zassert_equal(mdns_responder_service_announce(NULL), -EINVAL, "No record");
	zassert_equal(sd_packet_count(), 0, "Something was sent");
}

/* Scenario net.mdns.shared_name_probe: the shared name is probed, claimed, defended and
 * renamed on a conflict. A probe takes 0 to 250 ms to start, then three 250 ms steps.
 */

#define SKIP_UNLESS_NAME_PROBE() Z_TEST_SKIP_IFNDEF(CONFIG_MDNS_RESPONDER_SHARED_NAME_PROBE)
#define CLAIM_TIMEOUT_MS 2500
/* Three probes, each sent on both interfaces. */
#define PROBES_PER_NAME 6
#define CLAIMED_NAME_TTL 120U
#define SETTLE_MS 30
#define PROBE_ROUND_MS 1100

/* Compares as lower than the addresses of iface1 (2001:db8:1::1, fe80::...) and as higher. */
static const struct net_in6_addr other_low = { { { 0, 0, 0, 0, 0, 0, 0, 0,
						   0, 0, 0, 0, 0, 0, 0, 1 } } };
static const struct net_in6_addr other_high = { { { 0xff, 0xff, 0, 0, 0, 0, 0, 0,
						    0, 0, 0, 0, 0, 0, 0, 1 } } };

static void release_captured_packets(void)
{
	probe_count = 0;

	for (size_t i = 0; i < responses_count; ++i) {
		net_pkt_unref(response_pkts[i]);
		response_pkts[i] = NULL;
	}
	responses_count = 0;

	while (k_sem_take(&wait_data, K_NO_WAIT) == 0) {
		/* drain */
	}
}

static void restart_name_claim(void)
{
#if defined(CONFIG_MDNS_RESPONDER_SHARED_NAME_PROBE)
	release_captured_packets();
	mdns_test_restart_name_claim();
#endif
}

static bool name_is_claimed(void)
{
#if defined(CONFIG_MDNS_RESPONDER_SHARED_NAME_PROBE)
	return mdns_test_name_is_claimed();
#else
	return false;
#endif
}

static void wait_for_claim(void)
{
#if defined(CONFIG_MDNS_RESPONDER_SHARED_NAME_PROBE)
	for (int i = 0; i < CLAIM_TIMEOUT_MS / 50 && !mdns_test_name_is_claimed(); i++) {
		k_sleep(K_MSEC(50));
	}

	zassert_true(mdns_test_name_is_claimed(), "The name was not claimed");
	k_sleep(K_MSEC(50));
#endif
}

static bool wait_for_probe_count(size_t count, int timeout_ms)
{
	for (int waited_ms = 0; probe_count < count && waited_ms < timeout_ms; waited_ms += 20) {
		k_sleep(K_MSEC(20));
	}

	return probe_count >= count;
}

/* The label of the name that probe n asks about. */
static void probe_label(size_t n, char *label, size_t size)
{
	const uint8_t *name = probe_pkts[n].dns + DNS_MSG_HEADER_SIZE;

	zassert_true(name[0] < size, "Label too long");
	memcpy(label, &name[1], name[0]);
	label[name[0]] = '\0';
}

/* The class of the question of probe n, in host order. */
static uint16_t probe_class(size_t n)
{
	const uint8_t *dns = probe_pkts[n].dns;
	size_t pos = DNS_MSG_HEADER_SIZE;

	while (dns[pos] != 0U) {
		pos += 1U + dns[pos];
	}

	return sys_get_be16(&dns[pos + 1U + DNS_QTYPE_LEN]);
}

static bool wait_for_probe_of(const char *label, int timeout_ms)
{
	char seen[16];

	for (int waited_ms = 0; waited_ms <= timeout_ms; waited_ms += 20) {
		for (size_t i = 0; i < probe_count; i++) {
			probe_label(i, seen, sizeof(seen));
			if (strcmp(seen, label) == 0) {
				return true;
			}
		}

		k_sleep(K_MSEC(20));
	}

	return false;
}

/* Header, then "<label>.local" and type, class: the part both kinds of message start with. */
static size_t put_question(uint8_t *buf, const char *label, uint16_t qtype, uint16_t qclass,
			   uint16_t questions)
{
	size_t pos = DNS_MSG_HEADER_SIZE;

	memset(buf, 0, DNS_MSG_HEADER_SIZE);
	buf[5] = questions;
	if (questions == 0) {
		return pos;
	}

	buf[pos++] = strlen(label);
	memcpy(&buf[pos], label, strlen(label));
	pos += strlen(label);
	buf[pos++] = 5;
	memcpy(&buf[pos], "local", 5);
	pos += 5;
	buf[pos++] = 0;
	sys_put_be16(qtype, &buf[pos]);
	sys_put_be16(qclass, &buf[pos + 2]);

	return pos + 4;
}

/* Type, class, TTL and rdata of an AAAA record, which follow its name. */
static size_t put_aaaa_fields(uint8_t *buf, size_t pos, const struct net_in6_addr *addr,
			      uint16_t class_)
{
	sys_put_be16(DNS_RR_TYPE_AAAA, &buf[pos]);
	sys_put_be16(class_, &buf[pos + 2]);
	sys_put_be32(120U, &buf[pos + 4]);
	sys_put_be16(sizeof(*addr), &buf[pos + 8]);
	memcpy(&buf[pos + 10], addr, sizeof(*addr));

	return pos + 10 + sizeof(*addr);
}

/* A probe of another host: "<label>.local ANY" with its address in the authority section. */
static void send_probe_of_other_host(const char *label, const struct net_in6_addr *addr)
{
	uint8_t msg[96];
	size_t len = put_question(msg, label, DNS_RR_TYPE_ANY, DNS_CLASS_IN | DNS_CLASS_FLUSH, 1);

	msg[9] = 1; /* one authority record */
	/* The name of the record points at the question's, which starts behind the header. */
	sys_put_be16(0xc000 | DNS_MSG_HEADER_SIZE, &msg[len]);
	len = put_aaaa_fields(msg, len + DNS_POINTER_SIZE, addr, DNS_CLASS_IN);
	send_msg(msg, len);
}

/* A response of another host that has the name: "<label>.local AAAA addr" with cache flush. */
static void send_answer_with_ttl(const char *label, const struct net_in6_addr *addr, uint32_t ttl)
{
	uint8_t msg[96];
	/* An answer has no question: the name stands at the start of the record. */
	size_t len = put_question(msg, label, 0, 0, 1) - DNS_QTYPE_LEN - DNS_QCLASS_LEN;

	msg[5] = 0;
	msg[7] = 1; /* one answer */
	msg[2] = 0x84; /* response, authoritative */
	len = put_aaaa_fields(msg, len, addr, DNS_CLASS_IN | DNS_CLASS_FLUSH);
	/* The TTL follows the name (a pointer-free name ends where the fixed fields start). */
	sys_put_be32(ttl, &msg[len - sizeof(*addr) - DNS_RDLENGTH_LEN - DNS_TTL_LEN]);
	send_msg(msg, len);
}

static void send_answer_of_other_host(const char *label, const struct net_in6_addr *addr)
{
	send_answer_with_ttl(label, addr, 120U);
}

/* A response of another host that has the name: "<label>.local A addr" with cache flush. */
static void send_a_answer_of_host(const char *label, const struct net_in_addr *addr)
{
	uint8_t msg[96];
	size_t len = put_question(msg, label, 0, 0, 1) - DNS_QTYPE_LEN - DNS_QCLASS_LEN;

	msg[5] = 0;
	msg[7] = 1;
	msg[2] = 0x84;
	sys_put_be16(DNS_RR_TYPE_A, &msg[len]);
	sys_put_be16(DNS_CLASS_IN | DNS_CLASS_FLUSH, &msg[len + 2]);
	sys_put_be32(120U, &msg[len + 4]);
	sys_put_be16(sizeof(*addr), &msg[len + 8]);
	memcpy(&msg[len + 10], addr, sizeof(*addr));
	send_msg(msg, len + 10 + sizeof(*addr));
}

static bool name_is_answered(const char *label)
{
	release_captured_packets();
	send_aaaa_query(label);

	return k_sem_take(&wait_data, K_MSEC(150)) == 0;
}

ZTEST(test_mdns_responder, test_name_probe_three_probes_then_claim)
{
	char label[16];
	struct dns_rr record;
	struct net_in6_addr addr;

	SKIP_UNLESS_NAME_PROBE();

	restart_name_claim();
	zassert_false(name_is_answered("zsdr"), "Answered while probing");
	/* The restart of a claimed name says goodbye first: let it out before the count. */
	k_sleep(K_MSEC(SETTLE_MS * 3));

	restart_name_claim();
	zassert_true(wait_for_probe_count(PROBES_PER_NAME, PROBE_ROUND_MS),
		     "Fewer than three probes");
	wait_for_claim();
	k_sleep(K_MSEC(300));
	zassert_equal(probe_count, PROBES_PER_NAME, "%zu probes", probe_count);

	for (size_t i = 0; i < probe_count; i++) {
		const uint8_t *dns = probe_pkts[i].dns;

		probe_label(i, label, sizeof(label));
		zassert_str_equal(label, "zsdr");
		zassert_equal(sys_get_be16(&dns[4]), 1, "Not one question");
		zassert_equal(probe_class(i) & DNS_CLASS_FLUSH, 0,
			      "The probe asks for a unicast response, which never arrives");
		zassert_true(sys_get_be16(&dns[8]) >= 1, "No records of ours in the probe");
	}

	/* The announcement, then answers: unique record, cache flush, the normal TTL. */
	zassert_true(responses_count >= 1, "No announcement");
	zassert_true(read_first_answer(response_pkts[0], &record, &addr) >= 1,
		     "Empty announcement");
	zassert_equal(net_ntohs(record.class_), DNS_CLASS_IN | DNS_CLASS_FLUSH);
	zassert_equal(net_ntohl(record.ttl), CLAIMED_NAME_TTL);
	release_captured_packets();
	expect_answer_flags("zsdr", DNS_CLASS_IN | DNS_CLASS_FLUSH, CLAIMED_NAME_TTL);
}

ZTEST(test_mdns_responder, test_claim_announces_the_open_services)
{
	bool found = false;

	SKIP_UNLESS_NAME_PROBE();

	/* A service opened before the listeners were ready is covered by the next address
	 * announcement; the claim is one.
	 */
	restart_name_claim();
	wait_for_claim();
	k_sleep(K_MSEC(300));

	for (size_t i = 0; i < responses_count; i++) {
		struct sd_record records[SD_RECORDS_MAX];
		uint16_t count = read_sd_records(response_pkts[i], records, SD_RECORDS_MAX);
		const struct sd_record *srv = find_sd_record(records, MIN(count, SD_RECORDS_MAX),
							     DNS_RR_TYPE_SRV);

		found = found || (srv != NULL && srv->port == 5353);
	}

	zassert_true(found, "No announcement of the open service after the claim");
}

ZTEST(test_mdns_responder, test_name_probe_conflict_takes_the_next_name)
{
	SKIP_UNLESS_NAME_PROBE();

	restart_name_claim();
	zassert_true(wait_for_probe_count(1, 400), "No probe");
	send_answer_of_other_host("zsdr", &other_high);
	zassert_true(wait_for_probe_of("zsdr-2", 1000), "Not probing zsdr-2");

	send_answer_of_other_host("zsdr-2", &other_high);
	zassert_true(wait_for_probe_of("zsdr-3", 1000), "Not probing zsdr-3");

	wait_for_claim();
	zassert_true(name_is_answered("zsdr-3"), "zsdr-3 not answered");
	zassert_false(name_is_answered("zsdr-2"), "zsdr-2 answered");
	zassert_false(name_is_answered("zsdr"), "zsdr answered");
}

ZTEST(test_mdns_responder, test_name_probe_own_packets_are_no_conflict)
{
	size_t own;

	SKIP_UNLESS_NAME_PROBE();

	restart_name_claim();
	zassert_true(wait_for_probe_count(PROBES_PER_NAME / 3, 400), "No probe");

	/* Packets go in on iface1: loop back the probe that offers its global address. */
	for (own = 0; own < probe_count; own++) {
		const uint8_t *data = probe_pkts[own].dns;
		size_t size = probe_pkts[own].len;
		bool found = false;

		for (size_t at = 0; at + sizeof(extra_addr) <= size; at++) {
			if (memcmp(&data[at], &extra_addr, sizeof(extra_addr)) == 0) {
				found = true;
				break;
			}
		}

		if (found) {
			break;
		}
	}
	zassert_true(own < probe_count, "No probe of iface1");
	send_msg(probe_pkts[own].dns, probe_pkts[own].len);
	send_answer_of_other_host("zsdr", &extra_addr);

	wait_for_claim();
	zassert_equal(probe_count, PROBES_PER_NAME, "%zu probes: the name was probed again",
		      probe_count);
	zassert_true(name_is_answered("zsdr"), "zsdr not answered");
}

ZTEST(test_mdns_responder, test_name_probe_lost_tie_waits_then_renames)
{
	size_t probes;

	SKIP_UNLESS_NAME_PROBE();

	restart_name_claim();
	zassert_true(wait_for_probe_count(1, 400), "No probe");
	send_probe_of_other_host("zsdr", &other_high);
	k_sleep(K_MSEC(100));
	probes = probe_count;

	k_sleep(K_MSEC(600));
	zassert_equal(probe_count, probes, "Probed again within the second of waiting");
	zassert_true(wait_for_probe_count(probes + 1, 700), "Did not probe again");

	send_answer_of_other_host("zsdr", &other_high);
	zassert_true(wait_for_probe_of("zsdr-2", 1000), "Not probing zsdr-2");
}

ZTEST(test_mdns_responder, test_name_probe_won_tie_goes_on)
{
	SKIP_UNLESS_NAME_PROBE();

	restart_name_claim();
	zassert_true(wait_for_probe_count(1, 400), "No probe");
	send_probe_of_other_host("zsdr", &other_low);

	wait_for_claim();
	zassert_equal(probe_count, PROBES_PER_NAME, "%zu probes: the round was interrupted",
		      probe_count);
	zassert_true(name_is_answered("zsdr"), "zsdr not answered");
}

ZTEST(test_mdns_responder, test_name_probe_for_claimed_name_is_answered)
{
	struct dns_rr record;
	struct net_in6_addr addr;

	SKIP_UNLESS_NAME_PROBE();

	restart_name_claim();
	wait_for_claim();
	release_captured_packets();

	send_probe_of_other_host("zsdr", &other_low);
	zassert_ok(k_sem_take(&wait_data, RESPONSE_TIMEOUT), "The probe was not answered");
	zassert_true(read_first_answer(response_pkts[0], &record, &addr) >= 1, "No answer");
	zassert_equal(net_ntohs(record.class_), DNS_CLASS_IN | DNS_CLASS_FLUSH);
	zassert_equal(net_ntohl(record.ttl), CLAIMED_NAME_TTL);
}

ZTEST(test_mdns_responder, test_name_probe_conflict_after_claim_probes_then_renames)
{
	SKIP_UNLESS_NAME_PROBE();

	restart_name_claim();
	wait_for_claim();
	release_captured_packets();

	send_answer_of_other_host("zsdr", &other_high);
	zassert_true(wait_for_probe_of("zsdr", 500), "Not probing the claimed name again");
	zassert_false(name_is_answered("zsdr"), "Answered while probing again");

	send_answer_of_other_host("zsdr", &other_high);
	zassert_true(wait_for_probe_of("zsdr-2", 1000), "Not probing zsdr-2");
	wait_for_claim();
	zassert_true(name_is_answered("zsdr-2"), "zsdr-2 not answered");
}

ZTEST(test_mdns_responder, test_name_probe_link_up_probes_again)
{
	SKIP_UNLESS_NAME_PROBE();

	restart_name_claim();
	wait_for_claim();
	release_captured_packets();

	zassert_ok(net_if_down(iface1), "Cannot bring the interface down");
	zassert_ok(net_if_up(iface1), "Cannot bring the interface back up");

	zassert_true(wait_for_probe_count(3, PROBE_ROUND_MS + 400), "No new probes after link up");
	wait_for_claim();
	zassert_true(name_is_answered("zsdr"), "zsdr not answered");
}

#define ADDR_SLOTS 16
#define RATE_LIMIT_CONFLICTS 15
#define RATE_LIMIT_PENALTY_MS 5000

static struct net_if *second_iface(void)
{
	return net_if_get_by_index(2);
}

static enum net_addr_state saved_states[ADDR_SLOTS];
static size_t saved_count;
static bool restore_states;

static void swap_state(enum net_addr_state *state)
{
	size_t slot = saved_count++ % ADDR_SLOTS;

	if (restore_states) {
		*state = saved_states[slot];
		return;
	}

	saved_states[slot] = *state;
	*state = NET_ADDR_TENTATIVE;
}

static void swap_v6_state(struct net_if *iface, struct net_if_addr *ifaddr, void *user_data)
{
	swap_state(&ifaddr->addr_state);
}

static void swap_v4_state(struct net_if *iface, struct net_if_addr *ifaddr, void *user_data)
{
	swap_state(&ifaddr->addr_state);
}

/* Makes every address of both interfaces unanswerable, or gives the states back. */
static void hide_addresses(bool restore)
{
	restore_states = restore;
	saved_count = 0;
	net_if_ipv6_addr_foreach(iface1, swap_v6_state, NULL);
	net_if_ipv6_addr_foreach(second_iface(), swap_v6_state, NULL);
	net_if_ipv4_addr_foreach(iface1, swap_v4_state, NULL);
	net_if_ipv4_addr_foreach(second_iface(), swap_v4_state, NULL);
}

ZTEST(test_mdns_responder, test_name_probe_waits_for_an_address)
{
	SKIP_UNLESS_NAME_PROBE();

	hide_addresses(false);
	restart_name_claim();
	k_sleep(K_MSEC(PROBE_ROUND_MS + 300));
	hide_addresses(true);
	zassert_equal(probe_count, 0, "%zu probes without an address", probe_count);
	zassert_false(name_is_claimed(), "Claimed without an address");

	net_mgmt_event_notify(NET_EVENT_IPV6_DAD_SUCCEED, iface1);
	/* Sooner than the retry of a second: the event starts the round. */
	zassert_true(wait_for_probe_count(1, 600), "The new address did not start the probe");
	wait_for_claim();
	zassert_true(name_is_answered("zsdr"), "zsdr not answered");
}

static bool probe_offers_ipv4(const struct net_in_addr *addr, size_t *index)
{
	for (size_t n = 0; n < probe_count; n++) {
		for (size_t at = 0; at + sizeof(*addr) <= probe_pkts[n].len; at++) {
			if (memcmp(&probe_pkts[n].dns[at], addr, sizeof(*addr)) == 0) {
				*index = n;
				return true;
			}
		}
	}

	return false;
}

ZTEST(test_mdns_responder, test_name_probe_address_replaced_is_no_conflict)
{
	struct net_in_addr link_local = { { { 169, 254, 7, 7 } } };
	struct net_if_addr *ifaddr;
	size_t own = 0;

	SKIP_UNLESS_NAME_PROBE();

	ifaddr = net_if_ipv4_addr_add(iface1, &link_local, NET_ADDR_MANUAL, 0);
	zassert_not_null(ifaddr, "Cannot add the address");
	ifaddr->addr_state = NET_ADDR_PREFERRED;
	k_sleep(K_MSEC(SETTLE_MS));

	restart_name_claim();
	zassert_true(wait_for_probe_count(1, 400), "No probe");
	zassert_true(probe_offers_ipv4(&link_local, &own), "The probe lacks the address");

	/* A lease replaces the link-local address; the probe of ours comes back with it. */
	zassert_true(net_if_ipv4_addr_rm(iface1, &link_local), "Cannot remove the address");
	send_msg(probe_pkts[own].dns, probe_pkts[own].len);
	send_a_answer_of_host("zsdr", &link_local);

	wait_for_claim();
	zassert_true(name_is_answered("zsdr"), "A packet of ours renamed the board");
	zassert_false(wait_for_probe_of("zsdr-2", 200), "zsdr-2 is probed");
}

static bool sent_response_has_ipv4(const struct net_in_addr *addr)
{
	uint8_t msg[256];

	for (size_t n = 0; n < responses_count; n++) {
		size_t len = net_buf_linearize(msg, sizeof(msg), response_pkts[n]->buffer, 0,
					       sizeof(msg));

		for (size_t at = 0; at + sizeof(*addr) <= len; at++) {
			if (memcmp(&msg[at], addr, sizeof(*addr)) == 0) {
				return true;
			}
		}
	}

	return false;
}

/* A DHCP address is tentative while the conflict detection runs. The claimed name leaves it
 * out then and is announced again, now with the A record, when the detection has succeeded.
 */
ZTEST(test_mdns_responder, test_name_claim_announces_ipv4_after_conflict_detection)
{
	struct net_in_addr leased = { { { 192, 0, 2, 77 } } };
	struct net_if_addr *ifaddr;

	SKIP_UNLESS_NAME_PROBE();

	restart_name_claim();
	wait_for_claim();
	release_captured_packets();

	ifaddr = net_if_ipv4_addr_add(iface1, &leased, NET_ADDR_MANUAL, 0);
	zassert_not_null(ifaddr, "Cannot add the address");
	ifaddr->addr_state = NET_ADDR_TENTATIVE;
	net_mgmt_event_notify_with_info(NET_EVENT_IPV4_ADDR_ADD, iface1, &leased, sizeof(leased));

	k_sleep(K_MSEC(PROBE_ROUND_MS));
	zassert_false(sent_response_has_ipv4(&leased), "A tentative address was announced");

	release_captured_packets();
	ifaddr->addr_state = NET_ADDR_PREFERRED;
	net_mgmt_event_notify_with_info(NET_EVENT_IPV4_ACD_SUCCEED, iface1, &leased,
					sizeof(leased));

	for (int waited_ms = 0; waited_ms < PROBE_ROUND_MS && !sent_response_has_ipv4(&leased);
	     waited_ms += 20) {
		k_sleep(K_MSEC(20));
	}

	zassert_true(sent_response_has_ipv4(&leased), "No announcement with the A record");

	net_if_ipv4_addr_rm(iface1, &leased);
}

/* The first label of the name the response answers for. */
static void response_label(struct net_pkt *pkt, char *label, size_t size)
{
	struct dns_header header;
	uint8_t len;

	net_pkt_cursor_init(pkt);
	net_pkt_set_overwrite(pkt, true);
	zassert_ok(net_pkt_skip(pkt, NET_IPV6UDPH_LEN), "net_pkt skip failed");
	zassert_ok(net_pkt_read(pkt, &header, sizeof(header)), "net_pkt read failed");
	zassert_ok(net_pkt_read(pkt, &len, sizeof(len)), "net_pkt read failed");
	zassert_true(len < size, "Label too long");
	zassert_ok(net_pkt_read(pkt, label, len), "net_pkt read failed");
	label[len] = '\0';
}

/* Whether a TTL 0 answer for the name was sent. */
static bool goodbye_was_sent(const char *name)
{
	for (size_t i = 0; i < responses_count; i++) {
		struct dns_rr record;
		struct net_in6_addr addr;
		char label[16];

		response_label(response_pkts[i], label, sizeof(label));
		if (strcmp(label, name) != 0) {
			continue;
		}

		if (read_first_answer(response_pkts[i], &record, &addr) >= 1 &&
		    net_ntohl(record.ttl) == 0U) {
			return true;
		}
	}

	return false;
}

ZTEST(test_mdns_responder, test_name_probe_rename_sends_a_goodbye)
{
	SKIP_UNLESS_NAME_PROBE();

	restart_name_claim();
	wait_for_claim();
	release_captured_packets();

	/* The first conflict probes the claimed name again, the second one moves on. */
	send_answer_of_other_host("zsdr", &other_high);
	zassert_true(wait_for_probe_of("zsdr", 500), "Not probing the claimed name again");
	zassert_false(goodbye_was_sent("zsdr"), "A goodbye for the name we probe again");

	send_answer_of_other_host("zsdr", &other_high);
	zassert_true(wait_for_probe_of("zsdr-2", 1000), "Not probing zsdr-2");
	k_sleep(K_MSEC(300));
	zassert_true(goodbye_was_sent("zsdr"), "No goodbye for the name we gave up");
}

ZTEST(test_mdns_responder, test_name_probe_second_conflict_keeps_the_pending_goodbye)
{
	SKIP_UNLESS_NAME_PROBE();

	restart_name_claim();
	wait_for_claim();
	release_captured_packets();

	/* Back to back, before the work item sends anything: zsdr is probed again, given up for
	 * zsdr-2, and zsdr-2 is lost to the third conflict.
	 */
	send_answer_of_other_host("zsdr", &other_high);
	send_answer_of_other_host("zsdr", &other_high);
	send_answer_of_other_host("zsdr-2", &other_high);
	zassert_true(wait_for_probe_of("zsdr-3", 1500), "Not probing zsdr-3");
	k_sleep(K_MSEC(300));
	zassert_true(goodbye_was_sent("zsdr"), "The conflicts dropped the goodbye for zsdr");
}

ZTEST(test_mdns_responder, test_name_probe_same_name_again_sends_no_goodbye)
{
	SKIP_UNLESS_NAME_PROBE();

	restart_name_claim();
	wait_for_claim();
	release_captured_packets();

	zassert_ok(net_if_down(iface1), "Cannot bring the interface down");
	zassert_ok(net_if_up(iface1), "Cannot bring the interface back up");
	zassert_true(wait_for_probe_count(3, PROBE_ROUND_MS + 400), "No new probes after link up");
	wait_for_claim();
	zassert_false(goodbye_was_sent("zsdr"), "A goodbye for the name we keep");
}

ZTEST(test_mdns_responder, test_name_probe_foreign_goodbye_is_no_conflict)
{
	SKIP_UNLESS_NAME_PROBE();

	restart_name_claim();
	zassert_true(wait_for_probe_count(1, 400), "No probe");

	send_answer_with_ttl("zsdr", &other_high, 0U);
	wait_for_claim();
	zassert_true(name_is_answered("zsdr"), "A goodbye of another host renamed the board");
	zassert_false(wait_for_probe_of("zsdr-2", 200), "zsdr-2 is probed");
}

ZTEST(test_mdns_responder, test_name_probe_rate_limit_after_fifteen_conflicts)
{
	char label[16];

	SKIP_UNLESS_NAME_PROBE();

	restart_name_claim();
	zassert_true(wait_for_probe_count(1, 400), "No probe");

	for (int n = 1; n <= RATE_LIMIT_CONFLICTS; n++) {
		if (n == 1) {
			snprintk(label, sizeof(label), "zsdr");
		} else {
			snprintk(label, sizeof(label), "zsdr-%d", n);
		}
		send_answer_of_other_host(label, &other_high);
		k_sleep(K_MSEC(SETTLE_MS));
	}

	release_captured_packets();
	k_sleep(K_MSEC(RATE_LIMIT_PENALTY_MS - 1000));
	zassert_equal(probe_count, 0, "Probed within the 5 s after the fifteenth conflict");
	zassert_true(wait_for_probe_count(1, 1500 + 400), "No probe after the wait");
}

ZTEST(test_mdns_responder, test_name_probe_link_down_while_probing)
{
	SKIP_UNLESS_NAME_PROBE();

	restart_name_claim();
	zassert_true(wait_for_probe_count(1, 400), "No probe");

	zassert_ok(net_if_down(iface1), "Cannot bring the interface down");
	zassert_ok(net_if_down(second_iface()), "Cannot bring the second interface down");
	release_captured_packets();
	k_sleep(K_MSEC(PROBE_ROUND_MS + 300));
	zassert_false(name_is_claimed(), "Claimed with the link down");
	zassert_equal(probe_count, 0, "%zu probes went out with the link down", probe_count);

	zassert_ok(net_if_up(iface1), "Cannot bring the interface back up");
	zassert_ok(net_if_up(second_iface()), "Cannot bring the second interface back up");
	wait_for_claim();
	zassert_true(name_is_answered("zsdr"), "zsdr not answered");
}

ZTEST_SUITE(test_mdns_responder, NULL, test_setup, before, cleanup, NULL);
