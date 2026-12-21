/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

/**
 * @file wifi_sta.c
 * @brief Wi-Fi station join, retry, status query, and default-router handling.
 */

#include <zephyr/kernel.h>
#include <string.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/wifi_mgmt.h>

#include "at_parser.h"
#include "str_util.h"
#include "wifi_retry.h"
#include "wifi_sta.h"

LOG_MODULE_REGISTER(esp_ppp_wifi, CONFIG_LOG_DEFAULT_LEVEL);

static struct net_if *wifi_iface;
static struct net_mgmt_event_callback wifi_cb;
static struct net_mgmt_event_callback ipv4_cb;
static K_MUTEX_DEFINE(wifi_lock);
static bool wifi_initialized;

/* Gateway of the default router installed by the latest DHCP bind, so a later
 * bind replaces it and link-down removes it.
 */
static struct net_in_addr bound_gw;
static bool bound_gw_valid;
static struct k_work_delayable retry_work;
static struct wifi_retry_state retry_state;
static struct wifi_connect_req_params connect_params;
static char connect_ssid[AT_PARSER_MAX_SSID_LEN + 1U];
static char connect_psk[AT_PARSER_MAX_PSK_LEN + 1U];
/* Snapshot owned by the single retry work item, so retry_join() never passes
 * shared state to net_mgmt() and keeps the system workqueue stack bounded.
 */
static struct wifi_connect_req_params retry_params;
static char retry_ssid[AT_PARSER_MAX_SSID_LEN + 1U];
static char retry_psk[AT_PARSER_MAX_PSK_LEN + 1U];
static enum wifi_sta_stage last_stage;
static wifi_sta_event_callback_t event_callback;

/**
 * @brief Notify the registered station event callback.
 *
 * @param event Event to emit.
 */
static void emit_event(enum wifi_sta_event event)
{
	if (event_callback != NULL)
	{
		event_callback(event);
	}
}

/**
 * @brief Map a connect result status to a join failure stage.
 *
 * @param status Driver connect status result.
 * @return TIMEOUT for WIFI_STATUS_CONN_TIMEOUT, ASSOC for other failures.
 */
static enum wifi_sta_stage stage_from_status(int status)
{
	if (status == WIFI_STATUS_CONN_TIMEOUT)
	{
		return WIFI_STA_STAGE_TIMEOUT;
	}

	return WIFI_STA_STAGE_ASSOC;
}

/**
 * @brief Clamp a DHCP lease duration to the router lifetime field.
 *
 * The router lifetime is 16 bits. A lease of 0 or UINT32_MAX maps to 0, which
 * the API reads as "never expires".
 *
 * @param lease_s Lease duration in seconds.
 * @return Router lifetime in seconds, 0 for infinite.
 */
static uint16_t router_lifetime_s(uint32_t lease_s)
{
	if (lease_s == 0U || lease_s == UINT32_MAX)
	{
		return 0U;
	}

	return lease_s > UINT16_MAX ? UINT16_MAX : (uint16_t)lease_s;
}

/* Remove the default router installed for a gateway. */
int wifi_sta_router_remove(struct net_if *iface, const struct net_in_addr *gw)
{
	struct net_if_router *router;

	if (iface == NULL || gw == NULL)
	{
		return -EINVAL;
	}

	router = net_if_ipv4_router_find_default(iface, gw);
	if (router == NULL)
	{
		return -ENOENT;
	}

	/* find_default ignores the address, so verify it matches @p gw. */
	if (!net_ipv4_addr_cmp(&router->address.in_addr, gw))
	{
		return -ENOENT;
	}

	return net_if_ipv4_router_rm(router) ? 0 : -EIO;
}

/* Install a DHCP gateway as the interface default router. Replaces the router
 * recorded from any earlier bind; a lease of 0 or UINT32_MAX yields an
 * infinite router lifetime. Also stores the gateway as the interface gateway
 * value.
 */
