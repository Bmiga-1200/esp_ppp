/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include <zephyr/ztest.h>

#include "../../../src/wifi_retry.h"

ZTEST(wifi_retry, test_initial_state)
{
	struct wifi_retry_state state;

	wifi_retry_init(&state, 5U);
	zassert_equal(state.attempts, 0U);
	zassert_equal(state.max_attempts, 5U);
}

ZTEST(wifi_retry, test_failure_backoff)
{
	struct wifi_retry_state state;

	wifi_retry_init(&state, 5U);
	zassert_equal(wifi_retry_failure(&state), 1000U);
	zassert_equal(wifi_retry_failure(&state), 2000U);
}

ZTEST(wifi_retry, test_exhaustion)
{
	struct wifi_retry_state state;

	wifi_retry_init(&state, 2U);
	zassert_not_equal(wifi_retry_failure(&state), 0U);
	zassert_not_equal(wifi_retry_failure(&state), 0U);
	zassert_equal(wifi_retry_failure(&state), 0U);
}

ZTEST(wifi_retry, test_success_resets)
{
	struct wifi_retry_state state;

	wifi_retry_init(&state, 5U);
	wifi_retry_failure(&state);
	wifi_retry_success(&state);
	zassert_equal(state.attempts, 0U);
}

ZTEST_SUITE(wifi_retry, NULL, NULL, NULL, NULL, NULL);
