/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/* Tests for the external transmitter hook (CONFIG_NET_TCP_EXT_TX). The stack runs as the
 * server on a dummy interface. Every segment it sends is captured by the tcp_send_cb hook
 * and dropped, the peer is played by the test with net_recv_data().
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(net_test, CONFIG_NET_TCP_LOG_LEVEL);

#include <errno.h>
#include <string.h>
#include <zephyr/net/dummy.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/tcp_ext_tx.h>

#include "ipv4.h"
#include "tcp_internal.h"

#include <zephyr/ztest.h>

#define MY_PORT   4242
#define PEER_PORT 5555

#define PEER_ISN 1000U
#define PEER_WIN 8000U
#define PEER_WSHIFT 3U

/* The window the stack sees: scaled only when the stack honours the peer's window scale. */
#define PEER_WIN_SEEN (IS_ENABLED(CONFIG_NET_TCP_WINDOW_SCALE) ? (PEER_WIN << PEER_WSHIFT) : PEER_WIN)

static struct net_in_addr my_addr = { { { 192, 0, 2, 1 } } };
static struct net_in_addr peer_addr = { { { 192, 0, 2, 2 } } };
static struct net_sockaddr_in my_addr_s = {
	.sin_family = NET_AF_INET,
	.sin_port = net_htons(MY_PORT),
	.sin_addr = { { { 192, 0, 2, 1 } } },
};

static struct net_if *net_iface;

/* Captured segments of the stack. */
struct cap {
	uint8_t flags;
	uint32_t seq;
	uint32_t ack;
	size_t len;
};

static struct cap caps[16];
static int ncap;

/* Peer state: next sequence number the peer sends, our initial sequence number + 1. */
static uint32_t peer_seq;
static uint32_t base;

static struct net_context *srv;
static struct net_context *acc;
static bool acc_released;
static K_SEM_DEFINE(accept_sem, 0, 1);

/* Owner side. */
static struct net_tcp_ext ext;
static struct net_tcp_ext_info info;
static struct net_tcp_ext_ack last_ack;
static int n_ack;
static int n_queue;
static size_t last_queue_len;
static char last_queue_data[16];
static int queue_err;
static int n_closed;
static int closed_status;
static int n_detaching;
/* When not 0, the detaching hook moves snd_nxt to base + this (the owner flushes). */
static uint32_t detach_nxt;
static size_t rx_bytes;
static struct k_work_delayable ready_work;
static struct net_context *ready_ctx;

static int cap_cb(struct net_pkt *pkt)
{
	NET_PKT_DATA_ACCESS_DEFINE(tcp_access, struct tcphdr);
	struct tcphdr *th;
	size_t hdr_len;

	net_pkt_cursor_init(pkt);
	net_pkt_set_overwrite(pkt, true);
	if (net_pkt_skip(pkt, net_pkt_ip_hdr_len(pkt) + net_pkt_ip_opts_len(pkt)) == 0) {
		th = (struct tcphdr *)net_pkt_get_data(pkt, &tcp_access);
		if (th != NULL && ncap < ARRAY_SIZE(caps)) {
			hdr_len = net_pkt_ip_hdr_len(pkt) + net_pkt_ip_opts_len(pkt) +
				  th_off(th) * 4U;
			caps[ncap].flags = th_flags(th);
			caps[ncap].seq = th_seq(th);
			caps[ncap].ack = th_ack(th);
			caps[ncap].len = net_pkt_get_len(pkt) - hdr_len;
			ncap++;
		}
	}

	net_pkt_unref(pkt);

	return 0;
}

static int tester_send(const struct device *dev, struct net_pkt *pkt)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(pkt);

	return 0;
}

static int dev_init(const struct device *dev)
{
	ARG_UNUSED(dev);

	return 0;
}

static uint8_t mac_addr[6] = { 0x00, 0x00, 0x5E, 0x00, 0x53, 0x01 };

