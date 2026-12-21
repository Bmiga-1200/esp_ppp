/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

/*
 * NAT integration suite (VS-IT-05).
 *
 * Runs the real NAT module over dummy Ethernet interfaces with wrapped route
 * and rule calls. Protects callback registration idempotency, errno
 * propagation with cleanup after partial install failures, IF_UP/IF_DOWN
 * lifecycle handling, wanted-state retry, and no duplicate or leaked rules.
 */

#include <errno.h>

#include <zephyr/kernel.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/ipv4_nat.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/ppp.h>
#include <zephyr/ztest.h>

#include "nat.h"

static uint8_t dummy_mac_a[] = { 0x00, 0x11, 0x22, 0x33, 0x44, 0x55 };
static uint8_t dummy_mac_b[] = { 0x00, 0x11, 0x22, 0x33, 0x44, 0x66 };

static struct net_if *ppp_iface;
static struct net_if *wifi_iface;

static int callback_add_calls;
static int route_add_calls;
static int route_add_error;
static int rule_add_calls;
static int rule_add_error;
static int rule_add_fail_on;

K_SEM_DEFINE(event_done, 0, 1);

static void dummy_iface_a_init(struct net_if *iface)
{
	net_if_set_link_addr(iface, dummy_mac_a, sizeof(struct net_eth_addr),
			     NET_LINK_ETHERNET);
	ethernet_init(iface);
}

static void dummy_iface_b_init(struct net_if *iface)
{
	net_if_set_link_addr(iface, dummy_mac_b, sizeof(struct net_eth_addr),
			     NET_LINK_ETHERNET);
	ethernet_init(iface);
}

static int dummy_send(const struct device *dev, struct net_pkt *pkt)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(pkt);

	return 0;
}

static DEVICE_API(ethernet, dummy_iface_a_api) = {
	.iface_api.init = dummy_iface_a_init,
	.send = dummy_send,
};

static DEVICE_API(ethernet, dummy_iface_b_api) = {
	.iface_api.init = dummy_iface_b_init,
	.send = dummy_send,
};

ETH_NET_DEVICE_INIT(dummy_iface_a, "dummy_a", NULL, NULL, NULL, NULL,
		    CONFIG_ETH_INIT_PRIORITY, &dummy_iface_a_api, NET_ETH_MTU);
ETH_NET_DEVICE_INIT(dummy_iface_b, "dummy_b", NULL, NULL, NULL, NULL,
		    CONFIG_ETH_INIT_PRIORITY, &dummy_iface_b_api, NET_ETH_MTU);

void __real_net_mgmt_add_event_callback(struct net_mgmt_event_callback *cb);

void __wrap_net_mgmt_add_event_callback(struct net_mgmt_event_callback *cb)
{
	callback_add_calls++;
	__real_net_mgmt_add_event_callback(cb);
}

struct net_if *__real_net_if_get_wifi_sta(void);

struct net_if *__wrap_net_if_get_wifi_sta(void)
{
	return wifi_iface != NULL ? wifi_iface :
	       __real_net_if_get_wifi_sta();
}

bool __wrap_net_if_is_wifi(struct net_if *iface)
{
	return iface == wifi_iface;
}

struct net_if *__real_net_if_get_first_by_type(const struct net_l2 *l2);

struct net_if *__wrap_net_if_get_first_by_type(const struct net_l2 *l2)
{
	if (l2 == &NET_L2_GET_NAME(PPP)) {
		return ppp_iface;
	}

	return __real_net_if_get_first_by_type(l2);
}

int __real_net_if_ipv4_route_add(struct net_if *iface,
				 const struct net_in_addr *addr,
				 uint8_t mask_len,
				 const struct net_in_addr *nexthop,
				 uint32_t lifetime);

int __wrap_net_if_ipv4_route_add(struct net_if *iface,
				 const struct net_in_addr *addr,
				 uint8_t mask_len,
				 const struct net_in_addr *nexthop,
				 uint32_t lifetime)
{
	route_add_calls++;
	if (route_add_error != 0) {
		return route_add_error;
	}

	return __real_net_if_ipv4_route_add(iface, addr, mask_len, nexthop,
					    lifetime);
}

int __real_net_ipv4_table_rule_add(struct net_iptable_rule_params *param);

