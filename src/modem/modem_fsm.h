/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

/**
 * @file modem_fsm.h
 * @brief Pure modem session state machine interface.
 */

#ifndef ESP_PPP_MODEM_FSM_H
#define ESP_PPP_MODEM_FSM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "at_parser.h"
#include "cred_store.h"

/** @brief Maximum number of actions produced by one FSM transition. */
#define MODEM_FSM_MAX_ACTIONS 3U

/** @brief AT response text literals. */
#define MODEM_RESPONSE_OK "OK"
#define MODEM_RESPONSE_ERROR "ERROR"
#define MODEM_RESPONSE_NO_CARRIER "NO CARRIER"
#define MODEM_RESPONSE_CONNECT "CONNECT"
#define MODEM_RESPONSE_IDENTIFICATION "esp_ppp"
#define MODEM_RESPONSE_JOIN_QUERY "+CWJAP:"
#define MODEM_RESPONSE_JOIN_FAIL "+CWJAP:FAIL,"
#define MODEM_RESPONSE_BUSY "BUSY"
#define MODEM_RESPONSE_NETTEST_OK "+NETTEST:OK"
#define MODEM_RESPONSE_NETTEST_FAIL "+NETTEST:FAIL,"
/** @brief Buffer size for generated AT query and response lines. */
#define MODEM_QUERY_MAX_LEN 32U
/** @brief Dotted-quad gateway plus terminator; "0.0.0.0" means no gateway. */
#define MODEM_FSM_GW_MAX_LEN (AT_PARSER_MAX_IP_LEN + 1U)

/** @brief Modem FSM states. */
enum modem_fsm_state
{
	MODEM_FSM_COMMAND = 0, /**< AT command mode. */
	MODEM_FSM_JOINING, /**< Wi-Fi join in progress. */
	MODEM_FSM_DATA, /**< PPP data mode. */
};

/** @brief Modem FSM events. */
enum modem_fsm_event
{
	MODEM_EVENT_JOIN_OK = 0, /**< Wi-Fi join succeeded. */
	MODEM_EVENT_JOIN_FAIL, /**< Wi-Fi join failed. */
	MODEM_EVENT_CONNECT_DONE, /**< PPP startup completed. */
	MODEM_EVENT_PHASE_DEAD, /**< PPP link entered PHASE_DEAD. */
};

/** @brief Reason for the most recent join outcome. */
enum modem_join_reason
{
	MODEM_JOIN_REASON_NONE = 0, /**< No failure reason. */
	MODEM_JOIN_REASON_TIMEOUT, /**< Driver timeout or deadline expired before association. */
	MODEM_JOIN_REASON_BUSY, /**< Command rejected with BUSY during a join. */
	MODEM_JOIN_REASON_ASSOC, /**< Association failed. */
	MODEM_JOIN_REASON_DHCP, /**< Associated but no IPv4 address by the deadline. */
};

/** @brief Modem action types emitted by the FSM. */
enum modem_action_type
{
	MODEM_ACTION_SEND = 0, /**< Emit a response line. */
	MODEM_ACTION_JOIN, /**< Start or replace a Wi-Fi join. */
	MODEM_ACTION_START_PPP, /**< Bring up PPP. */
	MODEM_ACTION_RECLAIM_UART, /**< Reclaim the UART after a PPP session. */
	MODEM_ACTION_STORE_CREDENTIALS, /**< Persist the joined pair. */
	MODEM_ACTION_NETTEST, /**< Start a reachability probe. */
};

/** @brief One action emitted by an FSM transition. */
struct modem_action
{
	enum modem_action_type type; /**< Action type. */
	const char *text; /**< Response text; the UART layer appends CRLF. */
	const char *ssid; /**< SSID pointer owned by the FSM. */
	const char *psk; /**< PSK pointer owned by the FSM. */
	const char *nettest_ip; /**< NETTEST dotted quad valid during run_actions(). */
	uint16_t nettest_port; /**< NETTEST TCP port. */
};

/** @brief Actions emitted by one FSM transition. */
struct modem_fsm_output
{
	size_t count; /**< Number of populated actions. */
	struct modem_action actions[MODEM_FSM_MAX_ACTIONS]; /**< Action array. */
};

/** @brief Input state supplied to an FSM transition. */
struct modem_fsm_world
{
	bool wifi_up; /**< Wi-Fi interface is up. */
	bool wifi_joining; /**< Wi-Fi join is in progress. */
	/** AT+CWJAP? association status (station associated with an AP). */
	bool wifi_associated;
	bool wifi_ip_up; /**< AT+CWJAP? IPv4 status (interface has an address). */
	/** AT+CWJAP? gateway in dotted-quad form; empty means no gateway and
	 * is reported as "0.0.0.0".
	 */
	char wifi_gw[MODEM_FSM_GW_MAX_LEN];
	/** True while a probe is RUNNING or its DONE result is pending; the
	 * next AT+NETTEST, ATD, or AT+CWJAP receives BUSY.
	 */
	bool nettest_running;
	struct modem_cred_store stored; /**< Current stored-credential snapshot. */
};

