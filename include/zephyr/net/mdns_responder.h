/*
 * Copyright (c) 2023 Nordic Semiconductor ASA.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/** @file
 * @brief mDNS responder API
 *
 * This file contains the mDNS responder API. These APIs are used by the
 * to register mDNS records.
 */

#ifndef ZEPHYR_INCLUDE_NET_MDNS_RESPONDER_H_
#define ZEPHYR_INCLUDE_NET_MDNS_RESPONDER_H_

#include <stddef.h>
#include <errno.h>
#include <zephyr/net/dns_sd.h>
#include <zephyr/net/net_if.h>
#include <zephyr/sys/util.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Register continuous memory of @ref dns_sd_rec records.
 *
 * mDNS responder will start with iteration over mDNS records registered using
 * @ref DNS_SD_REGISTER_SERVICE (if any) and then go over external records.
 *
 * @param records A pointer to an array of mDNS records. It is stored internally
 *                without copying the content so it must be kept valid. It can
 *                be set to NULL, e.g. before freeing the memory block.
 * @param count The number of elements
 * @return 0 for OK; -EINVAL for invalid parameters.
 */
int mdns_responder_set_ext_records(const struct dns_sd_rec *records, size_t count);

#if defined(CONFIG_MDNS_RESPONDER_DNS_SD) || defined(__DOXYGEN__)
/**
 * @brief Tell the network that a DNS-SD service is gone (goodbye).
 *
 * Sends the PTR, SRV and TXT records of @p rec with a TTL of zero (RFC 6762 Section 10.1) once
 * on the socket of every interface and address family the responder listens on, so that
 * caches drop the service now and not when the PTR record expires. No address records are
 * sent: the host stays.
 *
 * The call sends from the caller's thread and does not use @p rec afterwards. Nothing is
 * checked against the registered records or the bound ports, so @p rec may be a copy made
 * before the service was closed, its port pointer pointing to the port the service had.
 * The responder stops answering for a record with port 0, so close the service first and
 * say goodbye after.
 *
 * @param rec The service as it was announced. The port it points to must not be 0.
 *
 * @retval 0 The goodbye went out on at least one socket.
 * @retval -EINVAL @p rec is NULL or invalid, or its port is 0.
 * @retval -ENETDOWN No listener socket could send it.
 * @retval -ENOTSUP CONFIG_MDNS_RESPONDER_DNS_SD is not enabled.
 */
int mdns_responder_service_goodbye(const struct dns_sd_rec *rec);

/**
 * @brief Announce a DNS-SD service that opened.
 *
 * Sends the records of @p rec unsolicited (RFC 6762 Section 8.3): the PTR record with the SRV,
 * TXT and address records in the Answer section, as a query for the service would get them,
 * once on the socket of every interface and address family the responder listens on. The
 * same packets follow once more after one second, from the system work queue.
 *
 * @p rec must stay valid until the repeat went out, so it must be a registered record. Only
 * one repeat is kept: announcing a second service before the first one repeated takes the
 * place of the first, which then gets no repeat. The port of @p rec must be open already,
 * a record whose port is not bound is not advertised.
 *
 * An announcement that cannot go out now (-ENETDOWN: no listener or address yet, or the port
 * is not bound yet) is not retried, but the responder announces every open record again
 * whenever it announces its addresses.
 *
 * @param rec A registered record, with a port other than 0.
 *
 * @retval 0 The announcement went out on at least one socket.
 * @retval -EINVAL @p rec is NULL or invalid, or its port is 0.
 * @retval -ENETDOWN No listener socket could send it.
 * @retval -ENOTSUP CONFIG_MDNS_RESPONDER_DNS_SD is not enabled.
 */
int mdns_responder_service_announce(const struct dns_sd_rec *rec);
#else
static inline int mdns_responder_service_goodbye(const struct dns_sd_rec *rec)
{
	ARG_UNUSED(rec);

	return -ENOTSUP;
}

static inline int mdns_responder_service_announce(const struct dns_sd_rec *rec)
{
	ARG_UNUSED(rec);

	return -ENOTSUP;
}
#endif /* CONFIG_MDNS_RESPONDER_DNS_SD || __DOXYGEN__ */

#if defined(CONFIG_MDNS_RESPONDER_RUNTIME_IFACE_CONTROL) || defined(__DOXYGEN__)
/**
 * @brief Enable the mDNS responder on a specific network interface at runtime.
 *
 * The runtime setting overrides the build-time interface policy
 * (@kconfig{CONFIG_MDNS_RESPONDER_IFACE_POLICY_ALL} and friends) for the given
 * interface. The responder listener sockets and multicast group memberships
 * are reconfigured so that queries arriving on the interface are answered.
 *
 * @kconfig_dep{CONFIG_MDNS_RESPONDER_RUNTIME_IFACE_CONTROL}
 *
 * @param iface Network interface to enable the responder on.
 *
 * @return 0 for OK; -EINVAL if @p iface is NULL; -ERANGE if the interface
 *         index is out of range; -ENOTSUP if runtime control is not enabled.
 */
int mdns_responder_enable_iface(struct net_if *iface);

/**
 * @brief Disable the mDNS responder on a specific network interface at runtime.
 *
 * The runtime setting overrides the build-time interface policy for the given
 * interface. The listener socket bound to the interface is closed and its mDNS
 * multicast group memberships are left, so no further queries are answered on
 * that interface.
 *
 * @kconfig_dep{CONFIG_MDNS_RESPONDER_RUNTIME_IFACE_CONTROL}
 *
 * @param iface Network interface to disable the responder on.
 *
 * @return 0 for OK; -EINVAL if @p iface is NULL; -ERANGE if the interface
 *         index is out of range; -ENOTSUP if runtime control is not enabled.
 */
int mdns_responder_disable_iface(struct net_if *iface);

#else /* CONFIG_MDNS_RESPONDER_RUNTIME_IFACE_CONTROL */

static inline int mdns_responder_enable_iface(struct net_if *iface)
{
	ARG_UNUSED(iface);

	return -ENOTSUP;
}

static inline int mdns_responder_disable_iface(struct net_if *iface)
{
	ARG_UNUSED(iface);

	return -ENOTSUP;
}

#endif /* CONFIG_MDNS_RESPONDER_RUNTIME_IFACE_CONTROL || __DOXYGEN__ */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_NET_MDNS_RESPONDER_H_ */