int __wrap_net_ipv4_table_rule_add(struct net_iptable_rule_params *param)
{
	rule_add_calls++;
	if (rule_add_error != 0 && rule_add_calls == rule_add_fail_on) {
		return rule_add_error;
	}

	return __real_net_ipv4_table_rule_add(param);
}

static void sync_event_handler(struct net_mgmt_event_callback *cb,
			       uint64_t event, struct net_if *iface)
{
	ARG_UNUSED(cb);
	ARG_UNUSED(event);
	ARG_UNUSED(iface);

	k_sem_give(&event_done);
}

static struct net_mgmt_event_callback sync_ppp_cb;
static struct net_mgmt_event_callback sync_if_cb;

static void notify_and_wait(uint64_t event, struct net_if *iface)
{
	k_sem_reset(&event_done);
	net_mgmt_event_notify(event, iface);
	zassert_ok(k_sem_take(&event_done, K_SECONDS(2)));
}

static void *nat_setup(void)
{
	ppp_iface = NET_IF_GET(dummy_iface_a, 0);
	wifi_iface = NET_IF_GET(dummy_iface_b, 0);
	zassert_not_null(ppp_iface);
	zassert_not_null(wifi_iface);

	/* Register sync callbacks before nat_init so NAT callbacks run first. */
	net_mgmt_init_event_callback(&sync_ppp_cb, sync_event_handler,
				     NET_EVENT_PPP_PHASE_RUNNING);
	__real_net_mgmt_add_event_callback(&sync_ppp_cb);
	net_mgmt_init_event_callback(&sync_if_cb, sync_event_handler,
				     NET_EVENT_IF_UP |
				     NET_EVENT_IF_DOWN);
	__real_net_mgmt_add_event_callback(&sync_if_cb);

	zassert_ok(nat_init());
	return NULL;
}

static void nat_before(void *fixture)
{
	ARG_UNUSED(fixture);

	zassert_ok(nat_stop());
	route_add_calls = 0;
	route_add_error = 0;
	rule_add_calls = 0;
	rule_add_error = 0;
	rule_add_fail_on = 0;
}

ZTEST(nat_integration, test_repeated_init_registers_callback_once)
{
	zassert_ok(nat_init());
	zassert_ok(nat_init());
	zassert_equal(callback_add_calls, 2);

	zassert_ok(nat_start(ppp_iface, wifi_iface));
	zassert_true(nat_is_active());

	/* A repeated init must not reset live rule or interface state. */
	zassert_ok(nat_init());
	zassert_true(nat_is_active());
	zassert_equal(callback_add_calls, 2);

	zassert_ok(nat_stop());
	zassert_false(nat_is_active());
}

ZTEST(nat_integration, test_route_add_failure_propagates_and_allows_retry)
{
	route_add_error = -ENOMEM;

	zassert_equal(nat_start(ppp_iface, wifi_iface), -ENOMEM);
	zassert_false(nat_is_active());
	zassert_equal(rule_add_calls, 0);

	route_add_error = 0;
	zassert_ok(nat_start(ppp_iface, wifi_iface));
	zassert_true(nat_is_active());
	zassert_equal(route_add_calls, 2);
	zassert_equal(rule_add_calls, 3);
	zassert_ok(nat_stop());
}

ZTEST(nat_integration, test_rule_install_failure_cleans_rules_and_propagates_error)
{
	int fail_on;

	for (fail_on = 1; fail_on <= 3; fail_on++) {
		zassert_ok(nat_stop());
		route_add_calls = 0;
		rule_add_calls = 0;
		route_add_error = 0;
		rule_add_error = -ENOMEM;
		rule_add_fail_on = fail_on;

		zassert_equal(nat_start(ppp_iface, wifi_iface), -ENOMEM,
			      "fail_on %d", fail_on);
		zassert_false(nat_is_active());
		zassert_equal(rule_add_calls, fail_on);

		rule_add_error = 0;
		rule_add_fail_on = 0;
		route_add_calls = 0;
		rule_add_calls = 0;

		zassert_ok(nat_start(ppp_iface, wifi_iface));
		zassert_true(nat_is_active());
		zassert_equal(route_add_calls, 1);
		zassert_equal(rule_add_calls, 3);
	}

	zassert_ok(nat_stop());
}

