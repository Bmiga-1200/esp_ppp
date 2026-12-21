/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

/**
 * @file led_logic.c
 * @brief Pure LED state, mode, and blink-phase mapping.
 */

#include "led_logic.h"

/* Map system status to an LED state; an active PPP session takes priority
 * and ppp_lost selects the lost state only while Wi-Fi remains up.
 */
enum led_state led_logic_state(bool wifi_up, bool ppp_up, bool ppp_lost)
{
	if (ppp_up)
	{
		return LED_STATE_PPP_UP;
	}

	if (ppp_lost && wifi_up)
	{
		return LED_STATE_PPP_LOST;
	}

	if (wifi_up)
	{
		return LED_STATE_WIFI_READY;
	}

	return LED_STATE_AWAIT_CREDS;
}

/* Map an LED state to its output mode. */
enum led_mode led_logic_mode(enum led_state state)
{
	switch (state)
	{
	case LED_STATE_WIFI_READY:
	case LED_STATE_PPP_LOST:
		return LED_MODE_SLOW_BLINK;
	case LED_STATE_PPP_UP:
		return LED_MODE_SOLID;
	case LED_STATE_AWAIT_CREDS:
	default:
		return LED_MODE_FAST_BLINK;
	}
}

/* Evaluate the LED output phase; blink modes are on for the first half of each
 * period, and a zero period is solid on.
 */
bool led_logic_is_on(enum led_mode mode, uint32_t elapsed_ms, uint32_t fast_ms,
					 uint32_t slow_ms)
{
	uint32_t period;

	switch (mode)
	{
	case LED_MODE_SOLID:
		return true;
	case LED_MODE_SLOW_BLINK:
		period = slow_ms;
		break;
	case LED_MODE_FAST_BLINK:
	default:
		period = fast_ms;
		break;
	}

	if (period == 0U)
	{
		return true;
	}

	return (elapsed_ms % period) < (period / 2U);
}
