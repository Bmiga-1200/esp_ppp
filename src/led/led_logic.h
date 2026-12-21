/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

/**
 * @file led_logic.h
 * @brief Pure LED state, mode, and blink-phase mapping.
 */

#ifndef ESP_PPP_LED_LOGIC_H
#define ESP_PPP_LED_LOGIC_H

#include <stdbool.h>
#include <stdint.h>

/** @brief Logical LED states. */
enum led_state
{
	LED_STATE_AWAIT_CREDS = 0, /**< Awaiting credentials, joining, or retry exhaustion. */
	LED_STATE_WIFI_READY,      /**< Wi-Fi joined without a PPP session. */
	LED_STATE_PPP_UP,          /**< PPP session up. */
	LED_STATE_PPP_LOST,        /**< PPP session lost after being up while Wi-Fi remains joined. */
};

/** @brief Output LED drive modes. */
enum led_mode
{
	LED_MODE_FAST_BLINK = 0, /**< Fast blink. */
	LED_MODE_SLOW_BLINK,     /**< Slow blink. */
	LED_MODE_SOLID,          /**< Solid on. */
};

/**
 * @brief Map system status to an LED state.
 *
 * Implements the state table in docs/10-operations-and-diagnostics.md.
 * An active PPP session takes priority; @p ppp_lost selects the lost-session
 * state only while Wi-Fi remains up.
 *
 * @param wifi_up True when the Wi-Fi station is joined and has an IPv4 address.
 * @param ppp_up True while the PPP session is up.
 * @param ppp_lost True after a PPP session ends while Wi-Fi is still up.
 * @return The LED state for the supplied status.
 */
enum led_state led_logic_state(bool wifi_up, bool ppp_up, bool ppp_lost);

/**
 * @brief Map an LED state to its output mode.
 *
 * @param state LED state.
 * @return Fast blink for awaiting credentials, slow blink for Wi-Fi ready or
 * PPP lost, and solid for an active PPP session.
 */
enum led_mode led_logic_mode(enum led_state state);

/**
 * @brief Evaluate the LED output phase for a mode at an elapsed time.
 *
 * Blink modes are on for the first half of each period and off for the
 * second half. A zero blink period is treated as solid on.
 *
 * @param mode LED output mode.
 * @param elapsed_ms Time elapsed within the blink cycle in milliseconds.
 * @param fast_ms Fast blink period in milliseconds.
 * @param slow_ms Slow blink period in milliseconds.
 * @return True when the LED should be lit, false otherwise.
 */
bool led_logic_is_on(enum led_mode mode, uint32_t elapsed_ms,
					 uint32_t fast_ms, uint32_t slow_ms);

#endif
