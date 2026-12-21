/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

/**
 * @file modem_fsm.c
 * @brief Pure modem session state machine implementation.
 */

#include "modem_fsm.h"

#include <string.h>

#include <zephyr/sys/printk.h>

#include "str_util.h"

/**
 * @brief Append one zeroed action to the FSM output.
 *
 * @param output Output action list.
 * @param type Action type to assign.
 * @return Pointer to the appended action, or NULL when the list is full.
 */
static struct modem_action *add_action(struct modem_fsm_output *output,
									   enum modem_action_type type)
{
	struct modem_action *action;

	if (output->count >= MODEM_FSM_MAX_ACTIONS)
	{
		return NULL;
	}

	action = &output->actions[output->count++];
	memset(action, 0, sizeof(*action));
	action->type = type;

	return action;
}

/**
 * @brief Append a response-emitting action.
 *
 * @param output Output action list.
 * @param text Response text; not copied.
 */
static void add_send(struct modem_fsm_output *output, const char *text)
{
	struct modem_action *action = add_action(output, MODEM_ACTION_SEND);

	if (action != NULL)
	{
		action->text = text;
	}
}

/**
 * @brief Append the AT+CWJAP? status response and OK.
 *
 * Emits one line with three comma-separated fields: association state (0/1),
 * IPv4 address availability (0/1), and the Wi-Fi gateway in dotted-quad form
 * ("0.0.0.0" when none), followed by a separate "OK" response.
 *
 * @param fsm FSM instance providing the reply scratch buffer.
 * @param world Current association, IPv4, and gateway state.
 * @param output Output action list.
 */
static void add_join_query(struct modem_fsm *fsm,
						   const struct modem_fsm_world *world,
						   struct modem_fsm_output *output)
{
	const char *gw = world->wifi_gw[0] != '\0' ? world->wifi_gw : "0.0.0.0";

	(void)snprintk(fsm->query, sizeof(fsm->query), "%s%u,%u,%s",
				   MODEM_RESPONSE_JOIN_QUERY,
				   world->wifi_associated ? 1U : 0U,
				   world->wifi_ip_up ? 1U : 0U,
				   gw);
	add_send(output, fsm->query);
	add_send(output, MODEM_RESPONSE_OK);
}

/**
 * @brief Clear the pending credential-store intent.
 *
 * Keeps pending_ssid/pending_psk valid because an emitted STORE_CREDENTIALS
 * action still references them until the caller executes it.
 *
 * @param fsm FSM instance.
 */
static void clear_pending(struct modem_fsm *fsm)
{
	fsm->pending_store = false;
}

/**
 * @brief Check whether credentials match the join currently in progress.
 *
 * Uses the FSM's pending pair while JOINING with a non-empty pending SSID;
 * otherwise falls back to the stored pair when the Wi-Fi layer reports a join
 * in progress. Used to coalesce duplicate AT+CWJAP requests.
 *
 * @param fsm FSM instance.
 * @param world Current Wi-Fi and stored-credential state.
 * @param ssid Effective SSID to compare.
 * @param psk Effective PSK to compare.
 * @return True when @p ssid and @p psk match the active join pair.
 */
static bool join_matches_pending(const struct modem_fsm *fsm,
								 const struct modem_fsm_world *world,
								 const char *ssid, const char *psk)
{
	const char *active_ssid = NULL;
	const char *active_psk = NULL;

	if (fsm->state == MODEM_FSM_JOINING &&
		fsm->pending_ssid[0] != '\0')
	{
		active_ssid = fsm->pending_ssid;
		active_psk = fsm->pending_psk;
	}
	else if (world->wifi_joining && world->stored.present &&
			 world->stored.ssid[0] != '\0')
	{
		/* Matching stored credentials while a join is in progress. */
		active_ssid = world->stored.ssid;
		active_psk = world->stored.psk;
	}

	return active_ssid != NULL && strcmp(ssid, active_ssid) == 0 &&
		   strcmp(psk, active_psk) == 0;
}

/**
 * @brief Resolve and apply an AT+CWJAP join request.
 *
 * Accepts matching credentials without a new join when Wi-Fi is already up,
 * coalesces duplicate requests during an active join, and otherwise emits a
 * JOIN action that replaces the pending pair.
 *
 * @param fsm FSM instance.
 * @param command Parsed JOIN command.
 * @param world Current Wi-Fi and stored-credential state.
 * @param output Output action list.
 */