int wifi_sta_router_install(struct net_if *iface, const struct net_in_addr *gw,
							uint32_t lease_s)
{
	struct net_if_router *router;
	struct net_in_addr old_gw;
	bool have_old;
	char gw_str[NET_IPV4_ADDR_LEN];
	uint16_t lifetime;
	int ret;

	if (iface == NULL || gw == NULL ||
		net_ipv4_is_addr_unspecified(gw))
	{
		return -EINVAL;
	}

	/* DHCPv4 exposes the gateway only as a value; mirror it on the
	 * interface, matching what DHCPv4 itself stores.
	 */
	net_if_ipv4_set_gw(iface, gw);

	k_mutex_lock(&wifi_lock, K_FOREVER);
	have_old = bound_gw_valid;
	if (have_old)
	{
		old_gw = bound_gw;
	}
	k_mutex_unlock(&wifi_lock);

	/* A renewal binds again: replace the existing router, do not stack. */
	if (have_old)
	{
		ret = wifi_sta_router_remove(iface, &old_gw);
		if (ret < 0 && ret != -ENOENT)
		{
			return ret;
		}
	}

	lifetime = router_lifetime_s(lease_s);
	router = net_if_ipv4_router_add(iface, gw, true, lifetime);
	if (router == NULL)
	{
		return -ENOMEM;
	}

	k_mutex_lock(&wifi_lock, K_FOREVER);
	bound_gw = *gw;
	bound_gw_valid = true;
	k_mutex_unlock(&wifi_lock);

	if (net_addr_ntop(NET_AF_INET, gw, gw_str, sizeof(gw_str)) != NULL)
	{
		LOG_INF("WiFi default router %s, lifetime %us", gw_str,
				lease_s);
	}

	return 0;
}

/**
 * @brief Handle DHCPv4 bound events by installing the default router.
 *
 * @param cb Management event callback; cb->info carries the DHCP lease.
 * @param mgmt_event Management event.
 * @param iface Interface associated with the event.
 */
static void ipv4_event_handler(struct net_mgmt_event_callback *cb,
							   uint64_t mgmt_event, struct net_if *iface)
{
	const struct net_if_dhcpv4 *lease;
	int ret;

	if (mgmt_event != NET_EVENT_IPV4_DHCP_BOUND)
	{
		return;
	}

	lease = (const struct net_if_dhcpv4 *)cb->info;
	if (lease == NULL)
	{
		return;
	}

	ret = wifi_sta_router_install(iface, &lease->gw, lease->lease_time);
	if (ret < 0)
	{
		LOG_WRN("failed to install WiFi default router: %d", ret);
	}
}

/**
 * @brief Schedule the retry work or signal exhaustion.
 *
 * @param delay Delay in milliseconds, or 0 when attempts are exhausted.
 * @return True when the retry was scheduled, false when exhausted.
 */
static bool schedule_retry_work(uint32_t delay)
{
	if (delay == 0U)
	{
		LOG_ERR("WiFi retry exhausted");
		emit_event(WIFI_STA_EXHAUSTED);
		return false;
	}

	k_work_reschedule(&retry_work, K_MSEC(delay));
	return true;
}

/**
 * @brief Retry the last join using the saved credential snapshot.
 *
 * Copies the shared request into the work item's own snapshot before calling
 * net_mgmt(). An immediate driver rejection records another failure and
 * reschedules the work.
 *
 * @param work Expired delayable work item (unused).
 */
static void retry_join(struct k_work *work)
{
	int ret;

	ARG_UNUSED(work);

	k_mutex_lock(&wifi_lock, K_FOREVER);
	if (wifi_iface == NULL)
	{
		k_mutex_unlock(&wifi_lock);
		return;
	}

	retry_params = connect_params;
	str_util_copy(retry_ssid, sizeof(retry_ssid), connect_ssid);
	str_util_copy(retry_psk, sizeof(retry_psk), connect_psk);
	k_mutex_unlock(&wifi_lock);

	retry_params.ssid = (const uint8_t *)retry_ssid;
	retry_params.psk = (const uint8_t *)retry_psk;

	emit_event(WIFI_STA_JOINING);
	LOG_INF("WiFi retry joining SSID: %s", retry_ssid);
	ret = net_mgmt(NET_REQUEST_WIFI_CONNECT, wifi_iface, &retry_params,
				   sizeof(retry_params));
	if (ret < 0)
	{
		uint32_t delay;

		k_mutex_lock(&wifi_lock, K_FOREVER);
		delay = wifi_retry_failure(&retry_state);
		k_mutex_unlock(&wifi_lock);
		(void)schedule_retry_work(delay);
	}
}

/**
 * @brief Handle Wi-Fi connect and disconnect result events.
 *
 * A disconnect removes the router from the last DHCP bind. A connect result
 * either clears failure state and emits JOINED, or records the failure stage
 * and schedules a retry (or emits EXHAUSTED).
 *
 * @param cb Management event callback.
 * @param mgmt_event Management event.
 * @param iface Interface associated with the event.
 */