static void iface_init(struct net_if *iface)
{
	net_if_set_link_addr(iface, mac_addr, sizeof(mac_addr), NET_LINK_ETHERNET);
}

static struct dummy_api if_api = {
	.iface_api.init = iface_init,
	.send = tester_send,
};

NET_DEVICE_INIT(net_tcp_ext_test, "net_tcp_ext_test", dev_init, NULL, NULL, NULL,
		CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &if_api, DUMMY_L2,
		NET_L2_GET_CTX_TYPE(DUMMY_L2), 127);

/* Build a segment from the peer to us. */
static struct net_pkt *peer_pkt(uint8_t flags, uint32_t seq, uint32_t ack, const uint8_t *opts,
				size_t opts_len, const uint8_t *data, size_t len)
{
	NET_PKT_DATA_ACCESS_DEFINE(tcp_access, struct tcphdr);
	struct net_pkt *pkt;
	struct tcphdr *th;

	pkt = net_pkt_alloc_with_buffer(net_iface, sizeof(struct tcphdr) + opts_len + len,
					NET_AF_INET, NET_IPPROTO_TCP, K_NO_WAIT);
	zassert_not_null(pkt, "no packet");
	zassert_ok(net_ipv4_create(pkt, &peer_addr, &my_addr));

	th = (struct tcphdr *)net_pkt_get_data(pkt, &tcp_access);
	zassert_not_null(th);
	memset(th, 0, sizeof(*th));
	th->th_sport = net_htons(PEER_PORT);
	th->th_dport = net_htons(MY_PORT);
	th->th_off = 5U + opts_len / 4U;
	th->th_flags = flags;
	th->th_win = net_htons(PEER_WIN);
	th->th_seq = net_htonl(seq);
	th->th_ack = net_htonl(ack);
	zassert_ok(net_pkt_set_data(pkt, &tcp_access));

	if (opts_len > 0) {
		zassert_ok(net_pkt_write(pkt, opts, opts_len));
	}

	if (len > 0) {
		zassert_ok(net_pkt_write(pkt, data, len));
	}

	net_pkt_cursor_init(pkt);
	zassert_ok(net_ipv4_finalize(pkt, NET_IPPROTO_TCP));

	return pkt;
}

static void inject(struct net_pkt *pkt)
{
	zassert_ok(net_recv_data(net_iface, pkt));
	k_msleep(30);
}

static void peer_send(uint8_t flags, uint32_t ack, uint16_t win_unused, const uint8_t *opts,
		      size_t opts_len, const uint8_t *data, size_t len)
{
	ARG_UNUSED(win_unused);
	inject(peer_pkt(flags, peer_seq, ack, opts, opts_len, data, len));
	peer_seq += len;
}

static const struct cap *find_cap(uint8_t flags)
{
	for (int i = 0; i < ncap; i++) {
		if (caps[i].flags == flags) {
			return &caps[i];
		}
	}

	return NULL;
}

/* Ops of the owner. */
static void t_ack(void *user, const struct net_tcp_ext_ack *a)
{
	ARG_UNUSED(user);

	last_ack = *a;
	n_ack++;
}

static int t_queue(void *user, const void *data, size_t len, const struct net_msghdr *msg)
{
	ARG_UNUSED(user);
	ARG_UNUSED(msg);

	n_queue++;
	last_queue_len = len;
	memcpy(last_queue_data, data, MIN(len, sizeof(last_queue_data)));

	return queue_err != 0 ? queue_err : (int)len;
}

static void t_closed(void *user, int status)
{
	ARG_UNUSED(user);

	n_closed++;
	closed_status = status;
}

static void t_detaching(void *user)
{
	ARG_UNUSED(user);

	n_detaching++;
	if (detach_nxt != 0U) {
		(void)atomic_set(&ext.snd_nxt, base + detach_nxt);
	}
}

static void ready_fn(struct k_work *work)
{
	ARG_UNUSED(work);

	net_tcp_ext_tx_ready(ready_ctx);
}

