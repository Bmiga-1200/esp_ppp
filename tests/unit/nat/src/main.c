/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

/*
 * NAT plan unit suite (VS-UT-06).
 *
 * Protects the three-rule TCP/UDP/ICMP order, reverse teardown order and the
 * peer /32 route prefix (FR-38, FR-39).
 */

#include <zephyr/ztest.h>

#include "nat.h"

ZTEST(nat_plan, test_rule_order)
{
	zassert_equal(nat_rule_count(), 3U);
	zassert_equal(nat_rule_at(0), NAT_RULE_TCP);
	zassert_equal(nat_rule_at(1), NAT_RULE_UDP);
	zassert_equal(nat_rule_at(2), NAT_RULE_ICMP);
	zassert_equal(nat_rule_at(3), NAT_RULE_COUNT);
}

ZTEST(nat_plan, test_teardown_is_reverse)
{
	zassert_equal(nat_teardown_index(0), 2U);
	zassert_equal(nat_teardown_index(1), 1U);
	zassert_equal(nat_teardown_index(2), 0U);
}

ZTEST(nat_plan, test_peer_route_is_host_route)
{
	zassert_equal(nat_peer_prefix_len(), 32U);
}

ZTEST_SUITE(nat_plan, NULL, NULL, NULL, NULL, NULL);