static void wifi_event_handler(struct net_mgmt_event_callback *cb,
							   uint64_t mgmt_event,
							   struct net_if *iface)
{
	if (mgmt_event == NET_EVENT_WIFI_DISCONNECT_RESULT)
	{
		struct net_in_addr gw;
		bool remove_gw = false;
		int ret;

		/* The link is down: do not leave the lease's router behind. */
		if (iface == NULL)
		{
			iface = wifi_iface;
		}

		if (iface == NULL)
		{
			return;
		}

		k_mutex_lock(&wifi_lock, K_FOREVER);
		if (bound_gw_valid)
		{
			gw = bound_gw;
			bound_gw_valid = false;
			remove_gw = true;
		}
		k_mutex_unlock(&wifi_lock);

		if (remove_gw)
		{
			ret = wifi_sta_router_remove(iface, &gw);
			if (ret < 0 && ret != -ENOENT)
			{
				LOG_WRN("failed to remove WiFi default router: %d",
						ret);
			}
		}

		return;
	}

	if (mgmt_event == NET_EVENT_WIFI_CONNECT_RESULT)
	{
		const struct wifi_status *status =
			(const struct wifi_status *)cb->info;
		char ssid[AT_PARSER_MAX_SSID_LEN + 1U];

		if (status == NULL)
		{
			LOG_WRN("WiFi connect result missing status");
			return;
		}

		if (status->status == 0)
		{
			k_mutex_lock(&wifi_lock, K_FOREVER);
			last_stage = WIFI_STA_STAGE_NONE;
			wifi_retry_success(&retry_state);
			k_work_cancel_delayable(&retry_work);
			str_util_copy(ssid, sizeof(ssid), connect_ssid);
			k_mutex_unlock(&wifi_lock);

			LOG_INF("WiFi joined SSID: %s", ssid);
			emit_event(WIFI_STA_JOINED);
		}
		else
		{
			uint32_t delay;
			uint32_t attempts;
			uint32_t max_attempts;

			k_mutex_lock(&wifi_lock, K_FOREVER);
			last_stage = stage_from_status(status->status);
			delay = wifi_retry_failure(&retry_state);
			attempts = retry_state.attempts;
			max_attempts = retry_state.max_attempts;
			k_mutex_unlock(&wifi_lock);

			LOG_WRN("WiFi join failed (%d), attempt %u/%u",
					status->status, attempts, max_attempts);
			if (schedule_retry_work(delay))
			{
				emit_event(WIFI_STA_FAILED);
			}
		}
	}
}

/* Start joining a Wi-Fi network. Validates lengths, resets retry state,
 * snapshots the credentials, and requests the connection with a 30 s driver
 * timeout.
 */
int wifi_sta_join(const char *ssid, const char *psk)
{
	size_t ssid_len;
	size_t psk_len;

	if (wifi_iface == NULL || ssid == NULL || psk == NULL)
	{
		return -EINVAL;
	}

	ssid_len = strlen(ssid);
	psk_len = strlen(psk);
	if (ssid_len == 0U || ssid_len > AT_PARSER_MAX_SSID_LEN ||
		psk_len > AT_PARSER_MAX_PSK_LEN)
	{
		return -EINVAL;
	}

	k_mutex_lock(&wifi_lock, K_FOREVER);
	last_stage = WIFI_STA_STAGE_NONE;
	k_work_cancel_delayable(&retry_work);
	wifi_retry_init(&retry_state, CONFIG_ESP_PPP_WIFI_MAX_RETRY);
	str_util_copy(connect_ssid, sizeof(connect_ssid), ssid);
	str_util_copy(connect_psk, sizeof(connect_psk), psk);
	memset(&connect_params, 0, sizeof(connect_params));
	connect_params.ssid = (const uint8_t *)connect_ssid;
	connect_params.ssid_length = (uint8_t)ssid_len;
	connect_params.psk = (const uint8_t *)connect_psk;
	connect_params.psk_length = (uint8_t)psk_len;
	connect_params.channel = WIFI_CHANNEL_ANY;
	connect_params.band = WIFI_FREQ_BAND_2_4_GHZ;
	connect_params.security =
		psk_len == 0U ? WIFI_SECURITY_TYPE_NONE : WIFI_SECURITY_TYPE_PSK;
	connect_params.timeout = WIFI_STA_CONNECT_TIMEOUT_S;
	k_mutex_unlock(&wifi_lock);

	emit_event(WIFI_STA_JOINING);
	LOG_INF("WiFi joining SSID: %s", ssid);
	return net_mgmt(NET_REQUEST_WIFI_CONNECT, wifi_iface,
					&connect_params,
					sizeof(struct wifi_connect_req_params));
}

