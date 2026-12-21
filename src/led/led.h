/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

/**
 * @file led.h
 * @brief Optional status LED control interface.
 */

#ifndef ESP_PPP_LED_H
#define ESP_PPP_LED_H

#include "led_logic.h"

/**
 * @brief Initialize the status LED driver and start its default pattern.
 *
 * Configures the devicetree LED when available and sets it to fast blink.
 * The function is a no-op when the optional LED is not compiled in, and logs
 * warnings when the GPIO device or pin configuration is unavailable.
 */
void led_init(void);

/**
 * @brief Request an LED state.
 *
 * Applies the mapped blink mode when it differs from the active mode. Calls
 * before successful initialization and when the optional LED is not compiled
 * in are no-ops.
 *
 * @param state LED state to display.
 */
void led_set_state(enum led_state state);

#ifdef CONFIG_ZTEST
/**
 * @brief Reset the LED driver state for a test case.
 */
void led_test_reset(void);
#endif

#endif
