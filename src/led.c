/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include <zephyr/devicetree.h>
#include <zephyr/logging/log.h>

#include "led.h"

LOG_MODULE_REGISTER(esp_ppp_led, CONFIG_LOG_DEFAULT_LEVEL);

#if DT_HAS_ALIAS(esp_ppp_led)
#define ESP_PPP_LED_NODE DT_ALIAS(esp_ppp_led)
#if DT_NODE_HAS_STATUS_OKAY(ESP_PPP_LED_NODE)
#include <zephyr/drivers/gpio.h>
static const struct gpio_dt_spec led =
	GPIO_DT_SPEC_GET(ESP_PPP_LED_NODE, gpios);
#endif
#endif

void led_init(void)
{
#if defined(ESP_PPP_LED_NODE) && DT_NODE_HAS_STATUS_OKAY(ESP_PPP_LED_NODE)
	int ret = gpio_is_ready_dt(&led);

	if (!ret) {
		LOG_WRN("status LED not ready");
		return;
	}

	ret = gpio_pin_configure_dt(&led, GPIO_OUTPUT_INACTIVE);
	if (ret < 0) {
		LOG_ERR("failed to configure status LED: %d", ret);
	}
#endif
}
