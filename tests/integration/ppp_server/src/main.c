/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include <zephyr/net/net_if.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/ppp.h>
#include <zephyr/ztest.h>

#include "ppp_server.h"

ZTEST(ppp_server, test_server_start_and_stop)
{
	struct net_in_addr server_addr;
	struct net_if *iface;

	zassert_true(IS_ENABLED(CONFIG_NET_L2_PPP_OPTION_SERVE_IP));
	zassert_false(IS_ENABLED(CONFIG_NET_L2_PPP_PAP));
	zassert_str_equal(CONFIG_ESP_PPP_SERVER_ADDR, "192.168.11.1");
	zassert_str_equal(CONFIG_ESP_PPP_PEER_ADDR, "192.168.11.2");
	zassert_ok(net_addr_pton(NET_AF_INET, CONFIG_ESP_PPP_SERVER_ADDR, &server_addr));

	zassert_ok(ppp_server_start());
	iface = net_if_get_first_by_type(&NET_L2_GET_NAME(PPP));
	zassert_not_null(iface);
	zassert_true(net_if_is_up(iface));
	zassert_not_null(net_if_ipv4_addr_lookup_by_iface(iface, &server_addr));

	zassert_ok(ppp_server_stop());
	zassert_false(net_if_is_up(iface));
}

ZTEST_SUITE(ppp_server, NULL, NULL, NULL, NULL, NULL);
