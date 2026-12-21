/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

/*
 * PPP server integration suite (VS-IT-06).
 *
 * Runs the real PPP server against the native_sim PPP L2 interface with
 * wrapped interface and address calls. Protects initialization idempotency and
 * error branches, server address configuration, start/stop state transitions,
 * -EALREADY tolerance and no-op stop semantics.
 */

#include <errno.h>
#include <stdbool.h>

#include <zephyr/net/net_if.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/ppp.h>
#include <zephyr/ztest.h>

#include "ppp_server.h"

static struct net_if *ppp_iface;
static bool fail_get_iface;
static bool fail_addr_add;
static bool fail_netmask;
static bool fail_down;
static bool down_ealready;
static bool fail_up;
static bool up_ealready;

extern struct net_if *__real_net_if_get_first_by_type(const struct net_l2 *l2);
extern struct net_if_addr *__real_net_if_ipv4_addr_add(
	struct net_if *iface, const struct net_in_addr *addr,
	enum net_addr_type addr_type, uint32_t vlifetime);
extern bool __real_net_if_ipv4_set_netmask_by_addr(
	struct net_if *iface, const struct net_in_addr *addr,
	const struct net_in_addr *netmask);
extern int __real_net_if_up(struct net_if *iface);
extern int __real_net_if_down(struct net_if *iface);

struct net_if *__wrap_net_if_get_first_by_type(const struct net_l2 *l2)
{
	if (fail_get_iface) {
		return NULL;
	}

	return __real_net_if_get_first_by_type(l2);
}

struct net_if_addr *__wrap_net_if_ipv4_addr_add(
	struct net_if *iface, const struct net_in_addr *addr,
	enum net_addr_type addr_type, uint32_t vlifetime)
{
	if (fail_addr_add) {
		return NULL;
	}

	return __real_net_if_ipv4_addr_add(iface, addr, addr_type, vlifetime);
}

bool __wrap_net_if_ipv4_set_netmask_by_addr(
	struct net_if *iface, const struct net_in_addr *addr,
	const struct net_in_addr *netmask)
{
	if (fail_netmask) {
		return false;
	}

	return __real_net_if_ipv4_set_netmask_by_addr(iface, addr, netmask);
}

int __wrap_net_if_up(struct net_if *iface)
{
	if (fail_up) {
		return -EIO;
	}
	if (up_ealready) {
		return -EALREADY;
	}

	return __real_net_if_up(iface);
}

int __wrap_net_if_down(struct net_if *iface)
{
	if (fail_down) {
		return -EIO;
	}
	if (down_ealready) {
		return -EALREADY;
	}

	return __real_net_if_down(iface);
}

static void reset_fakes(void)
{
	fail_get_iface = false;
	fail_addr_add = false;
	fail_netmask = false;
	fail_down = false;
	down_ealready = false;
	fail_up = false;
	up_ealready = false;
}

static void before(void *fixture)
{
	int ret;

	ARG_UNUSED(fixture);

	ppp_server_test_reset();
	reset_fakes();

	ppp_iface = net_if_get_first_by_type(&NET_L2_GET_NAME(PPP));
	zassert_not_null(ppp_iface);

	ret = net_if_down(ppp_iface);
	zassert_true(ret == 0 || ret == -EALREADY,
		     "failed to reset PPP interface: %d", ret);
}

ZTEST(ppp_server, test_init_then_start_and_stop)
{
	struct net_in_addr server_addr;
	struct net_if *iface;

	zassert_true(IS_ENABLED(CONFIG_NET_L2_PPP_OPTION_SERVE_IP));
	zassert_false(IS_ENABLED(CONFIG_NET_L2_PPP_PAP));
	zassert_str_equal(CONFIG_ESP_PPP_SERVER_ADDR, "192.168.11.1");
	zassert_str_equal(CONFIG_ESP_PPP_PEER_ADDR, "192.168.11.2");
	zassert_ok(net_addr_pton(NET_AF_INET, CONFIG_ESP_PPP_SERVER_ADDR, &server_addr));

	iface = ppp_iface;
	zassert_not_null(iface);

	/* Boot configures the server address and events but leaves PPP down:
	 * the ATD command is the only thing that may bring it up.
	 */
	zassert_ok(ppp_server_init());
	zassert_false(net_if_is_up(iface));
	zassert_not_null(net_if_ipv4_addr_lookup_by_iface(iface, &server_addr));

	zassert_ok(ppp_server_start());
	zassert_true(net_if_is_up(iface));

	zassert_ok(ppp_server_stop());
	zassert_false(net_if_is_up(iface));

	/* A second stop is a no-op, not an error. */
	zassert_ok(ppp_server_stop());
}

ZTEST(ppp_server, test_stop_before_init_returns_enodev)
{
	zassert_equal(ppp_server_stop(), -ENODEV);
}

ZTEST(ppp_server, test_init_failure_branches)
{
	fail_get_iface = true;
	zassert_equal(ppp_server_init(), -ENODEV);
	fail_get_iface = false;

	fail_addr_add = true;
	zassert_equal(ppp_server_init(), -EADDRINUSE);
	fail_addr_add = false;

	zassert_ok(ppp_server_init());
	zassert_ok(ppp_server_init());
}

ZTEST(ppp_server, test_init_netmask_failure_logs_and_succeeds)
{
	fail_netmask = true;
	zassert_ok(ppp_server_init());
	fail_netmask = false;
}

ZTEST(ppp_server, test_start_failure_branches)
{
	fail_get_iface = true;
	zassert_equal(ppp_server_start(), -ENODEV);
	fail_get_iface = false;
	zassert_ok(ppp_server_init());

	zassert_ok(net_if_up(ppp_iface));
	fail_down = true;
	zassert_equal(ppp_server_start(), -EIO);
	zassert_true(net_if_is_up(ppp_iface));
	fail_down = false;

	down_ealready = true;
	zassert_ok(ppp_server_start());
	down_ealready = false;
	zassert_true(net_if_is_up(ppp_iface));

	zassert_ok(ppp_server_stop());
	fail_up = true;
	zassert_equal(ppp_server_start(), -EIO);
	zassert_false(net_if_is_up(ppp_iface));
	fail_up = false;

	up_ealready = true;
	zassert_ok(ppp_server_start());
	up_ealready = false;
	zassert_false(net_if_is_up(ppp_iface));

	zassert_ok(ppp_server_start());
	zassert_true(net_if_is_up(ppp_iface));
}

ZTEST(ppp_server, test_stop_failure_branches)
{
	zassert_ok(ppp_server_init());
	zassert_ok(ppp_server_start());

	fail_down = true;
	zassert_equal(ppp_server_stop(), -EIO);
	zassert_true(net_if_is_up(ppp_iface));
	fail_down = false;

	down_ealready = true;
	zassert_ok(ppp_server_stop());
	down_ealready = false;
	zassert_true(net_if_is_up(ppp_iface));

	zassert_ok(ppp_server_stop());
	zassert_false(net_if_is_up(ppp_iface));
	zassert_ok(ppp_server_stop());
}

ZTEST_SUITE(ppp_server, NULL, NULL, before, NULL, NULL);
