/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "wifi_retry.h"

#include <stdint.h>

#define WIFI_RETRY_DELAY_MS 1000U

void wifi_retry_init(struct wifi_retry_state *state, uint32_t max_attempts)
{
	state->attempts = 0U;
	state->max_attempts = max_attempts;
}

uint32_t wifi_retry_failure(struct wifi_retry_state *state)
{
	if (state->attempts >= state->max_attempts) {
		return 0U;
	}

	state->attempts++;
	return WIFI_RETRY_DELAY_MS * state->attempts;
}

void wifi_retry_success(struct wifi_retry_state *state)
{
	state->attempts = 0U;
}