static void handle_join(struct modem_fsm *fsm,
						const struct at_command *command,
						const struct modem_fsm_world *world,
						struct modem_fsm_output *output)
{
	bool have_stored = world->stored.present && world->stored.ssid[0] != '\0';
	const char *ssid = command->ssid_len > 0U
						   ? command->ssid
						   : (have_stored ? world->stored.ssid : NULL);
	const char *psk;
	bool matches;
	bool join_in_progress;
	struct modem_action *action;

	/* Empty SSID with a PSK is not a stored-credential request. */
	if (command->ssid_len == 0U && command->psk_len != 0U)
	{
		add_send(output, MODEM_RESPONSE_ERROR);
		return;
	}

	/* Empty arguments and no stored credentials: command failure. */
	if (ssid == NULL || ssid[0] == '\0')
	{
		add_send(output, MODEM_RESPONSE_ERROR);
		return;
	}

	if (command->ssid_len > 0U)
	{
		psk = command->psk; /* Empty PSK selects an open network. */
	}
	else
	{
		psk = command->psk_len > 0U
				  ? command->psk
				  : (have_stored ? world->stored.psk : "");
	}

	matches = have_stored && strcmp(ssid, world->stored.ssid) == 0 &&
			  strcmp(psk, world->stored.psk) == 0;

	/* Same credentials, Wi-Fi already up: accept without a join. */
	if (matches && world->wifi_up)
	{
		add_send(output, MODEM_RESPONSE_OK);
		return;
	}

	join_in_progress = fsm->state == MODEM_FSM_JOINING ||
					   world->wifi_joining;

	/* Duplicate effective credentials during a join coalesce
	 * (docs/05-interface-specification.md): send no immediate reply and
	 * preserve the original pending_store intent. A user command that
	 * coalesces into a quiet boot join is owed that one eventual reply.
	 */
	if (join_in_progress &&
		join_matches_pending(fsm, world, ssid, psk))
	{
		fsm->quiet_join = false;
		fsm->state = MODEM_FSM_JOINING;
		return;
	}

	/* A differing command during a join replaces the pending pair and
	 * emits a join action (disconnect/rejoin).
	 */
	str_util_copy(fsm->pending_ssid, sizeof(fsm->pending_ssid), ssid);
	str_util_copy(fsm->pending_psk, sizeof(fsm->pending_psk), psk);
	fsm->pending_store = command->ssid_len > 0U && !matches;
	fsm->state = MODEM_FSM_JOINING;

	action = add_action(output, MODEM_ACTION_JOIN);
	if (action != NULL)
	{
		action->ssid = fsm->pending_ssid;
		action->psk = fsm->pending_psk;
	}
}

/**
 * @brief Process an AT+NETTEST request.
 *
 * Answers BUSY while a probe owns the flight, answers
 * `+NETTEST:FAIL,BAD_ARGS` then ERROR for invalid arguments, and otherwise
 * emits a probe action. A running probe takes precedence over bad arguments.
 *
 * @param command Parsed NETTEST command.
 * @param world Current probe and session state.
 * @param output Output action list.
 */
static void handle_nettest(const struct at_command *command,
						   const struct modem_fsm_world *world,
						   struct modem_fsm_output *output)
{
	struct modem_action *action;

	/* One probe at a time: answer BUSY so the host can distinguish a busy
	 * probe from a probe failure. BUSY takes precedence over BAD_ARGS
	 * because a running probe owns the AT+NETTEST command.
	 */
	if (world->nettest_running)
	{
		add_send(output, MODEM_RESPONSE_BUSY);
		return;
	}

	if (!command->nettest_valid)
	{
		add_send(output, MODEM_RESPONSE_NETTEST_FAIL "BAD_ARGS");
		add_send(output, MODEM_RESPONSE_ERROR);
		return;
	}

	action = add_action(output, MODEM_ACTION_NETTEST);
	if (action != NULL)
	{
		action->nettest_ip = command->nettest_ip;
		action->nettest_port = command->nettest_port;
	}
}

