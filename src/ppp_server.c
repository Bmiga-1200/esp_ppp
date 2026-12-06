/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/ppp.h>

#include "ppp_server.h"

LOG_MODULE_REGISTER(esp_ppp_ppp, CONFIG_LOG_DEFAULT_LEVEL);

static struct net_if *ppp_iface;
static struct net_mgmt_event_callback ppp_cb;

static void ppp_event_handler(struct net_mgmt_event_callback *cb,
			      uint64_t mgmt_event,
			      struct net_if *iface)
{
	ARG_UNUSED(cb);
	ARG_UNUSED(iface);

	if (mgmt_event == NET_EVENT_PPP_PHASE_RUNNING) {
		LOG_INF("PPP client connected, waiting for IP");
	} else if (mgmt_event == NET_EVENT_PPP_CARRIER_OFF) {
		LOG_INF("PPP client lost");
	}
}

int ppp_server_start(void)
{
	struct net_in_addr server_addr;
	int ret;

	ppp_iface = net_if_get_first_by_type(&NET_L2_GET_NAME(PPP));
	if (ppp_iface == NULL) {
		LOG_ERR("PPP interface unavailable");
		return -ENODEV;
	}

	ret = net_addr_pton(NET_AF_INET, CONFIG_ESP_PPP_SERVER_ADDR,
			    &server_addr);
	if (ret < 0) {
		LOG_ERR("invalid PPP server address");
		return ret;
	}

	ret = net_if_ipv4_addr_add(ppp_iface, &server_addr,
				   NET_ADDR_MANUAL, 0) == NULL ?
	      -EADDRINUSE : 0;
	if (ret < 0) {
		LOG_ERR("failed to configure PPP server address");
		return ret;
	}

	(void)net_if_ipv4_set_netmask_by_addr(ppp_iface, &server_addr,
					      &(struct net_in_addr){
						{ { 255, 255, 255, 255 } }
					      });

	net_mgmt_init_event_callback(&ppp_cb, ppp_event_handler,
				     NET_EVENT_PPP_PHASE_RUNNING |
				     NET_EVENT_PPP_CARRIER_OFF);
	net_mgmt_add_event_callback(&ppp_cb);

	ret = net_if_is_up(ppp_iface) ? 0 : net_if_up(ppp_iface);
	if (ret < 0) {
		LOG_ERR("failed to start PPP interface: %d", ret);
		return ret;
	}

	LOG_INF("waiting for PPP client on UART");
	return 0;
}

int ppp_server_stop(void)
{
	if (ppp_iface == NULL) {
		return -ENODEV;
	}

	return net_if_down(ppp_iface);
}