static const struct net_tcp_ext_ops ops = {
	.ack = t_ack,
	.queue = t_queue,
	.detaching = t_detaching,
	.closed = t_closed,
};

static const struct net_tcp_ext_ops ops_noqueue = {
	.ack = t_ack,
	.closed = t_closed,
};

static void accept_cb(struct net_context *ctx, struct net_sockaddr *addr, net_socklen_t addrlen,
		      int status, void *user_data)
{
	zassert_ok(status);
	acc = ctx;
	net_context_ref(ctx);
	k_sem_give(&accept_sem);
}

static void recv_cb(struct net_context *ctx, struct net_pkt *pkt, union net_ip_header *ip_hdr,
		    union net_proto_header *proto_hdr, int status, void *user_data)
{
	if (pkt != NULL) {
		rx_bytes += net_pkt_remaining_data(pkt);
		net_pkt_unref(pkt);
	}
}

static void *presetup(void)
{
	net_iface = net_if_get_first_by_type(&NET_L2_GET_NAME(DUMMY));
	zassert_not_null(net_iface, "no interface");
	zassert_not_null(net_if_ipv4_addr_add(net_iface, &my_addr, NET_ADDR_MANUAL, 0));

	return NULL;
}

/* Handshake as the server, ends with an established connection `acc`. */
static void before(void *fixture)
{
	static const uint8_t syn_opts[] = {
		0x02, 0x04, 0x05, 0xb4, /* MSS 1460 */
		0x04, 0x02,             /* SACK permitted */
		0x01, 0x03, 0x03, PEER_WSHIFT, /* NOP, window scale */
		0x01, 0x01, 0x01, 0x01, /* NOP padding */
	};

	ARG_UNUSED(fixture);

	memset(&ext, 0, sizeof(ext));
	memset(&info, 0, sizeof(info));
	memset(&last_ack, 0, sizeof(last_ack));
	n_ack = n_queue = n_closed = closed_status = queue_err = 0;
	n_detaching = 0;
	detach_nxt = 0U;
	rx_bytes = 0U;
	k_work_init_delayable(&ready_work, ready_fn);
	ncap = 0;
	acc = NULL;
	acc_released = false;
	ext.ops = &ops;
	k_sem_reset(&accept_sem);

	tcp_send_cb = cap_cb;

	zassert_ok(net_context_get(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP, &srv));
	net_context_ref(srv);
	zassert_ok(net_context_bind(srv, (struct net_sockaddr *)&my_addr_s,
				    sizeof(struct net_sockaddr_in)));
	zassert_ok(net_context_listen(srv, 1));
	zassert_ok(net_context_accept(srv, accept_cb, K_NO_WAIT, NULL));

	peer_seq = PEER_ISN;
	inject(peer_pkt(SYN, peer_seq, 0, syn_opts, sizeof(syn_opts), NULL, 0));
	peer_seq++;

	zassert_equal(ncap, 1, "no SYN-ACK");
	zassert_equal(caps[0].flags, SYN | ACK);
	zassert_equal(caps[0].ack, peer_seq);
	base = caps[0].seq + 1U;

	inject(peer_pkt(ACK, peer_seq, base, NULL, 0, NULL, 0));
	zassert_ok(k_sem_take(&accept_sem, K_MSEC(100)), "not accepted");
	acc->recv_cb = recv_cb;
	ncap = 0;
}

static void after(void *fixture)
{
	ARG_UNUSED(fixture);

	/* Whatever state the connection is in, a RST ends it. */
	inject(peer_pkt(RST, peer_seq, 0, NULL, 0, NULL, 0));
	tcp_send_cb = NULL;

	net_context_put(srv);
	if (acc != NULL && !acc_released) {
		net_context_put(acc);
	}

	k_msleep(20);
}

static void do_attach(void)
{
	zassert_ok(net_tcp_ext_attach(acc, &ext, &info));
}

