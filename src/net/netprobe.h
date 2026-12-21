/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

/**
 * @file netprobe.h
 * @brief Bounded AT+NETTEST reachability probe interface.
 */

#ifndef ESP_PPP_NETPROBE_H
#define ESP_PPP_NETPROBE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/** @brief AT+NETTEST bound: one TCP connect over Wi-Fi in at most 3 s. */
#define NETPROBE_BOUND_MS 3000

/** @brief Reason for a network probe result. */
enum netprobe_reason
{
	NETPROBE_OK = 0,		  /**< TCP connect succeeded. */
	NETPROBE_NO_IP,			  /**< Wi-Fi interface has no IPv4 address. */
	NETPROBE_NO_GATEWAY,	  /**< Wi-Fi interface has no default gateway. */
	NETPROBE_CONNECT_TIMEOUT, /**< TCP connect timed out. */
	NETPROBE_CONNECT_REFUSED, /**< TCP connect was refused. */
	NETPROBE_CONNECT_FAILED,  /**< Other connect failure. */
};

/**
 * @brief Get the wire text for a probe failure reason.
 *
 * @param reason Probe result reason.
 * @return Stable uppercase reason text, never NULL.
 */
const char *netprobe_reason_str(enum netprobe_reason reason);

/**
 * @brief Map a socket errno to a probe reason.
 *
 * Pure, so it is host-tested without a network.
 *
 * @param err Errno value, or 0 for success.
 * @return Corresponding probe reason.
 */
enum netprobe_reason netprobe_reason_from_errno(int err);

/**
 * @brief Probe one IPv4 target with a bounded TCP connect.
 *
 * Blocking; runs on the probe thread. Checks interface IPv4 and gateway
 * readiness first, then performs a non-blocking connect bounded by
 * NETPROBE_BOUND_MS. Touches no PPP state or NAT code.
 *
 * @param ip Target IPv4 address in dotted-quad text.
 * @param port Target TCP port.
 * @return Probe result reason.
 */
enum netprobe_reason netprobe_connect(const char *ip, uint16_t port);

/** @brief State of one probe flight. */
enum netprobe_state
{
	NETPROBE_IDLE = 0, /**< No probe in flight. */
	NETPROBE_RUNNING,  /**< Probe thread is connecting. */
	NETPROBE_DONE,	   /**< Result is ready to take. */
};

/** @brief Pure in-flight state of one probe.
 *
 * Holds no thread, lock, or socket: the probe module wraps one instance with
 * a mutex, and host tests drive it directly with a fake probe that completes
 * later.
 */
struct netprobe_flight
{
	enum netprobe_state state;	 /**< Current flight state. */
	enum netprobe_reason result; /**< Result available when DONE. */
};

/**
 * @brief Reset a flight to IDLE with a CONNECT_FAILED result.
 *
 * @param flight Flight to reset; NULL is ignored.
 */
void netprobe_flight_reset(struct netprobe_flight *flight);

/**
 * @brief Start a probe flight.
 *
 * Fails unless the flight is IDLE: a RUNNING probe or an untaken DONE result
 * owns the flight until netprobe_flight_take().
 *
 * @param flight Flight to begin.
 * @return True when the flight started, false otherwise.
 */
bool netprobe_flight_begin(struct netprobe_flight *flight);

/**
 * @brief Publish the result of a RUNNING flight.
 *
 * @param flight Flight to finish.
 * @param reason Result to store.
 * @return True when the flight was RUNNING, false otherwise.
 */
bool netprobe_flight_finish(struct netprobe_flight *flight,
							enum netprobe_reason reason);

/**
 * @brief Take a DONE result and return the flight to IDLE.
 *
 * @param flight Flight to take from.
 * @param reason Receives the result when non-NULL.
 * @return True when a DONE result was taken, false otherwise; never waits.
 */
bool netprobe_flight_take(struct netprobe_flight *flight,
						  enum netprobe_reason *reason);

/**
 * @brief Completion callback invoked on the probe thread.
 *
 * Runs after a result is published in the slot. The modem side posts its own
 * event here, as it does for the PPP PHASE_DEAD callback.
 */
typedef void (*netprobe_done_cb_t)(void);

/**
 * @brief Start the probe thread and initialize probe state.
 *
 * Idempotent.
 */
void netprobe_init(void);

/**
 * @brief Register the modem-side completion signal.
 *
 * Call before netprobe_start().
 *
 * @param callback Callback to invoke on the probe thread, or NULL.
 */
void netprobe_set_done_callback(netprobe_done_cb_t callback);

/**
 * @brief Hand one target to the probe thread and return immediately.
 *
 * Copies @p ip into the request slot. The result arrives via the done
 * callback and netprobe_take_result(). A probe is in flight while RUNNING or
 * while a DONE result has not been taken.
 *
 * @param ip NUL-terminated IPv4 dotted-quad target.
 * @param port Target TCP port.
 * @return True when the probe started, false when one is already in flight
 * or @p ip is NULL/empty.
 */
bool netprobe_start(const char *ip, uint16_t port);

/**
 * @brief Check whether a probe owns the flight.
 *
 * True while a probe is RUNNING or its DONE result has not been taken. The
 * modem FSM uses this to answer BUSY.
 *
 * @return True when busy, false when IDLE.
 */
bool netprobe_is_busy(void);

/**
 * @brief Take a finished result and return the flight to IDLE.
 *
 * @param reason Receives the result when non-NULL.
 * @return True when a result was taken, false when nothing is ready.
 */
bool netprobe_take_result(enum netprobe_reason *reason);

#endif
