/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

/**
 * @file led.c
 * @brief Optional status LED driver and blink timer.
 */

#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include "led.h"

LOG_MODULE_REGISTER(esp_ppp_led, CONFIG_LOG_DEFAULT_LEVEL);

#if DT_HAS_ALIAS(esp_ppp_led)
#define ESP_PPP_LED_NODE DT_ALIAS(esp_ppp_led)
#endif

#if defined(ESP_PPP_LED_NODE) && DT_NODE_HAS_STATUS_OKAY(ESP_PPP_LED_NODE)
#define ESP_PPP_LED_READY 1
#endif

#ifdef ESP_PPP_LED_READY
#include <zephyr/drivers/gpio.h>

static const struct gpio_dt_spec led =
	GPIO_DT_SPEC_GET(ESP_PPP_LED_NODE, gpios);
static struct k_timer blink_timer;
static enum led_mode active_mode = LED_MODE_SOLID;
static uint32_t elapsed_ms;
static bool led_ready;

/**
 * @brief Compute the effective blink period for a mode.
 *
 * Rounds odd periods up by one millisecond so the half-period timer cadence
 * matches led_logic_is_on() for every Kconfig value.
 *
 * @param mode LED output mode.
 * @return Effective period in milliseconds.
 */
static uint32_t mode_period_ms(enum led_mode mode)
{
	uint32_t period = mode == LED_MODE_FAST_BLINK
						  ? CONFIG_ESP_PPP_LED_FAST_MS
						  : CONFIG_ESP_PPP_LED_SLOW_MS;
	uint32_t half = period / 2U;

	/* The timer ticks every half period. Keep the effective period even so
	 * led_logic_is_on matches that cadence for every Kconfig value.
	 */
	return half == 0U ? 2U : half * 2U;
}

/**
 * @brief Advance the blink phase and drive the LED GPIO.
 *
 * Runs in timer-expiry context.
 *
 * @param timer Timer that expired.
 */
static void blink_expiry(struct k_timer *timer)
{
	uint32_t period = mode_period_ms(active_mode);
	bool light_on;

	ARG_UNUSED(timer);

	elapsed_ms += period / 2U;
	if (elapsed_ms >= period)
	{
		elapsed_ms -= period;
	}

	light_on = led_logic_is_on(active_mode, elapsed_ms,
							   mode_period_ms(LED_MODE_FAST_BLINK),
							   mode_period_ms(LED_MODE_SLOW_BLINK));
	(void)gpio_pin_set_dt(&led, light_on ? 1 : 0);
}

/**
 * @brief Apply an output mode and restart its blink timer.
 *
 * Stops any active timer before changing the pattern.
 *
 * @param mode LED mode to apply.
 */
static void apply_mode(enum led_mode mode)
{
	uint32_t half;

	k_timer_stop(&blink_timer);
	active_mode = mode;
	elapsed_ms = 0U;
	(void)gpio_pin_set_dt(&led, 1);

	if (mode == LED_MODE_SOLID)
	{
		return;
	}

	half = mode_period_ms(mode) / 2U;
	k_timer_start(&blink_timer, K_MSEC(half), K_MSEC(half));
}
#endif /* ESP_PPP_LED_READY */

/* Initialize the optional status LED. */
void led_init(void)
{
#ifdef ESP_PPP_LED_READY
	int ret;

	if (!gpio_is_ready_dt(&led))
	{
		LOG_WRN("status LED not ready");
		return;
	}

	k_timer_init(&blink_timer, blink_expiry, NULL);

	ret = gpio_pin_configure_dt(&led, GPIO_OUTPUT_INACTIVE);
	if (ret < 0)
	{
		LOG_ERR("failed to configure status LED: %d", ret);
		return;
	}

	led_ready = true;
	apply_mode(LED_MODE_FAST_BLINK);
#endif
}

#ifdef CONFIG_ZTEST
/* Reset the LED driver state for a test case. */
void led_test_reset(void)
{
#ifdef ESP_PPP_LED_READY
	if (led_ready)
	{
		k_timer_stop(&blink_timer);
	}

	led_ready = false;
	active_mode = LED_MODE_SOLID;
	elapsed_ms = 0U;
#endif
}
#endif

/* Request an LED state; ignore it before initialization or when the active
 * mode already matches.
 */
void led_set_state(enum led_state state)
{
#ifdef ESP_PPP_LED_READY
	enum led_mode mode = led_logic_mode(state);

	if (!led_ready)
	{
		return;
	}

	if (mode == active_mode)
	{
		return;
	}

	apply_mode(mode);
#else
	ARG_UNUSED(state);
#endif
}