/* The owner's send state, as if it had sent `sent` bytes and got `acked` of them acknowledged. */
static void owner_state(uint32_t acked, uint32_t sent)
{
	(void)atomic_set(&ext.snd_una, base + acked);
	(void)atomic_set(&ext.snd_nxt, base + sent);
}

ZTEST_SUITE(net_tcp_ext_tx, NULL, presetup, before, after, NULL);

ZTEST(net_tcp_ext_tx, test_attach)
{
	static const char data[100];
	struct net_tcp_ext_info i2;

	zassert_equal(net_tcp_ext_attach(acc, NULL, &info), -EINVAL);
	ext.ops = NULL;
	zassert_equal(net_tcp_ext_attach(acc, &ext, &info), -EINVAL);
	ext.ops = &ops;

	/* Unacknowledged data in the stack's own queue. */
	zassert_true(net_context_send(acc, data, sizeof(data), NULL, K_NO_WAIT, NULL) > 0);
	k_msleep(20);
	zassert_equal(net_tcp_ext_attach(acc, &ext, &info), -EBUSY);

	inject(peer_pkt(ACK, peer_seq, base + sizeof(data), NULL, 0, NULL, 0));
	do_attach();

	zassert_equal(net_tcp_ext_attach(acc, &ext, &i2), -EALREADY);
	zassert_equal(info.iss, base - 1U);
	zassert_equal(atomic_get(&ext.snd_una), base + sizeof(data));
	zassert_equal(atomic_get(&ext.snd_nxt), base + sizeof(data));
	zassert_equal(atomic_get(&ext.rcv_nxt), peer_seq);
	zassert_true(atomic_get(&ext.rcv_wnd) > 0);
	zassert_true(info.mss > 0 && info.mss <= 1460U, "mss %u", info.mss);
	zassert_true(info.peer_win > 0 && info.peer_win <= PEER_WIN_SEEN, "win %u", info.peer_win);
	zassert_true(info.sack_perm, "SACK permitted not negotiated");
	if (IS_ENABLED(CONFIG_NET_TCP_WINDOW_SCALE)) {
		zassert_equal(info.peer_win, PEER_WIN_SEEN, "win %u", info.peer_win);
		zassert_equal(info.peer_wscale, PEER_WSHIFT);
	} else {
		zassert_equal(info.peer_wscale, 0U);
	}
	zassert_equal(info.iface, net_iface);
	zassert_equal(info.local.ss_family, NET_AF_INET);
	zassert_equal(net_ntohs(net_sin((struct net_sockaddr *)&info.local)->sin_port), MY_PORT);
	zassert_equal(net_ntohs(net_sin((struct net_sockaddr *)&info.remote)->sin_port), PEER_PORT);
}

ZTEST(net_tcp_ext_tx, test_ack_forward)
{
	/* NOP NOP SACK(2 blocks) */
	uint8_t opts[20] = { 0x01, 0x01, 0x05, 0x12 };
	static const uint8_t data[10] = "0123456789";
	uint32_t blocks[4] = {
		net_htonl(base + 1500), net_htonl(base + 2000),
		net_htonl(base + 2500), net_htonl(base + 2900),
	};

	do_attach();
	owner_state(0, 3000);
	memcpy(&opts[4], blocks, sizeof(blocks));

	peer_send(ACK, base + 1000, 0, opts, sizeof(opts), NULL, 0);
	zassert_equal(n_ack, 1);
	zassert_equal(last_ack.seq, peer_seq);
	zassert_equal(last_ack.ack, base + 1000);
	zassert_equal(last_ack.win, PEER_WIN_SEEN);
	zassert_equal(last_ack.len, 0);
	zassert_equal(last_ack.flags, ACK);
	zassert_equal(last_ack.nsack, 2);
	zassert_equal(last_ack.sack[0][0], base + 1500);
	zassert_equal(last_ack.sack[0][1], base + 2000);
	zassert_equal(last_ack.sack[1][0], base + 2500);
	zassert_equal(last_ack.sack[1][1], base + 2900);

	peer_send(ACK, base + 1000, 0, NULL, 0, NULL, 0);
	zassert_equal(n_ack, 2);
	zassert_equal(last_ack.nsack, 0);

	/* Data segments are forwarded too, and still received by the stack. */
	peer_send(PSH | ACK, base + 2000, 0, NULL, 0, data, sizeof(data));
	zassert_equal(n_ack, 3);
	zassert_equal(last_ack.len, sizeof(data));
	zassert_equal(last_ack.flags, PSH | ACK);
	zassert_equal(atomic_get(&ext.rcv_nxt), peer_seq);

	/* Nothing was queued or retransmitted by the stack. */
	zassert_is_null(find_cap(PSH | ACK));
}