/* Initialize the FSM to COMMAND mode with echo enabled. */
void modem_fsm_init(struct modem_fsm *fsm)
{
	if (fsm == NULL)
	{
		return;
	}

	memset(fsm, 0, sizeof(*fsm));
	fsm->state = MODEM_FSM_COMMAND;
	fsm->echo = true;
}

/* Apply one parsed AT command to the FSM. Clears output before processing.
 * In DATA mode commands are ignored. In JOINING mode the query answers, dial
 * returns NO CARRIER, join requests coalesce or replace the join, and other
 * commands answer BUSY. In COMMAND mode a running probe blocks dial and join
 * with BUSY; other commands follow the AT contract.
 */
void modem_fsm_command(struct modem_fsm *fsm,
					   const struct at_command *command,
					   const struct modem_fsm_world *world,
					   struct modem_fsm_output *output)
{
	if (fsm == NULL || command == NULL || world == NULL || output == NULL)
	{
		return;
	}

	memset(output, 0, sizeof(*output));

	/* In DATA mode the line is PPP payload, not an AT command; this also
	 * makes ATH in DATA a no-op because there is no +++ escape.
	 */
	if (fsm->state == MODEM_FSM_DATA)
	{
		return;
	}

	/* While joining, dial has no carrier yet and other commands fail; the
	 * query must still answer so the host can inspect a stalled join.
	 */
	if (fsm->state == MODEM_FSM_JOINING)
	{
		if (command->type == AT_COMMAND_JOIN_QUERY)
		{
			add_join_query(fsm, world, output);
			return;
		}

		if (command->type == AT_COMMAND_DIAL)
		{
			add_send(output, MODEM_RESPONSE_NO_CARRIER);
			return;
		}

		/* AT+CWJAP during a join coalesces matching credentials and
		 * otherwise replaces the join. Other commands answer BUSY;
		 * query and dial were handled above.
		 */
		if (command->type == AT_COMMAND_JOIN)
		{
			handle_join(fsm, command, world, output);
			return;
		}

		/* Busy rejection uses its own answer so the host cannot mistake it
		 * for a join failure.
		 */
		fsm->join_reason = MODEM_JOIN_REASON_BUSY;
		add_send(output, MODEM_RESPONSE_BUSY);
		return;
	}

	/* An AT+NETTEST probe owns the Wi-Fi link. A dial would start PPP and a
	 * join would change the interface under the probe socket, so both
	 * answer BUSY before any action. The state stays COMMAND, so the probe
	 * result still has a line to reach (docs/05-interface-specification.md).
	 */
	if (world->nettest_running &&
		(command->type == AT_COMMAND_DIAL ||
		 command->type == AT_COMMAND_JOIN))
	{
		add_send(output, MODEM_RESPONSE_BUSY);
		return;
	}

	switch (command->type)
	{
	case AT_COMMAND_AT:
		add_send(output, MODEM_RESPONSE_OK);
		break;
	case AT_COMMAND_ECHO_OFF:
		fsm->echo = false;
		add_send(output, MODEM_RESPONSE_OK);
		break;
	case AT_COMMAND_ECHO_ON:
		fsm->echo = true;
		add_send(output, MODEM_RESPONSE_OK);
		break;
	case AT_COMMAND_INFO:
		add_send(output, MODEM_RESPONSE_IDENTIFICATION);
		add_send(output, MODEM_RESPONSE_OK);
		break;
	case AT_COMMAND_RESET:
		fsm->echo = true;
		add_send(output, MODEM_RESPONSE_OK);
		break;
	case AT_COMMAND_JOIN:
		handle_join(fsm, command, world, output);
		break;
	case AT_COMMAND_JOIN_QUERY:
		add_join_query(fsm, world, output);
		break;
	case AT_COMMAND_DIAL:
		if (world->wifi_up)
		{
			(void)add_action(output, MODEM_ACTION_START_PPP);
		}
		else
		{
			add_send(output, MODEM_RESPONSE_NO_CARRIER);
		}
		break;
	case AT_COMMAND_HANGUP:
		add_send(output, MODEM_RESPONSE_OK);
		break;
	case AT_COMMAND_NETTEST:
		handle_nettest(command, world, output);
		break;
	case AT_COMMAND_NONE:
	default:
		add_send(output, MODEM_RESPONSE_ERROR);
		break;
	}
}

