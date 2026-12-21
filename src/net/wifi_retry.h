/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

/**
 * @file wifi_retry.h
 * @brief Bounded Wi-Fi retry counter interface.
 */

#ifndef ESP_PPP_WIFI_RETRY_H
#define ESP_PPP_WIFI_RETRY_H

#include <stdint.h>

/** @brief Retry attempt counter and configured attempt limit. */
struct wifi_retry_state
{
	uint32_t attempts;	   /**< Failed attempts since the last success. */
	uint32_t max_attempts; /**< Maximum attempts before exhaustion. */
};

/**
 * @brief Initialize retry state with zero attempts.
 *
 * @param state Retry state; NULL is ignored.
 * @param max_attempts Maximum attempts before exhaustion.
 */
void wifi_retry_init(struct wifi_retry_state *state, uint32_t max_attempts);

/**
 * @brief Record a failed attempt and compute the next retry delay.
 *
 * @param state Retry state.
 * @return Linear backoff delay in milliseconds, or 0 when attempts are
 * exhausted or @p state is NULL.
 */
uint32_t wifi_retry_failure(struct wifi_retry_state *state);

/**
 * @brief Clear the attempt counter after a successful join.
 *
 * @param state Retry state; NULL is ignored.
 */
void wifi_retry_success(struct wifi_retry_state *state);

#endif