ZTEST(net_tcp_ext_tx, test_ack_acceptance)
{
	uint32_t nxt = base + 2000;

	do_attach();
	owner_state(2000, 2000);

	/* Up to snd_nxt, and down to snd_una - 65535, is accepted. */
	peer_send(ACK, nxt, 0, NULL, 0, NULL, 0);
	zassert_equal(n_ack, 1);
	peer_send(ACK, nxt - 65535U, 0, NULL, 0, NULL, 0);
	zassert_equal(n_ack, 2);

	/* One more on either side is not: dropped, and answered with an ACK at snd_nxt. */
	ncap = 0;
	peer_send(ACK, nxt + 1U, 0, NULL, 0, NULL, 0);
	zassert_equal(n_ack, 2);
	zassert_equal(ncap, 1);
	zassert_equal(caps[0].flags, ACK);
	zassert_equal(caps[0].seq, nxt);

	ncap = 0;
	peer_send(ACK, nxt - 65536U, 0, NULL, 0, NULL, 0);
	zassert_equal(n_ack, 2);
	zassert_equal(ncap, 1);
	zassert_equal(caps[0].seq, nxt);
}

ZTEST(net_tcp_ext_tx, test_pure_ack_seq)
{
	static uint8_t data[100];
	const struct cap *c;

	do_attach();
	owner_state(0, 5000);

	/* The ACK for received data is delayed, wait for it. */
	peer_send(PSH | ACK, base + 10, 0, NULL, 0, data, sizeof(data));
	k_msleep(CONFIG_NET_TCP_ACK_DELAY + 100);
	c = find_cap(ACK);
	zassert_not_null(c, "no ACK");
	zassert_equal(c->seq, base + 5000);
	zassert_equal(c->ack, peer_seq);

	/* The sequence number follows the owner. */
	owner_state(0, 6000);
	ncap = 0;
	peer_send(PSH | ACK, base + 10, 0, NULL, 0, data, sizeof(data));
	k_msleep(CONFIG_NET_TCP_ACK_DELAY + 100);
	c = find_cap(ACK);
	zassert_not_null(c, "no ACK");
	zassert_equal(c->seq, base + 6000);
	zassert_equal(c->ack, peer_seq);
}

ZTEST(net_tcp_ext_tx, test_queue_forward)
{
	do_attach();

	zassert_equal(net_tcp_queue(acc, "hello", 5, NULL), 5);
	zassert_equal(n_queue, 1);
	zassert_equal(last_queue_len, 5);
	zassert_mem_equal(last_queue_data, "hello", 5);

	queue_err = -EAGAIN;
	zassert_equal(net_tcp_queue(acc, "hello", 5, NULL), -EAGAIN);
	zassert_equal(n_queue, 2);

	queue_err = 0;
	ext.ops = &ops_noqueue;
	zassert_equal(net_tcp_queue(acc, "hello", 5, NULL), -EPIPE);
	zassert_equal(n_queue, 2);

	/* The stack sent nothing of its own. */
	zassert_equal(ncap, 0);
}