/* Apply one modem event to the FSM. */
void modem_fsm_event(struct modem_fsm *fsm, enum modem_fsm_event event,
					 struct modem_fsm_output *output)
{
	struct modem_action *action;

	if (fsm == NULL || output == NULL)
	{
		return;
	}

	memset(output, 0, sizeof(*output));

	switch (event)
	{
	case MODEM_EVENT_JOIN_OK:
		if (fsm->state != MODEM_FSM_JOINING)
		{
			return;
		}

		/* Persistence is best effort and runs only after a successful
		 * join; even a failed save still completes the join with OK.
		 */
		if (fsm->pending_store)
		{
			action = add_action(output, MODEM_ACTION_STORE_CREDENTIALS);
			if (action != NULL)
			{
				action->ssid = fsm->pending_ssid;
				action->psk = fsm->pending_psk;
			}
		}

		if (!fsm->quiet_join)
		{
			add_send(output, MODEM_RESPONSE_OK);
		}

		fsm->quiet_join = false;
		fsm->join_reason = MODEM_JOIN_REASON_NONE;
		fsm->join_deadline_ms = 0;
		fsm->state = MODEM_FSM_COMMAND;
		clear_pending(fsm);
		break;
	case MODEM_EVENT_JOIN_FAIL:
		/* This event carries no failure stage; report association. */
		modem_fsm_join_failed(fsm, MODEM_JOIN_REASON_ASSOC, output);
		break;
	case MODEM_EVENT_CONNECT_DONE:
		if (fsm->state == MODEM_FSM_COMMAND)
		{
			fsm->state = MODEM_FSM_DATA;
		}
		break;
	case MODEM_EVENT_PHASE_DEAD:
		if (fsm->state != MODEM_FSM_DATA)
		{
			return;
		}

		(void)add_action(output, MODEM_ACTION_RECLAIM_UART);
		add_send(output, MODEM_RESPONSE_NO_CARRIER);
		fsm->state = MODEM_FSM_COMMAND;
		break;
	default:
		break;
	}
}

/* Start a quiet join with the stored credentials. Emits a join action only
 * from COMMAND when Wi-Fi is neither up nor joining and stored credentials are
 * present. The result arrives as MODEM_EVENT_JOIN_OK or MODEM_EVENT_JOIN_FAIL
 * and suppresses unsolicited replies until a user command coalesces with the
 * join.
 */
void modem_fsm_boot_join(struct modem_fsm *fsm,
						 const struct modem_fsm_world *world,
						 struct modem_fsm_output *output)
{
	struct modem_action *action;

	if (fsm == NULL || world == NULL || output == NULL)
	{
		return;
	}

	memset(output, 0, sizeof(*output));

	if (fsm->state != MODEM_FSM_COMMAND || world->wifi_up ||
		world->wifi_joining || !world->stored.present ||
		world->stored.ssid[0] == '\0')
	{
		return;
	}

	str_util_copy(fsm->pending_ssid, sizeof(fsm->pending_ssid),
				  world->stored.ssid);
	str_util_copy(fsm->pending_psk, sizeof(fsm->pending_psk),
				  world->stored.psk);
	/* Boot joins use stored credentials, so nothing new is stored. */
	fsm->pending_store = false;
	fsm->quiet_join = true;
	fsm->state = MODEM_FSM_JOINING;

	action = add_action(output, MODEM_ACTION_JOIN);
	if (action != NULL)
	{
		action->ssid = fsm->pending_ssid;
		action->psk = fsm->pending_psk;
	}
}

/* Get the current FSM state; NULL reports MODEM_FSM_COMMAND. */
enum modem_fsm_state modem_fsm_state(const struct modem_fsm *fsm)
{
	return fsm != NULL ? fsm->state : MODEM_FSM_COMMAND;
}

/* Check whether AT command echo is enabled. */
bool modem_fsm_echo_enabled(const struct modem_fsm *fsm)
{
	return fsm != NULL && fsm->echo;
}

