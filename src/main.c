/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

/**
 * @file main.c
 * @brief Application composition root for esp_ppp.
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/logging/log_ctrl.h>
#include <zephyr/sys/reboot.h>

#include "led.h"
#include "modem_control.h"
#include "nat.h"
#include "ppp_server.h"
#include "wifi_sta.h"

LOG_MODULE_REGISTER(esp_ppp, CONFIG_LOG_DEFAULT_LEVEL);

/**
 * @brief Initialize the application modules in startup order.
 *
 * Calls led_init(), wifi_sta_init(), ppp_server_init(), nat_init(), and
 * modem_control_init(). A Wi-Fi, PPP, or modem-control failure flushes logs
 * and triggers a cold reboot; a NAT failure is logged as a warning and startup
 * continues without forwarding.
 *
 * @return 0 after successful startup.
 */
int main(void)
{
	int ret;

	LOG_INF("esp_ppp");
	led_init();

	ret = wifi_sta_init();
	if (ret < 0) {
		LOG_ERR("Wi-Fi init failed: %d", ret);
		log_flush();
		sys_reboot(SYS_REBOOT_COLD);
	}

	ret = ppp_server_init();
	if (ret < 0) {
		LOG_ERR("PPP init failed: %d", ret);
		log_flush();
		sys_reboot(SYS_REBOOT_COLD);
	}

	ret = nat_init();
	if (ret < 0) {
		LOG_WRN("NAT init failed: %d", ret);
	}

	ret = modem_control_init();
	if (ret < 0) {
		LOG_ERR("modem control init failed: %d", ret);
		log_flush();
		sys_reboot(SYS_REBOOT_COLD);
	}

	return 0;
}
