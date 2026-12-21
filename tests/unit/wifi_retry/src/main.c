/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

/*
 * Wi-Fi retry state unit suite (VS-UT-10).
 *
 * Covers the attempt counter, attempt x 1000 ms backoff, exhaustion, budget
 * reset on re-init and success, and NULL-state safety (FR-27, NFR-02).
 */

#include <zephyr/ztest.h>

#include "../../../../src/net/wifi_retry.h"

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

ZTEST(wifi_retry, test_reinit_restores_budget)
{
	struct wifi_retry_state state;

	wifi_retry_init(&state, 1U);
	zassert_not_equal(wifi_retry_failure(&state), 0U);
	zassert_equal(wifi_retry_failure(&state), 0U);

	wifi_retry_init(&state, 1U);
	zassert_equal(state.attempts, 0U);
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

ZTEST(wifi_retry, test_null_state_is_safe)
{
	wifi_retry_init(NULL, 5U);
	zassert_equal(wifi_retry_failure(NULL), 0U);
	wifi_retry_success(NULL);
}

ZTEST_SUITE(wifi_retry, NULL, NULL, NULL, NULL, NULL);
