/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

/**
 * @file netprobe_flight.c
 * @brief Pure state machine for one in-flight reachability probe.
 */

#include "netprobe.h"

/* Reset a flight to IDLE with a CONNECT_FAILED result; NULL is ignored. */
void netprobe_flight_reset(struct netprobe_flight *f)
{
	if (f == NULL)
	{
		return;
	}

	f->state = NETPROBE_IDLE;
	f->result = NETPROBE_CONNECT_FAILED;
}

/* Begin a probe flight; succeeds only from IDLE. A RUNNING flight or an
 * untaken DONE result owns the flight until netprobe_flight_take().
 */
bool netprobe_flight_begin(struct netprobe_flight *f)
{
	if (f == NULL || f->state != NETPROBE_IDLE)
	{
		return false;
	}

	f->result = NETPROBE_CONNECT_FAILED;
	f->state = NETPROBE_RUNNING;

	return true;
}

/* Publish the result of a RUNNING flight. */
bool netprobe_flight_finish(struct netprobe_flight *f,
							enum netprobe_reason reason)
{
	if (f == NULL || f->state != NETPROBE_RUNNING)
	{
		return false;
	}

	f->result = reason;
	f->state = NETPROBE_DONE;

	return true;
}

/* Take a DONE result and return the flight to IDLE; never waits. */
bool netprobe_flight_take(struct netprobe_flight *f,
						  enum netprobe_reason *reason)
{
	if (f == NULL || f->state != NETPROBE_DONE)
	{
		return false;
	}

	if (reason != NULL)
	{
		*reason = f->result;
	}

	netprobe_flight_reset(f);

	return true;
}