ZTEST(net_tcp_ext_tx, test_fin_detach)
{
	const struct cap *c;

	do_attach();
	owner_state(500, 700);

	peer_send(FIN | ACK, base + 500, 0, NULL, 0, NULL, 0);
	peer_seq++; /* the FIN */

	zassert_equal(n_ack, 1);
	zassert_equal(n_closed, 1);
	zassert_equal(closed_status, 0);

	/* The FIN goes out at the owner's snd_nxt. */
	c = find_cap(FIN | ACK);
	zassert_not_null(c, "no FIN");
	zassert_equal(c->seq, base + 700);
	zassert_equal(c->ack, peer_seq);

	zassert_equal(net_tcp_ext_detach(acc, 0), -ENOENT);

	/* Our FIN acknowledged: the connection ends, the owner is not told twice. */
	inject(peer_pkt(ACK, peer_seq, base + 701, NULL, 0, NULL, 0));
	zassert_equal(n_closed, 1);
}

ZTEST(net_tcp_ext_tx, test_rst_closed)
{
	do_attach();
	owner_state(0, 700);

	inject(peer_pkt(RST, peer_seq, 0, NULL, 0, NULL, 0));

	zassert_equal(n_closed, 1);
	zassert_equal(closed_status, -ECONNRESET);
}

ZTEST(net_tcp_ext_tx, test_detach)
{
	static const char data[10];
	const struct cap *c;

	zassert_equal(net_tcp_ext_detach(acc, 100), -ENOENT);

	do_attach();
	owner_state(50, 100);
	zassert_equal(net_tcp_ext_detach(acc, 4000), -EBUSY);

	owner_state(100, 100);
	zassert_ok(net_tcp_ext_detach(acc, 4000));
	zassert_equal(n_closed, 0);
	zassert_equal(net_tcp_ext_detach(acc, 4000), -ENOENT);

	/* The stack sends again and continues at the owner's snd_nxt. */
	ncap = 0;
	zassert_equal(net_context_send(acc, data, sizeof(data), NULL, K_NO_WAIT, NULL),
		      sizeof(data));
	k_msleep(20);
	c = find_cap(PSH | ACK);
	zassert_not_null(c, "no data segment");
	zassert_equal(c->seq, base + 100);
	zassert_equal(c->len, sizeof(data));

	/* ACKs are handled by the stack again, not forwarded. */
	inject(peer_pkt(ACK, peer_seq, base + 100 + sizeof(data), NULL, 0, NULL, 0));
	zassert_equal(n_ack, 0);
}

ZTEST(net_tcp_ext_tx, test_abort)
{
	do_attach();
	owner_state(0, 300);

	zassert_ok(net_tcp_ext_abort(acc, -ECONNABORTED));

	zassert_equal(ncap, 1);
	zassert_equal(caps[0].flags & RST, RST);
	zassert_equal(caps[0].seq, base + 300);
	zassert_equal(n_closed, 0);
}

ZTEST(net_tcp_ext_tx, test_put_detaches)
{
	const struct cap *c;

	do_attach();
	owner_state(0, 400);

	net_context_put(acc);
	acc_released = true;
	k_msleep(20);

	zassert_equal(n_closed, 1);
	zassert_equal(closed_status, 0);
	c = find_cap(FIN | ACK);
	zassert_not_null(c, "no FIN");
	zassert_equal(c->seq, base + 400);
}

ZTEST(net_tcp_ext_tx, test_detaching_fin)
{
	const struct cap *c;

	do_attach();
	owner_state(0, 400);
	detach_nxt = 450U;

	peer_send(FIN | ACK, base, 0, NULL, 0, NULL, 0);
	peer_seq++;

	/* The hook ran before the stack read snd_nxt. */
	zassert_equal(n_detaching, 1);
	c = find_cap(FIN | ACK);
	zassert_not_null(c, "no FIN");
	zassert_equal(c->seq, base + 450);
}

