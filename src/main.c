/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include "led.h"
#include "ppp_server.h"
#include "wifi_sta.h"

LOG_MODULE_REGISTER(esp_ppp, CONFIG_LOG_DEFAULT_LEVEL);

int main(void)
{
	LOG_INF("esp_ppp");
	led_init();
	wifi_sta_init();
	ppp_server_start();
	return 0;
}
