/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

#ifndef ESP_PPP_WIFI_STA_H
#define ESP_PPP_WIFI_STA_H

enum wifi_sta_event {
	WIFI_STA_JOINING,
	WIFI_STA_JOINED,
	WIFI_STA_FAILED,
	WIFI_STA_EXHAUSTED,
};

typedef void (*wifi_sta_event_callback_t)(enum wifi_sta_event event);

int wifi_sta_init(void);
int wifi_sta_join(const char *ssid, const char *psk);
int wifi_sta_disconnect_iface(void);
void wifi_sta_set_event_callback(wifi_sta_event_callback_t callback);

#endif
