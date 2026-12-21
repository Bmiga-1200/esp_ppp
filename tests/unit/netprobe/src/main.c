/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

/*
 * Netprobe unit suite (VS-UT-08).
 *
 * Covers errno-to-reason mapping and reason strings (FR-32), single-owner
 * flight transitions and busy predicates (FR-33), argument rejection,
 * idempotent init and the real probe thread on native_sim (FR-31).
 */

#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/net/net_if.h>
#include <zephyr/ztest.h>

#include "../../../../src/net/netprobe.h"

ZTEST(netprobe, test_errno_mapping)
{
	zassert_equal(netprobe_reason_from_errno(0), NETPROBE_OK);
	zassert_equal(netprobe_reason_from_errno(ECONNREFUSED),
		      NETPROBE_CONNECT_REFUSED);
	zassert_equal(netprobe_reason_from_errno(ETIMEDOUT),
		      NETPROBE_CONNECT_TIMEOUT);
	zassert_equal(netprobe_reason_from_errno(EHOSTUNREACH),
		      NETPROBE_CONNECT_FAILED);
	zassert_equal(netprobe_reason_from_errno(ENETUNREACH),
		      NETPROBE_CONNECT_FAILED);
	zassert_equal(netprobe_reason_from_errno(EIO),
		      NETPROBE_CONNECT_FAILED);
	zassert_equal(netprobe_reason_from_errno(EINVAL),
		      NETPROBE_CONNECT_FAILED);
}

ZTEST(netprobe, test_reason_strings)
{
	zassert_str_equal(netprobe_reason_str(NETPROBE_OK), "OK");
	zassert_str_equal(netprobe_reason_str(NETPROBE_NO_IP), "NO_IP");
	zassert_str_equal(netprobe_reason_str(NETPROBE_NO_GATEWAY),
			  "NO_GATEWAY");
	zassert_str_equal(netprobe_reason_str(NETPROBE_CONNECT_TIMEOUT),
			  "CONNECT_TIMEOUT");
	zassert_str_equal(netprobe_reason_str(NETPROBE_CONNECT_REFUSED),
			  "CONNECT_REFUSED");
	zassert_str_equal(netprobe_reason_str(NETPROBE_CONNECT_FAILED),
			  "CONNECT_FAILED");
}

/* FR-32: with no Wi-Fi station interface the check reports NO_IP before any
 * socket work, so native_sim needs no network setup for this test.
 */
ZTEST(netprobe, test_without_wifi_is_no_ip)
{
	zassert_is_null(net_if_get_wifi_sta());
	zassert_equal(netprobe_connect("1.1.1.1", 443), NETPROBE_NO_IP);
}

/* FR-33: an unfinished probe leaves the flight RUNNING with no ready result,
 * so the AT side cannot take one early.
 */
ZTEST(netprobe, test_flight_take_before_done_returns_false)
{
	struct netprobe_flight flight;
	enum netprobe_reason reason = NETPROBE_OK;

	netprobe_flight_reset(&flight);
	zassert_true(netprobe_flight_begin(&flight));
	zassert_false(netprobe_flight_take(&flight, &reason));
	zassert_equal(flight.state, NETPROBE_RUNNING);
	zassert_equal(reason, NETPROBE_OK, "take must not write a result");

	zassert_true(netprobe_flight_finish(&flight, NETPROBE_CONNECT_TIMEOUT));
	zassert_true(netprobe_flight_take(&flight, &reason));
	zassert_equal(reason, NETPROBE_CONNECT_TIMEOUT);
	zassert_equal(flight.state, NETPROBE_IDLE);
	zassert_false(netprobe_flight_take(&flight, &reason));
}

ZTEST(netprobe, test_flight_second_begin_is_refused)
{
	struct netprobe_flight flight;

	netprobe_flight_reset(&flight);
	zassert_true(netprobe_flight_begin(&flight));
	/* FR-33: only one probe runs at a time; a second begin is refused
	 * while RUNNING.
	 */
	zassert_false(netprobe_flight_begin(&flight));
	zassert_equal(flight.state, NETPROBE_RUNNING);

	zassert_true(netprobe_flight_finish(&flight, NETPROBE_CONNECT_REFUSED));
	/* FR-32: each probe yields one result; a duplicate finish is refused. */
	zassert_false(netprobe_flight_finish(&flight, NETPROBE_OK));
	zassert_equal(flight.state, NETPROBE_DONE);
}