/* Arm the JOINING deadline and clear the last join reason. */
void modem_fsm_join_deadline_arm(struct modem_fsm *fsm, int64_t now_ms,
								 uint32_t timeout_ms)
{
	if (fsm == NULL)
	{
		return;
	}

	fsm->join_reason = MODEM_JOIN_REASON_NONE;
	fsm->join_deadline_ms = now_ms + (int64_t)timeout_ms;
}

/* Get the time remaining in JOINING; returns 0 when the deadline has expired
 * and a negative value when no deadline is armed.
 */
int32_t modem_fsm_join_deadline_left(const struct modem_fsm *fsm,
									 int64_t now_ms)
{
	int64_t left;

	if (fsm == NULL || fsm->state != MODEM_FSM_JOINING ||
		fsm->join_deadline_ms == 0)
	{
		return -1;
	}

	left = fsm->join_deadline_ms - now_ms;

	return left > 0 ? (int32_t)left : 0;
}

/* Check whether the JOINING deadline has passed. */
bool modem_fsm_join_deadline_passed(const struct modem_fsm *fsm,
									int64_t now_ms)
{
	if (fsm == NULL || fsm->state != MODEM_FSM_JOINING ||
		fsm->join_deadline_ms == 0)
	{
		return false;
	}

	return now_ms >= fsm->join_deadline_ms;
}

/* End a failed join and return to COMMAND mode. Emits +CWJAP:FAIL,<stage>
 * followed by ERROR unless this is a quiet boot join; does nothing when the FSM
 * is not in JOINING.
 */
void modem_fsm_join_failed(struct modem_fsm *fsm, enum modem_join_reason reason,
						   struct modem_fsm_output *output)
{
	if (fsm == NULL || output == NULL)
	{
		return;
	}

	memset(output, 0, sizeof(*output));

	if (fsm->state != MODEM_FSM_JOINING)
	{
		return;
	}

	fsm->join_reason = reason;
	fsm->join_deadline_ms = 0;
	fsm->state = MODEM_FSM_COMMAND;

	if (!fsm->quiet_join)
	{
		/* Include the stage on the wire so the host can distinguish
		 * timeout, association, and DHCP failures.
		 */
		(void)snprintk(fsm->query, sizeof(fsm->query), "%s%s",
					   MODEM_RESPONSE_JOIN_FAIL,
					   modem_fsm_join_reason_str(fsm));
		add_send(output, fsm->query);
		add_send(output, MODEM_RESPONSE_ERROR);
	}

	fsm->quiet_join = false;
	clear_pending(fsm);
}

/* Emit the reply for a finished reachability probe. Sends +NETTEST:OK then OK,
 * or +NETTEST:FAIL,<reason> then ERROR; results received outside COMMAND mode
 * are dropped.
 */
void modem_fsm_nettest_done(struct modem_fsm *fsm, bool ok, const char *reason,
							struct modem_fsm_output *output)
{
	if (fsm == NULL || output == NULL)
	{
		return;
	}

	memset(output, 0, sizeof(*output));

	/* The probe runs without leaving COMMAND, so the replies must not
	 * reach another state: a join or a PPP payload owns the line then.
	 */
	if (fsm->state != MODEM_FSM_COMMAND)
	{
		return;
	}

	if (ok)
	{
		add_send(output, MODEM_RESPONSE_NETTEST_OK);
		add_send(output, MODEM_RESPONSE_OK);
	}
	else
	{
		(void)snprintk(fsm->query, sizeof(fsm->query), "%s%s",
					   MODEM_RESPONSE_NETTEST_FAIL,
					   reason != NULL ? reason : "CONNECT_FAILED");
		add_send(output, fsm->query);
		add_send(output, MODEM_RESPONSE_ERROR);
	}
}

/* Get the wire text for the last join failure reason; NULL reports none. */
const char *modem_fsm_join_reason_str(const struct modem_fsm *fsm)
{
	if (fsm == NULL)
	{
		return "none";
	}

	switch (fsm->join_reason)
	{
	case MODEM_JOIN_REASON_TIMEOUT:
		return "timeout";
	case MODEM_JOIN_REASON_ASSOC:
		return "assoc";
	case MODEM_JOIN_REASON_DHCP:
		return "dhcp";
	case MODEM_JOIN_REASON_BUSY:
		return "busy";
	case MODEM_JOIN_REASON_NONE:
	default:
		return "none";
	}
}
