/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

/**
 * @file nat.h
 * @brief IPv4 NAT rule plan and lifecycle interface.
 */

#ifndef ESP_PPP_NAT_H
#define ESP_PPP_NAT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct net_if;

/** @brief NAT forwarded protocol rules.
 *
 * Rules install in ascending order; teardown walks the same enumeration
 * backwards.
 */
enum nat_rule
{
	NAT_RULE_TCP,	/**< TCP forwarding rule. */
	NAT_RULE_UDP,	/**< UDP forwarding rule. */
	NAT_RULE_ICMP,	/**< ICMP forwarding rule. */
	NAT_RULE_COUNT, /**< Number of NAT rules. */
};

/**
 * @brief Get the number of NAT rules.
 *
 * @return Number of entries in @ref nat_rule.
 */
size_t nat_rule_count(void);

/**
 * @brief Get the rule at an index.
 *
 * @param index Zero-based rule index.
 * @return Rule at @p index, or NAT_RULE_COUNT when out of range.
 */
enum nat_rule nat_rule_at(size_t index);

/**
 * @brief Get the rule index to remove at a teardown step.
 *
 * @param step Teardown step, from zero.
 * @return Rule index in reverse installation order, or 0 when out of range.
 */
size_t nat_teardown_index(size_t step);

/**
 * @brief Get the peer route prefix length.
 *
 * @return Host prefix length (32), so only the configured peer is routed.
 */
uint8_t nat_peer_prefix_len(void);

/**
 * @brief Subscribe the NAT module to PPP and interface events.
 *
 * Idempotent; call after ppp_server_init(). Returns 0 even when
 * CONFIG_NET_IPV4_NAT is disabled, where start and stop report -ENOTSUP.
 *
 * @return 0 on success.
 */
int nat_init(void);

/**
 * @brief Install the peer route and protocol rules for a PPP/Wi-Fi pair.
 *
 * @param ppp_iface PPP interface to match on input.
 * @param wifi_iface Wi-Fi interface to forward onto.
 * @return 0 on success, or a negative error code. Idempotent for the same
 * pair.
 */
int nat_start(struct net_if *ppp_iface, struct net_if *wifi_iface);

/**
 * @brief Remove the rules and stop re-installing them.
 *
 * Idempotent.
 *
 * @return 0 on success.
 */
int nat_stop(void);

/**
 * @brief Check whether NAT rules are installed.
 *
 * @return True when NAT is active, false otherwise.
 */
bool nat_is_active(void);

#ifdef CONFIG_ZTEST
/**
 * @brief Override the NAT initialized flag for testing.
 *
 * @param initialized Initialization state to set.
 */
void nat_test_set_initialized(bool initialized);
#endif

#endif /* ESP_PPP_NAT_H */