ZTEST(netprobe, test_flight_invalid_transitions)
{
	struct netprobe_flight flight;
	enum netprobe_reason reason = NETPROBE_OK;

	netprobe_flight_reset(&flight);
	zassert_false(netprobe_flight_finish(&flight, NETPROBE_CONNECT_TIMEOUT));
	zassert_false(netprobe_flight_take(&flight, &reason));
	zassert_equal(flight.state, NETPROBE_IDLE);
	zassert_equal(reason, NETPROBE_OK);

	zassert_true(netprobe_flight_begin(&flight));
	zassert_false(netprobe_flight_begin(&flight));
	zassert_false(netprobe_flight_take(&flight, &reason));
	zassert_equal(flight.state, NETPROBE_RUNNING);

	zassert_true(netprobe_flight_finish(&flight, NETPROBE_CONNECT_TIMEOUT));
	zassert_false(netprobe_flight_finish(&flight, NETPROBE_OK));
	zassert_equal(flight.state, NETPROBE_DONE);
	zassert_false(netprobe_flight_begin(&flight));
	zassert_true(netprobe_flight_take(&flight, &reason));
	zassert_equal(reason, NETPROBE_CONNECT_TIMEOUT);
	zassert_equal(flight.state, NETPROBE_IDLE);
}

ZTEST(netprobe, test_flight_begin_after_done_refused_until_take)
{
	struct netprobe_flight flight;
	enum netprobe_reason reason;

	netprobe_flight_reset(&flight);
	zassert_true(netprobe_flight_begin(&flight));
	zassert_true(netprobe_flight_finish(&flight, NETPROBE_NO_IP));
	/* FR-33: a pending result keeps the flight owned until the AT side
	 * takes it, so a new begin is refused.
	 */
	zassert_false(netprobe_flight_begin(&flight));
	zassert_false(netprobe_flight_finish(&flight, NETPROBE_OK));
	zassert_equal(flight.state, NETPROBE_DONE);

	zassert_true(netprobe_flight_take(&flight, &reason));
	zassert_equal(reason, NETPROBE_NO_IP);
	zassert_equal(flight.state, NETPROBE_IDLE);
	zassert_true(netprobe_flight_begin(&flight));
}

static struct k_sem done_sem;
static int done_calls;

static void probe_done(void)
{
	done_calls++;
	k_sem_give(&done_sem);
}

static void *netprobe_setup(void)
{
	k_sem_init(&done_sem, 0, 1);
	netprobe_set_done_callback(probe_done);
	netprobe_init();

	return NULL;
}

/* FR-31/FR-32: the real probe thread stores its result, signals the modem
 * callback, and returns the flight to IDLE. Without a Wi-Fi station on
 * native_sim, it finishes with NO_IP before any socket exists.
 */
ZTEST(netprobe, test_thread_result_signals_and_takes)
{
	enum netprobe_reason reason;

	zassert_false(netprobe_take_result(&reason));
	zassert_true(netprobe_start("1.1.1.1", 443));
	zassert_equal(k_sem_take(&done_sem, K_MSEC(2000)), 0,
		      "probe did not finish");
	zassert_true(netprobe_is_busy());
	zassert_false(netprobe_start("1.1.1.1", 443),
		      "pending result owns the flight");

	zassert_true(netprobe_take_result(&reason));
	zassert_equal(reason, NETPROBE_NO_IP);
	zassert_false(netprobe_is_busy());
	zassert_false(netprobe_take_result(&reason), "a result is taken once");

	/* FR-33: once the result is taken and the flight is IDLE, a later
	 * command may start a new probe.
	 */
	zassert_true(netprobe_start("1.1.1.1", 443));
	zassert_equal(k_sem_take(&done_sem, K_MSEC(2000)), 0,
		      "second probe did not finish");
	zassert_true(netprobe_take_result(&reason));
}

ZTEST(netprobe, test_start_null_or_empty_ip_rejected)
{
	enum netprobe_reason reason;

	zassert_false(netprobe_start(NULL, 80));
	zassert_false(netprobe_start("", 80));
	zassert_false(netprobe_is_busy());
	zassert_false(netprobe_take_result(&reason));
}

ZTEST(netprobe, test_repeated_init_is_idempotent)
{
	enum netprobe_reason reason;
	int done_before = done_calls;

	netprobe_init();
	netprobe_init();
	zassert_true(netprobe_start("1.1.1.1", 443));
	zassert_equal(k_sem_take(&done_sem, K_MSEC(2000)), 0,
		      "probe did not finish");

	/* NFR-05: repeated init is idempotent and preserves a pending result
	 * and its request semaphore.
	 */
	netprobe_init();
	zassert_true(netprobe_is_busy(),
		     "repeated init must keep the pending result");
	zassert_true(netprobe_take_result(&reason));
	zassert_equal(reason, NETPROBE_NO_IP);
	zassert_equal(done_calls, done_before + 1,
		      "exactly one probe thread must finish");
	zassert_false(netprobe_is_busy());
}

ZTEST(netprobe, test_connect_null_ip_rejected)
{
	zassert_equal(netprobe_connect(NULL, 443), NETPROBE_CONNECT_FAILED);
}

ZTEST_SUITE(netprobe, NULL, netprobe_setup, NULL, NULL, NULL);
