/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

/**
 * @file nat_plan.c
 * @brief Pure NAT rule ordering and prefix helpers.
 */

#include "nat.h"

/* Return the number of NAT rules. */
size_t nat_rule_count(void)
{
	return NAT_RULE_COUNT;
}

/* Return the rule at an index, or NAT_RULE_COUNT when out of range. */
enum nat_rule nat_rule_at(size_t index)
{
	if (index >= NAT_RULE_COUNT)
	{
		return NAT_RULE_COUNT;
	}

	return (enum nat_rule)index;
}

/* Return the rule index removed at a teardown step, or 0 when out of range. */
size_t nat_teardown_index(size_t step)
{
	if (step >= NAT_RULE_COUNT)
	{
		return 0U;
	}

	return NAT_RULE_COUNT - 1U - step;
}

/* Return the peer route prefix length (32). */
uint8_t nat_peer_prefix_len(void)
{
	return 32U;
}