ZTEST(net_tcp_ext_tx, test_detaching_put)
{
	const struct cap *c;

	do_attach();
	owner_state(0, 400);
	detach_nxt = 450U;

	net_context_put(acc);
	acc_released = true;
	k_msleep(20);

	zassert_equal(n_detaching, 1);
	c = find_cap(FIN | ACK);
	zassert_not_null(c, "no FIN");
	zassert_equal(c->seq, base + 450);
}

ZTEST(net_tcp_ext_tx, test_detaching_not_on_detach)
{
	do_attach();
	owner_state(10, 10);
	zassert_ok(net_tcp_ext_detach(acc, 100));
	zassert_equal(n_detaching, 0);
}

ZTEST(net_tcp_ext_tx, test_old_ack_with_data)
{
	static const uint8_t data[100];

	do_attach();
	owner_state(2000, 2000);

	/* Acknowledges less than snd_una (the owner consumed the newer ACK already). */
	peer_send(PSH | ACK, base + 1000, 0, NULL, 0, data, sizeof(data));
	zassert_equal(n_ack, 1);
	zassert_equal(last_ack.ack, base + 1000);
	zassert_equal(last_ack.len, sizeof(data));
	zassert_equal(rx_bytes, sizeof(data));
	zassert_equal(atomic_get(&ext.rcv_nxt), peer_seq);
}

ZTEST(net_tcp_ext_tx, test_seq_wrap)
{
	static const uint8_t data[100];
	const struct cap *c;

	do_attach();
	/* snd_nxt wrapped past 2^32, snd_una did not. */
	(void)atomic_set(&ext.snd_una, 0xFFFFFFF0U);
	(void)atomic_set(&ext.snd_nxt, 0x20U);

	peer_send(ACK, 0x10U, 0, NULL, 0, NULL, 0);
	zassert_equal(n_ack, 1);
	peer_send(ACK, 0x20U, 0, NULL, 0, NULL, 0);
	zassert_equal(n_ack, 2);
	peer_send(ACK, 0xFFFFFFF8U, 0, NULL, 0, NULL, 0);
	zassert_equal(n_ack, 3);

	/* Beyond snd_nxt is not acceptable, even though it is numerically larger than una. */
	peer_send(ACK, 0x21U, 0, NULL, 0, NULL, 0);
	zassert_equal(n_ack, 3);

	ncap = 0;
	peer_send(PSH | ACK, 0x20U, 0, NULL, 0, data, sizeof(data));
	k_msleep(CONFIG_NET_TCP_ACK_DELAY + 100);
	c = find_cap(ACK);
	zassert_not_null(c, "no ACK");
	zassert_equal(c->seq, 0x20U);
}

static void sack_case(const uint8_t *opts, size_t opts_len, int expect_nsack)
{
	int before_ack = n_ack;

	last_ack.nsack = 0xFF;
	peer_send(ACK, base, 0, opts, opts_len, NULL, 0);

	/* A segment with bad options may be dropped, but the blocks are never invented. */
	TC_PRINT("sack case len %zu: n_ack %d -> %d n_closed %d\n", opts_len, before_ack, n_ack,
		 n_closed);
	if (n_ack > before_ack) {
		zassert_equal(last_ack.nsack, expect_nsack);
		zassert_true(last_ack.nsack <= NET_TCP_EXT_MAX_SACK);
	}
}

