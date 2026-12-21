/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

/**
 * @file ppp_server.c
 * @brief PPP server interface setup, start/stop, and management events.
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
static ppp_server_phase_dead_cb_t phase_dead_cb;
static bool ppp_initialized;

/**
 * @brief Handle PPP management events on the network event context.
 *
 * Logs phase transitions and forwards PHASE_DEAD to the deferred callback.
 * Must not block or touch the UART.
 *
 * @param cb Event callback descriptor (unused).
 * @param mgmt_event Event that occurred.
 * @param iface Interface associated with the event (unused).
 */
static void ppp_event_handler(struct net_mgmt_event_callback *cb,
							  uint64_t mgmt_event,
							  struct net_if *iface)
{
	ARG_UNUSED(cb);
	ARG_UNUSED(iface);

	if (mgmt_event == NET_EVENT_PPP_PHASE_RUNNING)
	{
		LOG_INF("PPP client connected, waiting for IP");
	}
	else if (mgmt_event == NET_EVENT_PPP_CARRIER_OFF)
	{
		LOG_INF("PPP client lost");
	}
	else if (mgmt_event == NET_EVENT_PPP_PHASE_DEAD)
	{
		/* Do not touch the UART from this context: the command
		 * thread brings the interface down and reclaims it.
		 */
		LOG_INF("PPP link dead");
		if (phase_dead_cb != NULL)
		{
			phase_dead_cb();
		}
	}
}

/* Set the PHASE_DEAD callback; NULL clears it. */
void ppp_server_set_phase_dead_callback(ppp_server_phase_dead_cb_t cb)
{
	phase_dead_cb = cb;
}

/* Initialize the PPP server interface, address, and callbacks; idempotent.
 * Configures the configured server address with a /32 netmask and registers
 * PPP phase event callbacks.
 */
int ppp_server_init(void)
{
	struct net_in_addr server_addr;
	int ret;

	if (ppp_initialized)
	{
		return 0;
	}

	ppp_iface = net_if_get_first_by_type(&NET_L2_GET_NAME(PPP));
	if (ppp_iface == NULL)
	{
		LOG_ERR("PPP interface unavailable");
		return -ENODEV;
	}

	ret = net_addr_pton(NET_AF_INET, CONFIG_ESP_PPP_SERVER_ADDR,
						&server_addr);
	if (ret < 0)
	{
		LOG_ERR("invalid PPP server address");
		return ret;
	}

	ret = net_if_ipv4_addr_add(ppp_iface, &server_addr,
							   NET_ADDR_MANUAL, 0) == NULL
			  ? -EADDRINUSE
			  : 0;
	if (ret < 0)
	{
		LOG_ERR("failed to configure PPP server address");
		return ret;
	}

	if (!net_if_ipv4_set_netmask_by_addr(ppp_iface, &server_addr,
										 &(struct net_in_addr){
											 {{255, 255, 255, 255}}}))
	{
		LOG_WRN("failed to set PPP netmask");
	}

	net_mgmt_init_event_callback(&ppp_cb, ppp_event_handler,
								 NET_EVENT_PPP_PHASE_RUNNING |
									 NET_EVENT_PPP_PHASE_DEAD |
									 NET_EVENT_PPP_CARRIER_OFF);
	net_mgmt_add_event_callback(&ppp_cb);

	ppp_initialized = true;

	return 0;
}

/* Bring the PPP interface up and restart LCP. Brings the interface down first
 * when it is still up after a graceful hang-up, then brings it up so LCP
 * restarts.
 */
int ppp_server_start(void)
{
	int ret;

	ret = ppp_server_init();
	if (ret < 0)
	{
		return ret;
	}

	/* A redial after a graceful hang-up reaches this point with the
	 * interface possibly still up; net_if_up() then only re-enables the
	 * L2, which is what restarts LCP.
	 */
	ret = net_if_is_up(ppp_iface) ? net_if_down(ppp_iface) : 0;
	if (ret < 0 && ret != -EALREADY)
	{
		LOG_ERR("failed to reset PPP interface: %d", ret);
		return ret;
	}

	ret = net_if_up(ppp_iface);
	if (ret < 0 && ret != -EALREADY)
	{
		LOG_ERR("failed to start PPP interface: %d", ret);
		return ret;
	}

	LOG_INF("waiting for PPP client on UART");
	return 0;
}

/* Bring the PPP interface down; returns -ENODEV before initialization. */
int ppp_server_stop(void)
{
	int ret;

	if (ppp_iface == NULL)
	{
		return -ENODEV;
	}

	ret = net_if_down(ppp_iface);

	return ret == -EALREADY ? 0 : ret;
}

#ifdef CONFIG_ZTEST
/* Clear static PPP state and remove the event callback. */
void ppp_server_test_reset(void)
{
	if (ppp_initialized)
	{
		net_mgmt_del_event_callback(&ppp_cb);
	}

	ppp_iface = NULL;
	ppp_initialized = false;
	phase_dead_cb = NULL;
}
#endif
