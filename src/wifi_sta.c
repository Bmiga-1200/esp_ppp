/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include <zephyr/kernel.h>
#include <string.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/wifi_mgmt.h>

#include "wifi_retry.h"
#include "wifi_sta.h"

LOG_MODULE_REGISTER(esp_ppp_wifi, CONFIG_LOG_DEFAULT_LEVEL);

static struct net_if *wifi_iface;
static struct net_mgmt_event_callback wifi_cb;
static struct k_work_delayable retry_work;
static struct wifi_retry_state retry_state;
static struct wifi_connect_req_params connect_params;
static wifi_sta_event_callback_t event_callback;

static void emit_event(enum wifi_sta_event event)
{
	if (event_callback != NULL) {
		event_callback(event);
	}
}

static void retry_join(struct k_work *work)
{
	ARG_UNUSED(work);

	if (wifi_iface == NULL) {
		return;
	}

	emit_event(WIFI_STA_JOINING);
	LOG_INF("WiFi retry joining SSID: %s",
		(const char *)connect_params.ssid);
	int ret = net_mgmt(NET_REQUEST_WIFI_CONNECT, wifi_iface,
			   &connect_params,
			   sizeof(struct wifi_connect_req_params));
	if (ret < 0) {
		uint32_t delay = wifi_retry_failure(&retry_state);

		if (delay == 0U) {
			LOG_ERR("WiFi retry exhausted");
			emit_event(WIFI_STA_EXHAUSTED);
		} else {
			k_work_reschedule(&retry_work, K_MSEC(delay));
		}
	}
}

static void wifi_event_handler(struct net_mgmt_event_callback *cb,
			       uint64_t mgmt_event,
			       struct net_if *iface)
{
	ARG_UNUSED(iface);

	if (mgmt_event == NET_EVENT_WIFI_CONNECT_RESULT) {
		const struct wifi_status *status =
			(const struct wifi_status *)cb->info;

		if (status->status == 0) {
			wifi_retry_success(&retry_state);
			k_work_cancel_delayable(&retry_work);
			LOG_INF("WiFi joined SSID: %s",
				(const char *)connect_params.ssid);
			emit_event(WIFI_STA_JOINED);
		} else {
			uint32_t delay = wifi_retry_failure(&retry_state);

			LOG_WRN("WiFi join failed (%d), attempt %u/%u",
				status->status, retry_state.attempts,
				retry_state.max_attempts);
			if (delay == 0U) {
				LOG_ERR("WiFi retry exhausted");
				emit_event(WIFI_STA_EXHAUSTED);
			} else {
				k_work_reschedule(&retry_work, K_MSEC(delay));
				emit_event(WIFI_STA_FAILED);
			}
		}
	}
}

int wifi_sta_join(const char *ssid, const char *psk)
{
	if (wifi_iface == NULL || ssid == NULL || psk == NULL ||
	    ssid[0] == '\0') {
		return -EINVAL;
	}

	connect_params.ssid = (const uint8_t *)ssid;
	connect_params.ssid_length = (uint8_t)strlen(ssid);
	connect_params.psk = (const uint8_t *)psk;
	connect_params.psk_length = (uint8_t)strlen(psk);
	connect_params.channel = WIFI_CHANNEL_ANY;
	connect_params.band = WIFI_FREQ_BAND_2_4_GHZ;
	connect_params.security =
		psk[0] == '\0' ? WIFI_SECURITY_TYPE_NONE :
		WIFI_SECURITY_TYPE_PSK;

	emit_event(WIFI_STA_JOINING);
	LOG_INF("WiFi joining SSID: %s", ssid);
	return net_mgmt(NET_REQUEST_WIFI_CONNECT, wifi_iface,
			&connect_params,
			sizeof(struct wifi_connect_req_params));
}

int wifi_sta_disconnect_iface(void)
{
	k_work_cancel_delayable(&retry_work);

	if (wifi_iface == NULL) {
		return -ENODEV;
	}

	return net_mgmt(NET_REQUEST_WIFI_DISCONNECT, wifi_iface,
			NULL, 0);
}

void wifi_sta_set_event_callback(wifi_sta_event_callback_t callback)
{
	event_callback = callback;
}

int wifi_sta_init(void)
{
	wifi_iface = net_if_get_wifi_sta();
	if (wifi_iface == NULL) {
		LOG_ERR("WiFi STA interface unavailable");
		return -ENODEV;
	}

	wifi_retry_init(&retry_state, CONFIG_ESP_PPP_WIFI_MAX_RETRY);
	k_work_init_delayable(&retry_work, retry_join);
	net_mgmt_init_event_callback(&wifi_cb, wifi_event_handler,
				     NET_EVENT_WIFI_CONNECT_RESULT);
	net_mgmt_add_event_callback(&wifi_cb);

	if (CONFIG_ESP_PPP_DEV_SSID[0] != '\0') {
		int ret = wifi_sta_join(CONFIG_ESP_PPP_DEV_SSID,
					CONFIG_ESP_PPP_DEV_PSK);
		if (ret < 0) {
			LOG_ERR("WiFi join request failed: %d", ret);
		}
	}

	return 0;
}
