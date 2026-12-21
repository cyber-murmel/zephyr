/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief External transmitter hook for established TCP connections.
 *
 * With CONFIG_NET_TCP_EXT_TX the owner of an established connection can take over the
 * transmit side: it builds and sends the data segments itself, while the TCP stack keeps
 * the receive side, the handshake state and the close. The stack no longer queues or
 * retransmits data, it forwards every acknowledgment to the owner, and the segments it
 * sends itself (pure ACKs, keepalive probes, window probes, RST) carry the owner's send
 * sequence number.
 *
 * Locking: the stack calls ops->ack and ops->queue with the connection lock held, so the
 * order is connection lock, then any lock of the owner. The owner must not take its own
 * lock around a call to net_tcp_ext_attach(), net_tcp_ext_detach() or net_tcp_ext_abort(),
 * and must not call them from ops->ack, ops->queue or ops->detaching.
 *
 * ops->closed may run under the lock of the net_context (when it is called from
 * net_context_put()) and must not call socket or net_context APIs.
 */

#ifndef ZEPHYR_INCLUDE_NET_TCP_EXT_TX_H_
#define ZEPHYR_INCLUDE_NET_TCP_EXT_TX_H_

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#include <zephyr/sys/atomic.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_context.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Maximum number of SACK blocks forwarded with one acknowledgment. */
#define NET_TCP_EXT_MAX_SACK 4

/** One accepted acknowledgment, header fields in host byte order. */
struct net_tcp_ext_ack {
	/** Segment sequence number. */
	uint32_t seq;
	/** Acknowledgment number. */
	uint32_t ack;
	/** Window of the peer in bytes: the window field shifted by the negotiated window scale. */
	uint32_t win;
	/** Payload length of the segment. */
	uint16_t len;
	/** TCP flags of the segment as received (FIN, SYN, RST, ACK, ...). */
	uint8_t flags;
	/** Number of valid entries in @a sack. */
	uint8_t nsack;
	/** SACK blocks, [0] left edge, [1] right edge (exclusive). */
	uint32_t sack[NET_TCP_EXT_MAX_SACK][2];
};

struct net_tcp_ext_ops {
	/**
	 * Acknowledgment received. Called with the connection lock held, for every segment
	 * that passes the sequence and acknowledgment checks, including data segments.
	 */
	void (*ack)(void *user, const struct net_tcp_ext_ack *a);

	/**
	 * The stack is about to detach the owner because of a peer FIN or close(). Called with
	 * the connection lock held, before the stack reads snd_nxt to place its own FIN or RST.
	 * It must not block. After it returns the owner must not advance snd_nxt or send new
	 * data (serialize this against its sender with an owner lock taken after the connection
	 * lock). Optional. For a peer FIN the FIN flag arrives in ops->ack first and this hook
	 * follows right after. Not called for net_tcp_ext_detach(), net_tcp_ext_abort() or when
	 * the connection is closed by an error.
	 */
	void (*detaching)(void *user);

	/**
	 * The socket layer wants to send @a len bytes (or the iovecs of @a msg). Called with
	 * the connection lock held, in place of the stack's own send queue.
	 *
	 * @return Number of bytes taken, or a negative errno. On -EAGAIN (full) a blocking send
	 *         waits until the owner calls net_tcp_ext_tx_ready(), and POLLOUT is not
	 *         signalled until then.
	 */
	int (*queue)(void *user, const void *data, size_t len, const struct net_msghdr *msg);

	/**
	 * The stack detached the owner because the connection closed (status < 0: reset or
	 * error), the peer sent a FIN (0), or the context is being closed (0). Called without
	 * the connection lock, after the detach, from the stack's own contexts. Not called
	 * after net_tcp_ext_detach() or net_tcp_ext_abort(). May run under the lock of the
	 * net_context: it must not call socket or net_context APIs.
	 */
	void (*closed)(void *user, int status);
};

/**
 * State shared between the stack and the owner. The structure must stay valid until the
 * owner is detached.
 */
struct net_tcp_ext {
	const struct net_tcp_ext_ops *ops;
	void *user;
	/** Oldest unacknowledged sequence number. Written by the owner. */
	atomic_t snd_una;
	/**
	 * Next sequence number to send. Written by the owner, and published before the
	 * frames leave for the MAC, so that an acknowledgment cannot arrive for a number
	 * above it.
	 */
	atomic_t snd_nxt;
	/** Next expected receive sequence number. Written by the stack. */
	atomic_t rcv_nxt;
	/** Receive window the stack advertises. Written by the stack. */
	atomic_t rcv_wnd;
};

/** What the owner needs to know to build segments. */
struct net_tcp_ext_info {
	struct net_if *iface;
	struct net_sockaddr_storage local;
	struct net_sockaddr_storage remote;
	/** Our initial sequence number. */
	uint32_t iss;
	/** Maximum payload per segment (peer MSS capped by the interface). */
	uint16_t mss;
	/** Window last advertised by the peer in bytes (scaled). */
	uint32_t peer_win;
	/** Shift of the window field of the peer's segments (0 without window scale), for an owner
	 * that parses segments itself: net_tcp_ext_ack::win is already scaled.
	 */
	uint8_t peer_wscale;
	/** The peer sends SACK blocks (SACK permitted was negotiated). */
	bool sack_perm;
};

/**
 * @brief Attach an external transmitter to an established connection.
 *
 * Sets snd_una and snd_nxt to the connection's send sequence number and publishes
 * rcv_nxt and rcv_wnd. Cancels the retransmission and persist timers.
 *
 * @retval 0 Attached, @a info filled.
 * @retval -EINVAL Bad argument or missing ops.
 * @retval -ENOENT The context has no TCP connection.
 * @retval -ENOTCONN The connection is not established.
 * @retval -EALREADY An owner is attached already.
 * @retval -EBUSY Data is queued or unacknowledged in the stack's send queue.
 */
int net_tcp_ext_attach(struct net_context *context, struct net_tcp_ext *ext,
		       struct net_tcp_ext_info *info);

/**
 * @brief Hand the transmit side back to the stack.
 *
 * The connection continues at snd_nxt with an empty send queue and @a peer_win as the
 * peer window. @a closed is not called.
 *
 * @retval 0 Detached.
 * @retval -ENOENT No connection or nothing attached.
 * @retval -EBUSY snd_una differs from snd_nxt: data is still unacknowledged.
 */
int net_tcp_ext_detach(struct net_context *context, uint32_t peer_win);

/**
 * @brief Tell the socket layer that the owner has room again after ops->queue returned -EAGAIN.
 *
 * Wakes a blocked send and makes POLLOUT ready. Takes the connection lock, so call it
 * without holding the owner's own lock (the connection lock comes first), or from ops->ack.
 * Do not call it from ops->detaching.
 */
void net_tcp_ext_tx_ready(struct net_context *context);

/**
 * @brief Abort the connection: send a RST at snd_nxt and close it.
 *
 * @a closed is not called.
 *
 * @retval 0 Aborted.
 * @retval -ENOENT No connection or nothing attached.
 */
int net_tcp_ext_abort(struct net_context *context, int status);

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_NET_TCP_EXT_TX_H_ */
