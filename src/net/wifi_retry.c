/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

/**
 * @file wifi_retry.c
 * @brief Bounded Wi-Fi retry backoff counters.
 */

#include "wifi_retry.h"

#include <stddef.h>
#include <stdint.h>

#define WIFI_RETRY_DELAY_MS 1000U

/* Initialize retry state with zero attempts; NULL is ignored. */
void wifi_retry_init(struct wifi_retry_state *state, uint32_t max_attempts)
{
	if (state == NULL)
	{
		return;
	}

	state->attempts = 0U;
	state->max_attempts = max_attempts;
}

/* Record a failed attempt and compute the next retry delay; NULL or an
 * exhausted state returns 0.
 */
uint32_t wifi_retry_failure(struct wifi_retry_state *state)
{
	if (state == NULL || state->attempts >= state->max_attempts)
	{
		return 0U;
	}

	state->attempts++;
	return WIFI_RETRY_DELAY_MS * state->attempts;
}

/* Clear the attempt counter after a successful join; NULL is ignored. */
void wifi_retry_success(struct wifi_retry_state *state)
{
	if (state == NULL)
	{
		return;
	}

	state->attempts = 0U;
}
