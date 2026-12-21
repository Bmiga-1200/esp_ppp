/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

/*
 * LED driver integration suite (VS-IT-03).
 *
 * Drives the real LED module against native_sim GPIO emulation. Protects the
 * uninitialized and failed-init no-op contract, initial fast blink, and
 * timer-driven transitions among fast blink, slow blink and solid modes.
 */

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/gpio/gpio_emul.h>
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

#include "led.h"

#define LED_FAST_MS CONFIG_ESP_PPP_LED_FAST_MS
#define LED_SLOW_MS CONFIG_ESP_PPP_LED_SLOW_MS

static const struct gpio_dt_spec led_spec =
	GPIO_DT_SPEC_GET(DT_ALIAS(esp_ppp_led), gpios);

static void *led_setup(void)
{
	led_test_reset();
	return NULL;
}

static void led_before(void *fixture)
{
	ARG_UNUSED(fixture);

	led_test_reset();
	/* Drive the emulated pin low as a configured output so that a stray
	 * led_set_state() call would be visible as a high level.
	 */
	zassert_ok(gpio_pin_configure_dt(&led_spec, GPIO_OUTPUT_INACTIVE));
}

static int led_level(void)
{
	return gpio_emul_output_get_dt(&led_spec);
}

ZTEST(led_integration, test_init_failure_leaves_unready)
{
	const struct device *port = led_spec.port;
	bool was_ready;

	was_ready = device_is_ready(port);
	zassert_true(was_ready);

	port->state->initialized = false;
	led_init();
	port->state->initialized = was_ready;

	/* Failed init must leave led_ready false: no drive, no blink timer. */
	led_set_state(LED_STATE_WIFI_READY);
	zassert_equal(led_level(), 0,
		      "led_set_state() after failed init must not drive the LED");
	k_sleep(K_MSEC(LED_FAST_MS));
	zassert_equal(led_level(), 0,
		      "failed led_init() must not start the blink timer");

	/* A later successful init still works and starts fast blink on. */
	led_init();
	zassert_equal(led_level(), 1,
		      "led_init() must start fast blink with the LED on");
}

ZTEST(led_integration, test_mode_transitions)
{
	led_init();
	zassert_equal(led_level(), 1, "fast blink starts on");

	/* FAST_BLINK: on for the first half period, off for the second half. */
	k_sleep(K_MSEC(LED_FAST_MS / 2U + 20U));
	zassert_equal(led_level(), 0, "fast blink must turn off");
	k_sleep(K_MSEC(LED_FAST_MS / 2U - 10U));
	zassert_equal(led_level(), 1, "fast blink must turn back on");

	/* FAST_BLINK -> SLOW_BLINK: restarts on, slower half period. */
	led_set_state(LED_STATE_WIFI_READY);
	zassert_equal(led_level(), 1, "slow blink starts on");
	k_sleep(K_MSEC(LED_SLOW_MS / 2U + 70U));
	zassert_equal(led_level(), 0, "slow blink must turn off");

	/* SLOW_BLINK -> SOLID: LED on and stays on past a full period. */
	led_set_state(LED_STATE_PPP_UP);
	zassert_equal(led_level(), 1, "solid mode must turn the LED on");
	k_sleep(K_MSEC(LED_SLOW_MS + 100U));
	zassert_equal(led_level(), 1, "solid mode must not blink");

	/* SOLID -> SLOW_BLINK after PPP loss: timer restarts. */
	led_set_state(LED_STATE_PPP_LOST);
	zassert_equal(led_level(), 1, "slow blink restarts on after PPP lost");
	k_sleep(K_MSEC(LED_SLOW_MS / 2U + 70U));
	zassert_equal(led_level(), 0, "slow blink must toggle after PPP lost");
}

ZTEST(led_integration, test_set_state_before_init_is_noop)
{
	zassert_equal(led_level(), 0, "emulated output starts low");

	led_set_state(LED_STATE_WIFI_READY);
	zassert_equal(led_level(), 0,
		      "led_set_state() before led_init() must not drive the LED");

	k_sleep(K_MSEC(LED_FAST_MS));
	zassert_equal(led_level(), 0,
		      "led_set_state() before led_init() must not start a timer");
}

ZTEST_SUITE(led_integration, NULL, led_setup, led_before, NULL, NULL);
