/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

#ifndef ESP_PPP_WIFI_RETRY_H
#define ESP_PPP_WIFI_RETRY_H

#include <stdint.h>

struct wifi_retry_state {
	uint32_t attempts;
	uint32_t max_attempts;
};

void wifi_retry_init(struct wifi_retry_state *state, uint32_t max_attempts);
uint32_t wifi_retry_failure(struct wifi_retry_state *state);
void wifi_retry_success(struct wifi_retry_state *state);

#endif