/** @brief Mutable modem FSM state. */
struct modem_fsm
{
	enum modem_fsm_state state; /**< Current state. */
	bool echo; /**< AT command echo enabled. */
	bool pending_store; /**< Persist pending credentials on join success. */
	bool quiet_join; /**< Boot join suppresses unsolicited responses. */
	enum modem_join_reason join_reason; /**< Last join failure reason. */
	/** JOINING deadline in monotonic milliseconds; 0 means not armed. */
	int64_t join_deadline_ms;
	char pending_ssid[AT_PARSER_MAX_SSID_LEN + 1U]; /**< Pending SSID. */
	char pending_psk[AT_PARSER_MAX_PSK_LEN + 1U]; /**< Pending PSK. */
	char query[MODEM_QUERY_MAX_LEN]; /**< Scratch buffer for replies. */
};

/**
 * @brief Reset the FSM to COMMAND mode with echo enabled.
 *
 * @param fsm FSM instance.
 */
void modem_fsm_init(struct modem_fsm *fsm);

/**
 * @brief Process one parsed AT command.
 *
 * Clears @p output, then applies the command and writes the resulting actions
 * and response lines.
 *
 * @param fsm FSM instance.
 * @param command Parsed AT command.
 * @param world Current Wi-Fi, probe, and stored-credential inputs.
 * @param output Output actions for the caller to execute.
 */
void modem_fsm_command(struct modem_fsm *fsm,
					   const struct at_command *command,
					   const struct modem_fsm_world *world,
					   struct modem_fsm_output *output);

/**
 * @brief Process one modem event.
 *
 * @param fsm FSM instance.
 * @param event Event to apply.
 * @param output Output actions for the caller to execute.
 */
void modem_fsm_event(struct modem_fsm *fsm, enum modem_fsm_event event,
					 struct modem_fsm_output *output);

/**
 * @brief Start a quiet boot join with the stored credentials.
 *
 * Emits a join action only when the FSM is in COMMAND, Wi-Fi is not already
 * up or joining, and stored credentials are present. The result arrives via
 * MODEM_EVENT_JOIN_OK or MODEM_EVENT_JOIN_FAIL and suppresses unsolicited
 * OK/ERROR replies until a user command coalesces with the join.
 *
 * @param fsm FSM instance.
 * @param world Current Wi-Fi and credential inputs.
 * @param output Output actions for the caller to execute.
 */
void modem_fsm_boot_join(struct modem_fsm *fsm,
						 const struct modem_fsm_world *world,
						 struct modem_fsm_output *output);

/**
 * @brief Get the current FSM state.
 *
 * @param fsm FSM instance, or NULL.
 * @return Current state, or MODEM_FSM_COMMAND when @p fsm is NULL.
 */
enum modem_fsm_state modem_fsm_state(const struct modem_fsm *fsm);

/**
 * @brief Check whether AT command echo is enabled.
 *
 * @param fsm FSM instance, or NULL.
 * @return True when echo is enabled, false otherwise.
 */
bool modem_fsm_echo_enabled(const struct modem_fsm *fsm);

/**
 * @brief Arm the JOINING deadline.
 *
 * @param fsm FSM instance.
 * @param now_ms Current monotonic time in milliseconds.
 * @param timeout_ms Timeout interval in milliseconds.
 */
void modem_fsm_join_deadline_arm(struct modem_fsm *fsm, int64_t now_ms,
								 uint32_t timeout_ms);

/**
 * @brief Get the time remaining in JOINING.
 *
 * @param fsm FSM instance.
 * @param now_ms Current monotonic time in milliseconds.
 * @return Milliseconds remaining, 0 when the deadline has expired, or a
 * negative value when no deadline is armed.
 */
int32_t modem_fsm_join_deadline_left(const struct modem_fsm *fsm,
									 int64_t now_ms);

/**
 * @brief Check whether the JOINING deadline has passed.
 *
 * @param fsm FSM instance.
 * @param now_ms Current monotonic time in milliseconds.
 * @return True when the FSM is in JOINING with an armed deadline at or before
 * @p now_ms, false otherwise.
 */
bool modem_fsm_join_deadline_passed(const struct modem_fsm *fsm,
									int64_t now_ms);

/**
 * @brief End a failed join and return to COMMAND mode.
 *
 * Emits `+CWJAP:FAIL,<stage>` followed by `ERROR` unless this is a quiet boot
 * join. Does nothing when the FSM is not in JOINING.
 *
 * @param fsm FSM instance.
 * @param reason Failure stage.
 * @param output Output actions for the caller to execute.
 */
void modem_fsm_join_failed(struct modem_fsm *fsm, enum modem_join_reason reason,
						   struct modem_fsm_output *output);

/**
 * @brief Process a reachability probe result.
 *
 * Emits `+NETTEST:OK` followed by `OK`, or `+NETTEST:FAIL,<reason>` followed
 * by `ERROR`. Results received outside COMMAND mode are dropped.
 *
 * @param fsm FSM instance.
 * @param ok True when the probe connected successfully.
 * @param reason Wire reason text when @p ok is false; NULL falls back to
 * CONNECT_FAILED.
 * @param output Output actions for the caller to execute.
 */
void modem_fsm_nettest_done(struct modem_fsm *fsm, bool ok, const char *reason,
							struct modem_fsm_output *output);

/**
 * @brief Get the wire text for the last join failure reason.
 *
 * @param fsm FSM instance, or NULL.
 * @return Lowercase stage name (`timeout`, `assoc`, `dhcp`, `busy`, or `none`).
 */
const char *modem_fsm_join_reason_str(const struct modem_fsm *fsm);

#endif
