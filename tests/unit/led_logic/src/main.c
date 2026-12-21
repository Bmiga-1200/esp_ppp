/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

/*
 * LED logic unit suite (VS-UT-03).
 *
 * Pure state-to-pattern mapping for FR-44 and blink timing from the
 * configured fast and slow periods for FR-46.
 */

#include <zephyr/ztest.h>

#include "led_logic.h"

#define FAST_MS 100U
#define SLOW_MS 500U

ZTEST(led_logic, test_await_creds_fast_blink)
{
	zassert_equal(led_logic_state(false, false, false),
		      LED_STATE_AWAIT_CREDS);
	zassert_equal(led_logic_mode(LED_STATE_AWAIT_CREDS),
		      LED_MODE_FAST_BLINK);

	/* FR-44: retry exhaustion while not joined maps to AWAIT_CREDS and
	 * the fast-blink mode.
	 */
	zassert_equal(led_logic_state(false, false, true),
		      LED_STATE_AWAIT_CREDS);
}

ZTEST(led_logic, test_wifi_ready_slow_blink)
{
	zassert_equal(led_logic_state(true, false, false),
		      LED_STATE_WIFI_READY);
	zassert_equal(led_logic_mode(LED_STATE_WIFI_READY),
		      LED_MODE_SLOW_BLINK);
}

ZTEST(led_logic, test_ppp_up_solid)
{
	zassert_equal(led_logic_state(true, true, false), LED_STATE_PPP_UP);
	zassert_equal(led_logic_mode(LED_STATE_PPP_UP), LED_MODE_SOLID);
}

ZTEST(led_logic, test_ppp_lost_slow_blink)
{
	zassert_equal(led_logic_state(true, false, true), LED_STATE_PPP_LOST);
	zassert_equal(led_logic_mode(LED_STATE_PPP_LOST),
		      LED_MODE_SLOW_BLINK);
}

ZTEST(led_logic, test_solid_always_on)
{
	zassert_true(led_logic_is_on(LED_MODE_SOLID, 0U, FAST_MS, SLOW_MS));
	zassert_true(led_logic_is_on(LED_MODE_SOLID, 1234U, FAST_MS, SLOW_MS));
}

ZTEST(led_logic, test_blink_timing)
{
	zassert_true(led_logic_is_on(LED_MODE_FAST_BLINK, 0U, FAST_MS,
				     SLOW_MS));
	zassert_true(led_logic_is_on(LED_MODE_FAST_BLINK, 49U, FAST_MS,
				     SLOW_MS));
	zassert_false(led_logic_is_on(LED_MODE_FAST_BLINK, 50U, FAST_MS,
				      SLOW_MS));
	zassert_true(led_logic_is_on(LED_MODE_FAST_BLINK, 100U, FAST_MS,
				     SLOW_MS));

	zassert_true(led_logic_is_on(LED_MODE_SLOW_BLINK, 0U, FAST_MS,
				     SLOW_MS));
	zassert_false(led_logic_is_on(LED_MODE_SLOW_BLINK, 250U, FAST_MS,
				      SLOW_MS));
	zassert_true(led_logic_is_on(LED_MODE_SLOW_BLINK, 500U, FAST_MS,
				     SLOW_MS));
}

ZTEST_SUITE(led_logic, NULL, NULL, NULL, NULL, NULL);