ZTEST(net_tcp_ext_tx, test_sack_malformed)
{
	/* Length 7: not 2 + 8n. */
	static const uint8_t odd[] = { 5, 7, 0, 0, 0, 0, 0, 0 };
	/* Length 6: a truncated block. */
	static const uint8_t trunc[] = { 5, 6, 0, 0, 0, 0, 0, 0 };
	/* Block of 2 + 8 + 4 bytes: one block, the tail ignored. */
	static const uint8_t tail[] = { 5, 14, 0, 0, 0, 1, 0, 0, 0, 2, 0, 0, 0, 3, 0, 0 };
	/* Claims more bytes than the options hold. */
	static const uint8_t over[] = { 5, 42, 0, 0, 0, 1, 0, 0, 0, 2, 0, 0, 0, 3, 0, 0, 0, 4,
					0, 0, 0, 5, 0, 0, 0, 6, 0, 0, 0, 7, 0, 0, 0, 8, 0, 0, 0, 9,
					0, 0, 0, 10 };
	/* Two SACK options with 2 blocks each, 4 blocks in total, the most that fits. */
	uint8_t four[40] = { 5, 18, };
	uint8_t i;

	do_attach();
	owner_state(0, 3000);

	sack_case(odd, sizeof(odd), 0);
	sack_case(trunc, sizeof(trunc), 0);
	sack_case(tail, sizeof(tail), 1);

	four[18] = 5;
	four[19] = 18;
	for (i = 0; i < 4; i++) {
		four[2 + 8 * i + 3 + (i >= 2 ? 2 : 0)] = i + 1;
	}
	for (i = 36; i < 40; i++) {
		four[i] = 1; /* NOP */
	}
	sack_case(four, sizeof(four), 4);

	/* The connection still works. */
	n_ack = 0;
	peer_send(ACK, base, 0, NULL, 0, NULL, 0);
	zassert_equal(n_ack, 1);
	zassert_equal(last_ack.nsack, 0);
	zassert_equal(n_closed, 0);

	/* An option claiming more bytes than the header holds is rejected by the stack: it
	 * either drops the segment or closes the connection, but never forwards blocks.
	 */
	sack_case(over, 40, 0);
	zassert_true(n_closed <= 1);
}

/* Options with a length below 2 are rejected by the stack (it closes the connection). */
ZTEST(net_tcp_ext_tx, test_sack_len0)
{
	static const uint8_t zero[] = { 5, 0, 0, 0 };

	do_attach();
	owner_state(0, 3000);
	sack_case(zero, sizeof(zero), 0);
	zassert_true(n_closed <= 1);
}

ZTEST(net_tcp_ext_tx, test_sack_len1)
{
	static const uint8_t one[] = { 5, 1, 0, 0 };

	do_attach();
	owner_state(0, 3000);
	sack_case(one, sizeof(one), 0);
	zassert_true(n_closed <= 1);
}

ZTEST(net_tcp_ext_tx, test_queue_eagain_blocks)
{
	struct k_poll_event ev;
	struct k_sem *sem = net_tcp_tx_sem_get(acc);
	int64_t t0;

	do_attach();

	/* Writable after attach. */
	zassert_equal(k_sem_count_get(sem), 1);

	queue_err = -EAGAIN;
	zassert_equal(net_tcp_queue(acc, "hello", 5, NULL), -EAGAIN);

	/* No POLLOUT: the socket layer waits on the semaphore instead of spinning. */
	zassert_equal(k_sem_count_get(sem), 0);
	k_poll_event_init(&ev, K_POLL_TYPE_SEM_AVAILABLE, K_POLL_MODE_NOTIFY_ONLY, sem);
	zassert_equal(k_poll(&ev, 1, K_MSEC(50)), -EAGAIN);

	/* The owner frees space later and wakes the waiter. */
	ready_ctx = acc;
	k_work_schedule(&ready_work, K_MSEC(60));
	k_poll_event_init(&ev, K_POLL_TYPE_SEM_AVAILABLE, K_POLL_MODE_NOTIFY_ONLY, sem);
	t0 = k_uptime_get();
	zassert_ok(k_poll(&ev, 1, K_MSEC(1000)));
	zassert_true(k_uptime_get() - t0 >= 40, "woke early");

	queue_err = 0;
	zassert_equal(net_tcp_queue(acc, "hello", 5, NULL), 5);
	zassert_equal(k_sem_count_get(sem), 1);
}