/* Query association and IPv4 status from the Wi-Fi driver. */
int wifi_sta_query(bool *associated, bool *ip_up)
{
	struct wifi_iface_status status = {0};
	int ret;

	if (wifi_iface == NULL || associated == NULL || ip_up == NULL)
	{
		return -EINVAL;
	}

	ret = net_mgmt(NET_REQUEST_WIFI_IFACE_STATUS, wifi_iface, &status,
				   sizeof(status));
	if (ret < 0)
	{
		return ret;
	}

	/* The ESP32 driver maps its connected state to WIFI_STATE_COMPLETED;
	 * WIFI_STATE_ASSOCIATED is the first state that reports the station on
	 * an AP.
	 */
	*associated = status.state >= WIFI_STATE_ASSOCIATED;
	*ip_up = net_if_ipv4_get_global_addr(wifi_iface,
										 NET_ADDR_PREFERRED) != NULL;

	return 0;
}

/* Format the Wi-Fi interface gateway as dotted-quad text. Writes 0.0.0.0 when
 * DHCP set no gateway or before the interface is available, so AT+CWJAP?
 * always has a third field. The getter returns the interface gateway by value;
 * DHCPv4 stores the router only in that field.
 */
int wifi_sta_gateway(char *buf, size_t len)
{
	struct net_in_addr gw;

	if (buf == NULL || len < NET_IPV4_ADDR_LEN)
	{
		return -EINVAL;
	}

	/* The AT field is always present, so answer even without a driver. */
	(void)strcpy(buf, "0.0.0.0");
	if (wifi_iface == NULL)
	{
		return -ENODEV;
	}

	gw = net_if_ipv4_get_gw(wifi_iface);
	/* An unset gateway formats as 0.0.0.0 by itself. */
	(void)net_addr_ntop(NET_AF_INET, &gw, buf, len);

	return 0;
}

/* Get the last join failure stage. */
enum wifi_sta_stage wifi_sta_last_stage(void)
{
	enum wifi_sta_stage stage;

	k_mutex_lock(&wifi_lock, K_FOREVER);
	stage = last_stage;
	k_mutex_unlock(&wifi_lock);

	return stage;
}

/* Disconnect the station interface and cancel any pending retry. */
int wifi_sta_disconnect_iface(void)
{
	if (wifi_iface == NULL)
	{
		return -ENODEV;
	}

	k_work_cancel_delayable(&retry_work);

	return net_mgmt(NET_REQUEST_WIFI_DISCONNECT, wifi_iface,
					NULL, 0);
}

/* Register the station event callback; NULL clears it. */
void wifi_sta_set_event_callback(wifi_sta_event_callback_t callback)
{
	event_callback = callback;
}

/* Initialize the station interface, retry work, and event callbacks;
 * idempotent. Does not start a join; the command thread drives joins from the
 * credential store.
 */
int wifi_sta_init(void)
{
	if (wifi_initialized)
	{
		return 0;
	}

	wifi_iface = net_if_get_wifi_sta();
	if (wifi_iface == NULL)
	{
		LOG_ERR("WiFi STA interface unavailable");
		return -ENODEV;
	}

	wifi_retry_init(&retry_state, CONFIG_ESP_PPP_WIFI_MAX_RETRY);
	k_work_init_delayable(&retry_work, retry_join);
	net_mgmt_init_event_callback(&wifi_cb, wifi_event_handler,
								 NET_EVENT_WIFI_CONNECT_RESULT |
									 NET_EVENT_WIFI_DISCONNECT_RESULT);
	net_mgmt_add_event_callback(&wifi_cb);

	net_mgmt_init_event_callback(&ipv4_cb, ipv4_event_handler,
								 NET_EVENT_IPV4_DHCP_BOUND);
	net_mgmt_add_event_callback(&ipv4_cb);

	wifi_initialized = true;

	/* The boot join is driven by the credential store on the command
	 * thread, not here.
	 */
	return 0;
}

#ifdef CONFIG_ZTEST
/* Clear static station state and remove event callbacks for testing. */
void wifi_sta_test_reset(void)
{
	if (wifi_initialized)
	{
		k_work_cancel_delayable(&retry_work);
		net_mgmt_del_event_callback(&wifi_cb);
		net_mgmt_del_event_callback(&ipv4_cb);
	}

	k_mutex_lock(&wifi_lock, K_FOREVER);
	wifi_iface = NULL;
	wifi_initialized = false;
	last_stage = WIFI_STA_STAGE_NONE;
	bound_gw_valid = false;
	k_mutex_unlock(&wifi_lock);
	event_callback = NULL;
}
#endif