ZTEST(nat_integration, test_phase_running_after_partial_failure_reinstalls)
{
	rule_add_error = -ENOMEM;
	rule_add_fail_on = 2;
	k_sem_reset(&event_done);

	net_mgmt_event_notify(NET_EVENT_PPP_PHASE_RUNNING, ppp_iface);
	zassert_ok(k_sem_take(&event_done, K_SECONDS(2)));
	zassert_false(nat_is_active());
	zassert_equal(rule_add_calls, 2);

	rule_add_error = 0;
	rule_add_fail_on = 0;
	route_add_calls = 0;
	rule_add_calls = 0;
	k_sem_reset(&event_done);

	net_mgmt_event_notify(NET_EVENT_PPP_PHASE_RUNNING, ppp_iface);
	zassert_ok(k_sem_take(&event_done, K_SECONDS(2)));
	zassert_true(nat_is_active());
	zassert_equal(route_add_calls, 1);
	zassert_equal(rule_add_calls, 3);
	zassert_ok(nat_stop());
}

ZTEST(nat_integration, test_if_up_down_reinstall_remove_and_retry)
{
	/* A null-interface start still marks NAT wanted so IF_UP can retry. */
	zassert_equal(nat_start(NULL, wifi_iface), -ENODEV);
	zassert_false(nat_is_active());
	zassert_equal(route_add_calls, 0);

	notify_and_wait(NET_EVENT_IF_UP, ppp_iface);
	zassert_false(nat_is_active());
	zassert_equal(route_add_calls, 0);

	notify_and_wait(NET_EVENT_IF_UP, wifi_iface);
	zassert_true(nat_is_active());
	zassert_equal(route_add_calls, 1);
	zassert_equal(rule_add_calls, 3);

	notify_and_wait(NET_EVENT_IF_DOWN, ppp_iface);
	zassert_true(nat_is_active());

	notify_and_wait(NET_EVENT_IF_DOWN, wifi_iface);
	zassert_false(nat_is_active());

	/* A failed IF_UP reinstall cleans up and leaves NAT inactive. */
	route_add_calls = 0;
	rule_add_calls = 0;
	rule_add_error = -ENOMEM;
	rule_add_fail_on = 2;
	notify_and_wait(NET_EVENT_IF_UP, wifi_iface);
	zassert_false(nat_is_active());
	zassert_equal(route_add_calls, 1);
	zassert_equal(rule_add_calls, 2);

	rule_add_error = 0;
	rule_add_fail_on = 0;
	route_add_calls = 0;
	rule_add_calls = 0;
	notify_and_wait(NET_EVENT_IF_UP, wifi_iface);
	zassert_true(nat_is_active());
	zassert_equal(route_add_calls, 1);
	zassert_equal(rule_add_calls, 3);

	/* After stop, IF_UP does not install NAT. */
	zassert_ok(nat_stop());
	route_add_calls = 0;
	rule_add_calls = 0;
	notify_and_wait(NET_EVENT_IF_UP, wifi_iface);
	zassert_false(nat_is_active());
	zassert_equal(route_add_calls, 0);
}

ZTEST(nat_integration, test_start_stop)
{
	zassert_false(nat_is_active());

	zassert_equal(nat_start(NULL, wifi_iface), -ENODEV);
	zassert_ok(nat_start(ppp_iface, wifi_iface));
	zassert_true(nat_is_active());

	/* Re-running for the same interfaces must not duplicate or fail. */
	zassert_ok(nat_start(ppp_iface, wifi_iface));
	zassert_true(nat_is_active());

	zassert_ok(nat_stop());
	zassert_false(nat_is_active());
	zassert_ok(nat_stop());

	/* Rules must be back in the 3-entry pool, otherwise this start fails. */
	zassert_ok(nat_start(ppp_iface, wifi_iface));
	zassert_true(nat_is_active());
	zassert_ok(nat_stop());
}

ZTEST(nat_integration, test_calls_before_init_are_safe)
{
	nat_test_set_initialized(false);

	zassert_ok(nat_stop());
	zassert_false(nat_is_active());
	zassert_equal(nat_start(ppp_iface, wifi_iface), -ENODEV);
	zassert_false(nat_is_active());

	nat_test_set_initialized(true);
	zassert_ok(nat_stop());
	zassert_false(nat_is_active());
}

ZTEST_SUITE(nat_integration, NULL, nat_setup, nat_before, NULL, NULL);
