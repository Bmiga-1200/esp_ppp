/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

/*
 * Pure modem FSM unit suite (VS-UT-04).
 *
 * Covers AT command handling, echo and reset, credential resolution and
 * duplicate join coalescing (FR-10 to FR-18, FR-21, FR-22), dial and teardown
 * transitions (FR-36), and probe gating (FR-30 to FR-33) through emitted
 * actions and response text.
 */

#include <string.h>

#include <zephyr/ztest.h>

#include "../../../../src/modem/modem_fsm.h"

static void copy_str(char *dst, size_t size, const char *src)
{
	size_t len = strlen(src);

	zassert_true(len < size, "string too long for test buffer");
	memcpy(dst, src, len + 1U);
}

static void store_set(struct modem_cred_store *store, const char *ssid,
		      const char *psk)
{
	memset(store, 0, sizeof(*store));
	store->present = true;
	copy_str(store->ssid, sizeof(store->ssid), ssid);
	copy_str(store->psk, sizeof(store->psk), psk);
}

static void make_world(struct modem_fsm_world *world, bool wifi_up,
		       bool wifi_joining, const struct modem_cred_store *store)
{
	memset(world, 0, sizeof(*world));
	world->wifi_up = wifi_up;
	world->wifi_joining = wifi_joining;
	if (store != NULL) {
		world->stored = *store;
	}
}

static struct at_command make_command(enum at_command_type type)
{
	struct at_command command;

	memset(&command, 0, sizeof(command));
	command.type = type;

	return command;
}

static struct at_command make_join(const char *ssid, const char *psk)
{
	struct at_command command = make_command(AT_COMMAND_JOIN);

	if (ssid != NULL && ssid[0] != '\0') {
		command.ssid_len = strlen(ssid);
		copy_str(command.ssid, sizeof(command.ssid), ssid);
	}

	if (psk != NULL && psk[0] != '\0') {
		command.psk_len = strlen(psk);
		copy_str(command.psk, sizeof(command.psk), psk);
	}

	return command;
}

static void expect_send(const struct modem_fsm_output *output,
			const char *text)
{
	zassert_equal(output->count, 1U);
	zassert_equal(output->actions[0].type, MODEM_ACTION_SEND);
	zassert_str_equal(output->actions[0].text, text);
}

/* FR-13: a failed join emits +CWJAP:FAIL,<stage> before ERROR. */
static void expect_fail(const struct modem_fsm_output *output,
			const char *stage)
{
	char text[32];

	strcpy(text, MODEM_RESPONSE_JOIN_FAIL);
	strcat(text, stage);

	zassert_equal(output->count, 2U);
	zassert_equal(output->actions[0].type, MODEM_ACTION_SEND);
	zassert_str_equal(output->actions[0].text, text);
	zassert_equal(output->actions[1].type, MODEM_ACTION_SEND);
	zassert_str_equal(output->actions[1].text, MODEM_RESPONSE_ERROR);
}

static void expect_join(const struct modem_fsm_output *output,
			const char *ssid, const char *psk)
{
	zassert_equal(output->count, 1U);
	zassert_equal(output->actions[0].type, MODEM_ACTION_JOIN);
	zassert_str_equal(output->actions[0].ssid, ssid);
	zassert_str_equal(output->actions[0].psk, psk);
}

static void apply_store(struct modem_cred_store *store,
			const struct modem_fsm_output *output)
{
	size_t i;

	for (i = 0U; i < output->count; i++) {
		if (output->actions[i].type ==
		    MODEM_ACTION_STORE_CREDENTIALS) {
			store_set(store, output->actions[i].ssid,
				  output->actions[i].psk);
			return;
		}
	}

	zassert_unreachable("no store action");
}

static struct at_command make_nettest(const char *ip, uint16_t port,
				      bool valid)
{
	struct at_command command = make_command(AT_COMMAND_NETTEST);

	if (ip != NULL) {
		copy_str(command.nettest_ip, sizeof(command.nettest_ip), ip);
	}

	command.nettest_port = port;
	command.nettest_valid = valid;

	return command;
}

static void enter_data(struct modem_fsm *fsm)
{
	struct modem_cred_store store;
	struct modem_fsm_world world;
	struct modem_fsm_output output;
	struct at_command command = make_command(AT_COMMAND_DIAL);

	memset(&store, 0, sizeof(store));
	make_world(&world, true, false, &store);
	modem_fsm_command(fsm, &command, &world, &output);
	modem_fsm_event(fsm, MODEM_EVENT_CONNECT_DONE, &output);
}

ZTEST(modem_fsm, test_at)
{
	struct modem_fsm fsm;
	struct modem_cred_store store;
	struct modem_fsm_world world;
	struct modem_fsm_output output;
	struct at_command command = make_command(AT_COMMAND_AT);

	modem_fsm_init(&fsm);
	memset(&store, 0, sizeof(store));
	make_world(&world, false, false, &store);

	modem_fsm_command(&fsm, &command, &world, &output);
	expect_send(&output, MODEM_RESPONSE_OK);
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_COMMAND);
}

ZTEST(modem_fsm, test_echo_toggle)
{
	struct modem_fsm fsm;
	struct modem_cred_store store;
	struct modem_fsm_world world;
	struct modem_fsm_output output;
	struct at_command command;

	modem_fsm_init(&fsm);
	memset(&store, 0, sizeof(store));
	make_world(&world, false, false, &store);
	zassert_true(modem_fsm_echo_enabled(&fsm));

	command = make_command(AT_COMMAND_ECHO_OFF);
	modem_fsm_command(&fsm, &command, &world, &output);
	expect_send(&output, MODEM_RESPONSE_OK);
	zassert_false(modem_fsm_echo_enabled(&fsm));

	command = make_command(AT_COMMAND_ECHO_ON);
	modem_fsm_command(&fsm, &command, &world, &output);
	expect_send(&output, MODEM_RESPONSE_OK);
	zassert_true(modem_fsm_echo_enabled(&fsm));
}

ZTEST(modem_fsm, test_ati)
{
	struct modem_fsm fsm;
	struct modem_cred_store store;
	struct modem_fsm_world world;
	struct modem_fsm_output output;
	struct at_command command = make_command(AT_COMMAND_INFO);

	modem_fsm_init(&fsm);
	memset(&store, 0, sizeof(store));
	make_world(&world, false, false, &store);

	modem_fsm_command(&fsm, &command, &world, &output);
	zassert_equal(output.count, 2U);
	zassert_equal(output.actions[0].type, MODEM_ACTION_SEND);
	zassert_str_equal(output.actions[0].text, MODEM_RESPONSE_IDENTIFICATION);
	zassert_equal(output.actions[1].type, MODEM_ACTION_SEND);
	zassert_str_equal(output.actions[1].text, MODEM_RESPONSE_OK);
}

ZTEST(modem_fsm, test_atz_resets_echo)
{
	struct modem_fsm fsm;
	struct modem_cred_store store;
	struct modem_fsm_world world;
	struct modem_fsm_output output;
	struct at_command command;

	modem_fsm_init(&fsm);
	memset(&store, 0, sizeof(store));
	make_world(&world, false, false, &store);

	command = make_command(AT_COMMAND_ECHO_OFF);
	modem_fsm_command(&fsm, &command, &world, &output);
	zassert_false(modem_fsm_echo_enabled(&fsm));

	command = make_command(AT_COMMAND_RESET);
	modem_fsm_command(&fsm, &command, &world, &output);
	expect_send(&output, MODEM_RESPONSE_OK);
	zassert_true(modem_fsm_echo_enabled(&fsm));
}

ZTEST(modem_fsm, test_ath_in_command)
{
	struct modem_fsm fsm;
	struct modem_cred_store store;
	struct modem_fsm_world world;
	struct modem_fsm_output output;
	struct at_command command = make_command(AT_COMMAND_HANGUP);

	modem_fsm_init(&fsm);
	memset(&store, 0, sizeof(store));
	make_world(&world, false, false, &store);

	modem_fsm_command(&fsm, &command, &world, &output);
	expect_send(&output, MODEM_RESPONSE_OK);
}

ZTEST(modem_fsm, test_dial_without_wifi)
{
	struct modem_fsm fsm;
	struct modem_cred_store store;
	struct modem_fsm_world world;
	struct modem_fsm_output output;
	struct at_command command = make_command(AT_COMMAND_DIAL);

	modem_fsm_init(&fsm);
	memset(&store, 0, sizeof(store));
	make_world(&world, false, false, &store);

	modem_fsm_command(&fsm, &command, &world, &output);
	expect_send(&output, MODEM_RESPONSE_NO_CARRIER);
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_COMMAND);
}

ZTEST(modem_fsm, test_dial_with_wifi_starts_ppp)
{
	struct modem_fsm fsm;
	struct modem_cred_store store;
	struct modem_fsm_world world;
	struct modem_fsm_output output;
	struct at_command command = make_command(AT_COMMAND_DIAL);

	modem_fsm_init(&fsm);
	memset(&store, 0, sizeof(store));
	make_world(&world, true, false, &store);

	modem_fsm_command(&fsm, &command, &world, &output);
	zassert_equal(output.count, 1U);
	zassert_equal(output.actions[0].type, MODEM_ACTION_START_PPP);
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_COMMAND);

	modem_fsm_event(&fsm, MODEM_EVENT_CONNECT_DONE, &output);
	zassert_equal(output.count, 0U);
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_DATA);
}

ZTEST(modem_fsm, test_ath_in_data_is_noop)
{
	struct modem_fsm fsm;
	struct modem_fsm_output output;
	struct at_command command = make_command(AT_COMMAND_HANGUP);

	modem_fsm_init(&fsm);
	enter_data(&fsm);

	modem_fsm_command(&fsm, &command, &(struct modem_fsm_world){0}, &output);
	zassert_equal(output.count, 0U);
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_DATA);
}

ZTEST(modem_fsm, test_phase_dead_reclaims_uart)
{
	struct modem_fsm fsm;
	struct modem_fsm_output output;

	modem_fsm_init(&fsm);
	enter_data(&fsm);

	modem_fsm_event(&fsm, MODEM_EVENT_PHASE_DEAD, &output);
	zassert_equal(output.count, 2U);
	zassert_equal(output.actions[0].type, MODEM_ACTION_RECLAIM_UART);
	zassert_equal(output.actions[1].type, MODEM_ACTION_SEND);
	zassert_str_equal(output.actions[1].text, MODEM_RESPONSE_NO_CARRIER);
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_COMMAND);
}

ZTEST(modem_fsm, test_phase_dead_outside_data_is_noop)
{
	struct modem_fsm fsm;
	struct modem_fsm_output output;

	modem_fsm_init(&fsm);

	modem_fsm_event(&fsm, MODEM_EVENT_PHASE_DEAD, &output);
	zassert_equal(output.count, 0U);
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_COMMAND);
}

ZTEST(modem_fsm, test_d5_row1_matching_creds_wifi_up)
{
	struct modem_fsm fsm;
	struct modem_cred_store store;
	struct modem_fsm_world world;
	struct modem_fsm_output output;
	struct at_command command = make_join("net", "12345678");

	modem_fsm_init(&fsm);
	store_set(&store, "net", "12345678");
	make_world(&world, true, false, &store);

	modem_fsm_command(&fsm, &command, &world, &output);
	expect_send(&output, MODEM_RESPONSE_OK);
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_COMMAND);
}

ZTEST(modem_fsm, test_d5_row2_matching_creds_joining_ok)
{
	struct modem_fsm fsm;
	struct modem_cred_store store;
	struct modem_fsm_world world;
	struct modem_fsm_output output;
	struct at_command command = make_join("net", "12345678");

	modem_fsm_init(&fsm);
	store_set(&store, "net", "12345678");
	make_world(&world, false, true, &store);

	modem_fsm_command(&fsm, &command, &world, &output);
	zassert_equal(output.count, 0U);
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_JOINING);

	modem_fsm_event(&fsm, MODEM_EVENT_JOIN_OK, &output);
	expect_send(&output, MODEM_RESPONSE_OK);
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_COMMAND);
}

ZTEST(modem_fsm, test_d5_row2_matching_creds_joining_fail)
{
	struct modem_fsm fsm;
	struct modem_cred_store store;
	struct modem_fsm_world world;
	struct modem_fsm_output output;
	struct at_command command = make_join("net", "12345678");

	modem_fsm_init(&fsm);
	store_set(&store, "net", "12345678");
	make_world(&world, false, true, &store);

	modem_fsm_command(&fsm, &command, &world, &output);
	modem_fsm_join_failed(&fsm, MODEM_JOIN_REASON_ASSOC, &output);
	expect_fail(&output, "assoc");
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_COMMAND);
}

ZTEST(modem_fsm, test_d5_row3_join_ok_stores_creds)
{
	struct modem_fsm fsm;
	struct modem_cred_store store;
	struct modem_fsm_world world;
	struct modem_fsm_output output;
	struct at_command command = make_join("new", "newpass1");

	modem_fsm_init(&fsm);
	store_set(&store, "old", "oldpass1");
	make_world(&world, false, false, &store);

	modem_fsm_command(&fsm, &command, &world, &output);
	expect_join(&output, "new", "newpass1");
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_JOINING);

	modem_fsm_event(&fsm, MODEM_EVENT_JOIN_OK, &output);
	zassert_equal(output.count, 2U);
	zassert_equal(output.actions[0].type, MODEM_ACTION_STORE_CREDENTIALS);
	zassert_str_equal(output.actions[0].ssid, "new");
	zassert_str_equal(output.actions[0].psk, "newpass1");
	zassert_equal(output.actions[1].type, MODEM_ACTION_SEND);
	zassert_str_equal(output.actions[1].text, MODEM_RESPONSE_OK);
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_COMMAND);

	apply_store(&store, &output);
	zassert_str_equal(store.ssid, "new");
	zassert_str_equal(store.psk, "newpass1");
}

ZTEST(modem_fsm, test_d5_row3_join_fail_keeps_creds)
{
	struct modem_fsm fsm;
	struct modem_cred_store store;
	struct modem_fsm_world world;
	struct modem_fsm_output output;
	struct at_command command = make_join("new", "newpass1");

	modem_fsm_init(&fsm);
	store_set(&store, "old", "oldpass1");
	make_world(&world, false, false, &store);

	modem_fsm_command(&fsm, &command, &world, &output);
	expect_join(&output, "new", "newpass1");

	modem_fsm_join_failed(&fsm, MODEM_JOIN_REASON_ASSOC, &output);
	expect_fail(&output, "assoc");
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_COMMAND);
	/* FR-22: a failed join emits no store action, so the previous stored
	 * credentials remain.
	 */
	zassert_str_equal(store.ssid, "old");
	zassert_str_equal(store.psk, "oldpass1");
}

ZTEST(modem_fsm, test_d5_row4_empty_args_wifi_up)
{
	struct modem_fsm fsm;
	struct modem_cred_store store;
	struct modem_fsm_world world;
	struct modem_fsm_output output;
	struct at_command command = make_join(NULL, NULL);

	modem_fsm_init(&fsm);
	store_set(&store, "net", "12345678");
	make_world(&world, true, false, &store);

	modem_fsm_command(&fsm, &command, &world, &output);
	expect_send(&output, MODEM_RESPONSE_OK);
}

ZTEST(modem_fsm, test_d5_row4_empty_args_joins_stored)
{
	struct modem_fsm fsm;
	struct modem_cred_store store;
	struct modem_fsm_world world;
	struct modem_fsm_output output;
	struct at_command command = make_join(NULL, NULL);

	modem_fsm_init(&fsm);
	store_set(&store, "net", "12345678");
	make_world(&world, false, false, &store);

	modem_fsm_command(&fsm, &command, &world, &output);
	expect_join(&output, "net", "12345678");
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_JOINING);

	modem_fsm_event(&fsm, MODEM_EVENT_JOIN_OK, &output);
	expect_send(&output, MODEM_RESPONSE_OK);
}

ZTEST(modem_fsm, test_d5_row5_empty_args_no_store)
{
	struct modem_fsm fsm;
	struct modem_cred_store store;
	struct modem_fsm_world world;
	struct modem_fsm_output output;
	struct at_command command = make_join(NULL, NULL);

	modem_fsm_init(&fsm);
	memset(&store, 0, sizeof(store));
	make_world(&world, false, false, &store);

	modem_fsm_command(&fsm, &command, &world, &output);
	expect_send(&output, MODEM_RESPONSE_ERROR);
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_COMMAND);
}

ZTEST(modem_fsm, test_command_while_joining_is_busy)
{
	struct modem_fsm fsm;
	struct modem_cred_store store;
	struct modem_fsm_world world;
	struct modem_fsm_output output;
	struct at_command join = make_join("new", "newpass1");
	struct at_command command = make_command(AT_COMMAND_AT);

	modem_fsm_init(&fsm);
	store_set(&store, "old", "oldpass1");
	make_world(&world, false, false, &store);

	modem_fsm_command(&fsm, &join, &world, &output);
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_JOINING);

	modem_fsm_command(&fsm, &command, &world, &output);
	expect_send(&output, MODEM_RESPONSE_BUSY);
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_JOINING);
}

ZTEST(modem_fsm, test_duplicate_pending_join_coalesces_and_keeps_pending_store)
{
	struct modem_fsm fsm;
	struct modem_cred_store store;
	struct modem_fsm_world world;
	struct modem_fsm_output output;
	struct at_command first = make_join("new-net", "new-pass");
	struct at_command second = make_join("new-net", "new-pass");

	modem_fsm_init(&fsm);
	store_set(&store, "old-net", "old-pass");
	make_world(&world, false, false, &store);

	modem_fsm_command(&fsm, &first, &world, &output);
	expect_join(&output, "new-net", "new-pass");
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_JOINING);

	world.wifi_joining = true;
	modem_fsm_command(&fsm, &second, &world, &output);
	zassert_equal(output.count, 0U,
		      "duplicate join must coalesce with no reply");
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_JOINING);

	/* FR-17: coalescing preserves the pending credential-store intent, so
	 * the single outcome still saves.
	 */
	modem_fsm_event(&fsm, MODEM_EVENT_JOIN_OK, &output);
	zassert_equal(output.count, 2U);
	zassert_equal(output.actions[0].type,
		      MODEM_ACTION_STORE_CREDENTIALS);
	zassert_str_equal(output.actions[0].ssid, "new-net");
	zassert_str_equal(output.actions[0].psk, "new-pass");
	zassert_equal(output.actions[1].type, MODEM_ACTION_SEND);
	zassert_str_equal(output.actions[1].text, MODEM_RESPONSE_OK);
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_COMMAND);
}

ZTEST(modem_fsm, test_duplicate_during_quiet_boot_join_answers_user_once)
{
	struct modem_fsm fsm;
	struct modem_cred_store store;
	struct modem_fsm_world world;
	struct modem_fsm_output output;
	struct at_command command = make_join("net", "12345678");

	modem_fsm_init(&fsm);
	store_set(&store, "net", "12345678");
	make_world(&world, false, false, &store);

	modem_fsm_boot_join(&fsm, &world, &output);
	expect_join(&output, "net", "12345678");

	world.wifi_joining = true;
	modem_fsm_command(&fsm, &command, &world, &output);
	zassert_equal(output.count, 0U,
		      "coalesced command must not answer immediately");
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_JOINING);

	modem_fsm_event(&fsm, MODEM_EVENT_JOIN_OK, &output);
	expect_send(&output, MODEM_RESPONSE_OK);
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_COMMAND);

	/* FR-17: coalescing a request into an in-progress boot join still
	 * answers once when that join fails.
	 */
	world.wifi_joining = false;
	modem_fsm_boot_join(&fsm, &world, &output);
	expect_join(&output, "net", "12345678");
	world.wifi_joining = true;
	modem_fsm_command(&fsm, &command, &world, &output);
	zassert_equal(output.count, 0U);
	modem_fsm_event(&fsm, MODEM_EVENT_JOIN_FAIL, &output);
	expect_fail(&output, "assoc");
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_COMMAND);
}

ZTEST(modem_fsm, test_differing_join_while_joining_restarts)
{
	struct modem_fsm fsm;
	struct modem_cred_store store;
	struct modem_fsm_world world;
	struct modem_fsm_output output;
	struct at_command first = make_join("new-net", "new-pass");
	struct at_command second = make_join("other-net", "other-pass");

	modem_fsm_init(&fsm);
	store_set(&store, "old-net", "old-pass");
	make_world(&world, false, false, &store);

	modem_fsm_command(&fsm, &first, &world, &output);
	expect_join(&output, "new-net", "new-pass");

	world.wifi_joining = true;
	modem_fsm_command(&fsm, &second, &world, &output);
	expect_join(&output, "other-net", "other-pass");
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_JOINING);

	modem_fsm_event(&fsm, MODEM_EVENT_JOIN_OK, &output);
	zassert_equal(output.count, 2U);
	zassert_equal(output.actions[0].type,
		      MODEM_ACTION_STORE_CREDENTIALS);
	zassert_str_equal(output.actions[0].ssid, "other-net");
	zassert_str_equal(output.actions[0].psk, "other-pass");
	zassert_str_equal(output.actions[1].text, MODEM_RESPONSE_OK);
}

ZTEST(modem_fsm, test_boot_join_with_stored_creds)
{
	struct modem_fsm fsm;
	struct modem_cred_store store;
	struct modem_fsm_world world;
	struct modem_fsm_output output;

	modem_fsm_init(&fsm);
	store_set(&store, "net", "12345678");
	make_world(&world, false, false, &store);

	modem_fsm_boot_join(&fsm, &world, &output);
	expect_join(&output, "net", "12345678");
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_JOINING);

	/* FR-05: a successful boot join feeds the FSM with no AT reply and no
	 * credential-store action.
	 */
	modem_fsm_event(&fsm, MODEM_EVENT_JOIN_OK, &output);
	zassert_equal(output.count, 0U);
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_COMMAND);

	/* FR-05: a failed boot join returns to COMMAND without emitting a
	 * response.
	 */
	modem_fsm_boot_join(&fsm, &world, &output);
	expect_join(&output, "net", "12345678");
	modem_fsm_event(&fsm, MODEM_EVENT_JOIN_FAIL, &output);
	zassert_equal(output.count, 0U);
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_COMMAND);
}

ZTEST(modem_fsm, test_boot_join_without_stored_creds)
{
	struct modem_fsm fsm;
	struct modem_cred_store store;
	struct modem_fsm_world world;
	struct modem_fsm_output output;

	modem_fsm_init(&fsm);
	memset(&store, 0, sizeof(store));
	make_world(&world, false, false, &store);

	modem_fsm_boot_join(&fsm, &world, &output);
	zassert_equal(output.count, 0U);
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_COMMAND);
}

ZTEST(modem_fsm, test_boot_join_skipped_when_wifi_up)
{
	struct modem_fsm fsm;
	struct modem_cred_store store;
	struct modem_fsm_world world;
	struct modem_fsm_output output;

	modem_fsm_init(&fsm);
	store_set(&store, "net", "12345678");
	make_world(&world, true, false, &store);

	modem_fsm_boot_join(&fsm, &world, &output);
	zassert_equal(output.count, 0U);
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_COMMAND);
}

ZTEST(modem_fsm, test_dial_while_joining_no_carrier)
{
	struct modem_fsm fsm;
	struct modem_cred_store store;
	struct modem_fsm_world world;
	struct modem_fsm_output output;
	struct at_command command = make_command(AT_COMMAND_DIAL);

	modem_fsm_init(&fsm);
	store_set(&store, "net", "12345678");
	make_world(&world, false, false, &store);

	modem_fsm_boot_join(&fsm, &world, &output);
	modem_fsm_command(&fsm, &command, &world, &output);
	expect_send(&output, MODEM_RESPONSE_NO_CARRIER);
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_JOINING);
}

ZTEST(modem_fsm, test_join_ok_outside_joining_is_noop)
{
	struct modem_fsm fsm;
	struct modem_fsm_output output;

	modem_fsm_init(&fsm);

	modem_fsm_event(&fsm, MODEM_EVENT_JOIN_OK, &output);
	zassert_equal(output.count, 0U);
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_COMMAND);
}

ZTEST(modem_fsm, test_join_query_reports_three_fields)
{
	struct modem_fsm fsm;
	struct modem_cred_store store;
	struct modem_fsm_world world;
	struct modem_fsm_output output;
	struct at_command query = make_command(AT_COMMAND_JOIN_QUERY);
	struct at_command join = make_join("net", "12345678");

	modem_fsm_init(&fsm);
	store_set(&store, "net", "12345678");
	make_world(&world, false, false, &store);
	world.wifi_associated = true;
	world.wifi_ip_up = false;
	copy_str(world.wifi_gw, sizeof(world.wifi_gw), "10.0.0.1");

	modem_fsm_command(&fsm, &query, &world, &output);
	zassert_equal(output.count, 2U);
	zassert_equal(output.actions[0].type, MODEM_ACTION_SEND);
	zassert_str_equal(output.actions[0].text, "+CWJAP:1,0,10.0.0.1");
	zassert_str_equal(output.actions[1].text, MODEM_RESPONSE_OK);
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_COMMAND);

	/* FR-11/FR-14: AT+CWJAP? answers with association, IPv4 state, and
	 * gateway during a join so the caller can inspect a stuck join.
	 */
	modem_fsm_command(&fsm, &join, &world, &output);
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_JOINING);

	modem_fsm_command(&fsm, &query, &world, &output);
	zassert_equal(output.count, 2U);
	zassert_str_equal(output.actions[0].text, "+CWJAP:1,0,10.0.0.1");
	zassert_str_equal(output.actions[1].text, MODEM_RESPONSE_OK);
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_JOINING);
}

/* FR-14: AT+CWJAP? reports 0.0.0.0 when DHCP has set no gateway. */
ZTEST(modem_fsm, test_join_query_without_gateway_is_zero)
{
	struct modem_fsm fsm;
	struct modem_cred_store store;
	struct modem_fsm_world world;
	struct modem_fsm_output output;
	struct at_command query = make_command(AT_COMMAND_JOIN_QUERY);

	modem_fsm_init(&fsm);
	store_set(&store, "net", "12345678");
	make_world(&world, true, false, &store);
	world.wifi_associated = true;
	world.wifi_ip_up = true;

	modem_fsm_command(&fsm, &query, &world, &output);
	zassert_equal(output.count, 2U);
	zassert_str_equal(output.actions[0].text, "+CWJAP:1,1,0.0.0.0");
	zassert_str_equal(output.actions[1].text, MODEM_RESPONSE_OK);
}

/* FR-14: the leading query fields remain association, then IPv4
 * availability, regardless of the gateway.
 */
ZTEST(modem_fsm, test_join_query_assoc_and_ip_fields_unchanged)
{
	struct modem_fsm fsm;
	struct modem_fsm_world world;
	struct modem_fsm_output output;
	struct at_command query = make_command(AT_COMMAND_JOIN_QUERY);

	modem_fsm_init(&fsm);
	memset(&world, 0, sizeof(world));
	world.wifi_associated = false;
	world.wifi_ip_up = true;
	copy_str(world.wifi_gw, sizeof(world.wifi_gw), "192.168.11.1");

	modem_fsm_command(&fsm, &query, &world, &output);
	zassert_str_equal(output.actions[0].text, "+CWJAP:0,1,192.168.11.1");
	zassert_equal(output.actions[0].type, MODEM_ACTION_SEND);
}

ZTEST(modem_fsm, test_join_success_clears_deadline)
{
	struct modem_fsm fsm;
	struct modem_cred_store store;
	struct modem_fsm_world world;
	struct modem_fsm_output output;
	struct at_command command = make_join("net", "12345678");

	modem_fsm_init(&fsm);
	store_set(&store, "net", "12345678");
	make_world(&world, false, false, &store);

	modem_fsm_command(&fsm, &command, &world, &output);
	expect_join(&output, "net", "12345678");
	modem_fsm_join_deadline_arm(&fsm, 1000, 45000U);
	zassert_equal(modem_fsm_join_deadline_left(&fsm, 1000), 45000);

	modem_fsm_event(&fsm, MODEM_EVENT_JOIN_OK, &output);
	expect_send(&output, MODEM_RESPONSE_OK);
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_COMMAND);
	zassert_equal(modem_fsm_join_deadline_left(&fsm, 1000), -1);
	zassert_str_equal(modem_fsm_join_reason_str(&fsm), "none");
}

ZTEST(modem_fsm, test_join_assoc_failure_sends_stage)
{
	struct modem_fsm fsm;
	struct modem_cred_store store;
	struct modem_fsm_world world;
	struct modem_fsm_output output;
	struct at_command command = make_join("net", "12345678");

	modem_fsm_init(&fsm);
	store_set(&store, "net", "12345678");
	make_world(&world, false, false, &store);

	modem_fsm_command(&fsm, &command, &world, &output);
	expect_join(&output, "net", "12345678");
	modem_fsm_join_deadline_arm(&fsm, 1000, 45000U);

	modem_fsm_join_failed(&fsm, MODEM_JOIN_REASON_ASSOC, &output);
	expect_fail(&output, "assoc");
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_COMMAND);
	zassert_str_equal(modem_fsm_join_reason_str(&fsm), "assoc");
	zassert_equal(modem_fsm_join_deadline_left(&fsm, 2000), -1);
}

ZTEST(modem_fsm, test_join_dhcp_failure_sends_stage)
{
	struct modem_fsm fsm;
	struct modem_cred_store store;
	struct modem_fsm_world world;
	struct modem_fsm_output output;
	struct at_command command = make_join("net", "12345678");

	modem_fsm_init(&fsm);
	store_set(&store, "net", "12345678");
	make_world(&world, false, false, &store);

	modem_fsm_command(&fsm, &command, &world, &output);
	expect_join(&output, "net", "12345678");
	modem_fsm_join_deadline_arm(&fsm, 1000, 45000U);

	modem_fsm_join_failed(&fsm, MODEM_JOIN_REASON_DHCP, &output);
	expect_fail(&output, "dhcp");
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_COMMAND);
	zassert_str_equal(modem_fsm_join_reason_str(&fsm), "dhcp");
	zassert_equal(modem_fsm_join_deadline_left(&fsm, 2000), -1);
}

ZTEST(modem_fsm, test_join_deadline_expiry_sends_stage)
{
	struct modem_fsm fsm;
	struct modem_cred_store store;
	struct modem_fsm_world world;
	struct modem_fsm_output output;
	struct at_command command = make_join("net", "12345678");

	modem_fsm_init(&fsm);
	store_set(&store, "net", "12345678");
	make_world(&world, false, false, &store);

	modem_fsm_command(&fsm, &command, &world, &output);
	expect_join(&output, "net", "12345678");
	modem_fsm_join_deadline_arm(&fsm, 1000, 45000U);
	zassert_equal(modem_fsm_join_deadline_left(&fsm, 45999), 1);

	zassert_false(modem_fsm_join_deadline_passed(&fsm, 45999));
	zassert_true(modem_fsm_join_deadline_passed(&fsm, 46000));
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_JOINING);

	modem_fsm_join_failed(&fsm, MODEM_JOIN_REASON_TIMEOUT, &output);
	expect_fail(&output, "timeout");
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_COMMAND);
	zassert_str_equal(modem_fsm_join_reason_str(&fsm), "timeout");
	zassert_equal(modem_fsm_join_deadline_left(&fsm, 46000), -1);

	/* FR-13: a join failure is reported once; a duplicate failure event
	 * emits nothing.
	 */
	zassert_false(modem_fsm_join_deadline_passed(&fsm, 47000));
	modem_fsm_join_failed(&fsm, MODEM_JOIN_REASON_TIMEOUT, &output);
	zassert_equal(output.count, 0U);
}

ZTEST(modem_fsm, test_busy_rejection_sends_busy)
{
	struct modem_fsm fsm;
	struct modem_cred_store store;
	struct modem_fsm_world world;
	struct modem_fsm_output output;
	struct at_command join = make_join("net", "12345678");
	struct at_command command = make_command(AT_COMMAND_AT);

	modem_fsm_init(&fsm);
	store_set(&store, "net", "12345678");
	make_world(&world, false, false, &store);

	modem_fsm_command(&fsm, &join, &world, &output);
	modem_fsm_join_deadline_arm(&fsm, 1000, 45000U);

	modem_fsm_command(&fsm, &command, &world, &output);
	expect_send(&output, MODEM_RESPONSE_BUSY);
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_JOINING);
	zassert_str_equal(modem_fsm_join_reason_str(&fsm), "busy");
	/* FR-11: answering BUSY does not end the join or stop its deadline. */
	zassert_equal(modem_fsm_join_deadline_left(&fsm, 2000), 44000);

	/* FR-28: the join deadline remains enforced after a BUSY rejection
	 * and reports stage timeout.
	 */
	zassert_true(modem_fsm_join_deadline_passed(&fsm, 46000));
	modem_fsm_join_failed(&fsm, MODEM_JOIN_REASON_TIMEOUT, &output);
	expect_fail(&output, "timeout");
}

ZTEST(modem_fsm, test_nettest_in_command_emits_action)
{
	struct modem_fsm fsm;
	struct modem_fsm_output output;
	struct at_command command = make_nettest("1.1.1.1", 443, true);

	modem_fsm_init(&fsm);
	modem_fsm_command(&fsm, &command, &(struct modem_fsm_world){0}, &output);

	zassert_equal(output.count, 1U);
	zassert_equal(output.actions[0].type, MODEM_ACTION_NETTEST);
	zassert_str_equal(output.actions[0].nettest_ip, "1.1.1.1");
	zassert_equal(output.actions[0].nettest_port, 443);
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_COMMAND);
}

ZTEST(modem_fsm, test_nettest_bad_args)
{
	struct modem_fsm fsm;
	struct modem_fsm_output output;
	struct at_command command = make_nettest("1.1.1", 443, false);

	modem_fsm_init(&fsm);
	modem_fsm_command(&fsm, &command, &(struct modem_fsm_world){0}, &output);

	zassert_equal(output.count, 2U);
	zassert_equal(output.actions[0].type, MODEM_ACTION_SEND);
	zassert_str_equal(output.actions[0].text,
			  MODEM_RESPONSE_NETTEST_FAIL "BAD_ARGS");
	zassert_equal(output.actions[1].type, MODEM_ACTION_SEND);
	zassert_str_equal(output.actions[1].text, MODEM_RESPONSE_ERROR);
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_COMMAND);
}

ZTEST(modem_fsm, test_nettest_in_joining_is_busy)
{
	struct modem_fsm fsm;
	struct modem_cred_store store;
	struct modem_fsm_world world;
	struct modem_fsm_output output;
	struct at_command join = make_join("net", "12345678");
	struct at_command command = make_nettest("1.1.1.1", 443, true);

	modem_fsm_init(&fsm);
	store_set(&store, "net", "12345678");
	make_world(&world, false, true, &store);

	modem_fsm_command(&fsm, &join, &world, &output);
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_JOINING);

	modem_fsm_command(&fsm, &command, &world, &output);
	expect_send(&output, MODEM_RESPONSE_BUSY);
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_JOINING);
}

/* FR-33: a second AT+NETTEST while a probe runs answers BUSY immediately and
 * emits no second probe action.
 */
ZTEST(modem_fsm, test_nettest_while_probe_running_is_busy)
{
	struct modem_fsm fsm;
	struct modem_fsm_world world;
	struct modem_fsm_output output;
	struct at_command command = make_nettest("1.1.1.1", 443, true);

	modem_fsm_init(&fsm);
	memset(&world, 0, sizeof(world));
	world.nettest_running = true;

	modem_fsm_command(&fsm, &command, &world, &output);
	expect_send(&output, MODEM_RESPONSE_BUSY);
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_COMMAND);
}

/* FR-33: while a probe runs, BUSY takes precedence over BAD_ARGS validation. */
ZTEST(modem_fsm, test_nettest_bad_args_while_probe_running_is_busy)
{
	struct modem_fsm fsm;
	struct modem_fsm_world world;
	struct modem_fsm_output output;
	struct at_command command = make_nettest("1.1.1", 443, false);

	modem_fsm_init(&fsm);
	memset(&world, 0, sizeof(world));
	world.nettest_running = true;

	modem_fsm_command(&fsm, &command, &world, &output);
	expect_send(&output, MODEM_RESPONSE_BUSY);
}

/* FR-33: AT still answers OK while a probe runs. */
ZTEST(modem_fsm, test_at_while_probe_running_is_ok)
{
	struct modem_fsm fsm;
	struct modem_fsm_world world;
	struct modem_fsm_output output;
	struct at_command command = make_command(AT_COMMAND_AT);

	modem_fsm_init(&fsm);
	memset(&world, 0, sizeof(world));
	world.nettest_running = true;

	modem_fsm_command(&fsm, &command, &world, &output);
	expect_send(&output, MODEM_RESPONSE_OK);
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_COMMAND);
}

/* FR-33: ATD during a probe answers BUSY and emits no START_PPP action even
 * with Wi-Fi up, so the FSM stays in COMMAND and the pending result keeps a
 * line.
 */
ZTEST(modem_fsm, test_dial_while_probe_running_is_busy)
{
	struct modem_fsm fsm;
	struct modem_fsm_world world;
	struct modem_fsm_output output;
	struct at_command command = make_command(AT_COMMAND_DIAL);

	modem_fsm_init(&fsm);
	memset(&world, 0, sizeof(world));
	world.wifi_up = true;
	world.nettest_running = true;

	modem_fsm_command(&fsm, &command, &world, &output);
	expect_send(&output, MODEM_RESPONSE_BUSY);
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_COMMAND);
}

/* FR-33: AT+CWJAP during a probe answers BUSY before the matching-credentials
 * OK reply and emits no JOIN action.
 */
ZTEST(modem_fsm, test_join_while_probe_running_is_busy)
{
	struct modem_fsm fsm;
	struct modem_cred_store store;
	struct modem_fsm_world world;
	struct modem_fsm_output output;
	struct at_command command = make_join("net", "12345678");

	modem_fsm_init(&fsm);
	store_set(&store, "net", "12345678");
	make_world(&world, true, false, &store);
	world.nettest_running = true;

	modem_fsm_command(&fsm, &command, &world, &output);
	expect_send(&output, MODEM_RESPONSE_BUSY);
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_COMMAND);

	/* FR-33: probe BUSY gating also precedes the join argument check. */
	memset(&store, 0, sizeof(store));
	make_world(&world, false, false, &store);
	world.nettest_running = true;
	modem_fsm_command(&fsm, &command, &world, &output);
	expect_send(&output, MODEM_RESPONSE_BUSY);
}

/* FR-32: a refused dial leaves the FSM in COMMAND so the pending probe result
 * is emitted on the next line rather than dropped.
 */
ZTEST(modem_fsm, test_nettest_result_after_refused_dial_is_written)
{
	struct modem_fsm fsm;
	struct modem_fsm_world world;
	struct modem_fsm_output output;
	struct at_command nettest = make_nettest("1.1.1.1", 443, true);
	struct at_command dial = make_command(AT_COMMAND_DIAL);

	modem_fsm_init(&fsm);
	memset(&world, 0, sizeof(world));
	world.wifi_up = true;

	/* FR-31: the probe command emits one probe action and returns without
	 * waiting for the result.
	 */
	modem_fsm_command(&fsm, &nettest, &world, &output);
	zassert_equal(output.count, 1U);
	zassert_equal(output.actions[0].type, MODEM_ACTION_NETTEST);

	/* FR-33: the dial is refused with BUSY, so DATA is never entered. */
	world.nettest_running = true;
	modem_fsm_command(&fsm, &dial, &world, &output);
	expect_send(&output, MODEM_RESPONSE_BUSY);
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_COMMAND);

	/* FR-32: the completed probe result and OK reach the line once back in
	 * COMMAND.
	 */
	modem_fsm_nettest_done(&fsm, true, "OK", &output);
	zassert_equal(output.count, 2U);
	zassert_str_equal(output.actions[0].text, MODEM_RESPONSE_NETTEST_OK);
	zassert_str_equal(output.actions[1].text, MODEM_RESPONSE_OK);
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_COMMAND);
}

/* FR-32/FR-33: a refused join leaves the FSM in COMMAND, so a failed probe
 * result still reaches the line.
 */
ZTEST(modem_fsm, test_nettest_result_after_refused_join_is_written)
{
	struct modem_fsm fsm;
	struct modem_cred_store store;
	struct modem_fsm_world world;
	struct modem_fsm_output output;
	struct at_command join = make_join("other", "otherpass");

	modem_fsm_init(&fsm);
	store_set(&store, "net", "12345678");
	make_world(&world, true, false, &store);
	world.nettest_running = true;

	/* FR-33: the refused join emits no JOIN action, so the new credentials
	 * are not stored.
	 */
	modem_fsm_command(&fsm, &join, &world, &output);
	expect_send(&output, MODEM_RESPONSE_BUSY);
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_COMMAND);

	modem_fsm_nettest_done(&fsm, false, "NO_IP", &output);
	zassert_equal(output.count, 2U);
	zassert_str_equal(output.actions[0].text,
			  MODEM_RESPONSE_NETTEST_FAIL "NO_IP");
	zassert_str_equal(output.actions[1].text, MODEM_RESPONSE_ERROR);
}

/* FR-33: AT+CWJAP? and ATI still answer while a probe runs. */
ZTEST(modem_fsm, test_other_commands_while_probe_running)
{
	struct modem_fsm fsm;
	struct modem_cred_store store;
	struct modem_fsm_world world;
	struct modem_fsm_output output;
	struct at_command query = make_command(AT_COMMAND_JOIN_QUERY);
	struct at_command info = make_command(AT_COMMAND_INFO);

	modem_fsm_init(&fsm);
	store_set(&store, "net", "12345678");
	make_world(&world, true, false, &store);
	world.wifi_associated = true;
	world.wifi_ip_up = true;
	world.nettest_running = true;

	modem_fsm_command(&fsm, &query, &world, &output);
	zassert_equal(output.count, 2U);
	zassert_str_equal(output.actions[0].text, "+CWJAP:1,1,0.0.0.0");

	modem_fsm_command(&fsm, &info, &world, &output);
	zassert_equal(output.count, 2U);
	zassert_str_equal(output.actions[1].text, MODEM_RESPONSE_OK);
}

ZTEST(modem_fsm, test_nettest_in_data_is_ignored)
{
	struct modem_fsm fsm;
	struct modem_fsm_output output;
	struct at_command command = make_nettest("1.1.1.1", 443, true);

	modem_fsm_init(&fsm);
	enter_data(&fsm);

	modem_fsm_command(&fsm, &command, &(struct modem_fsm_world){0}, &output);
	zassert_equal(output.count, 0U);
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_DATA);
}

/* FR-31/FR-32: AT+NETTEST returns a probe action at once; the result later
 * emits +NETTEST:OK then OK in COMMAND.
 */
ZTEST(modem_fsm, test_nettest_command_then_result_ok)
{
	struct modem_fsm fsm;
	struct modem_fsm_output output;
	struct at_command command = make_nettest("1.1.1.1", 443, true);

	modem_fsm_init(&fsm);
	modem_fsm_command(&fsm, &command, &(struct modem_fsm_world){0}, &output);
	zassert_equal(output.count, 1U);
	zassert_equal(output.actions[0].type, MODEM_ACTION_NETTEST);

	/* FR-33: a second command during the probe answers BUSY and emits no
	 * second probe action.
	 */
	{
		struct modem_fsm_world world = {.nettest_running = true};

		modem_fsm_command(&fsm, &command, &world, &output);
		expect_send(&output, MODEM_RESPONSE_BUSY);
	}

	modem_fsm_nettest_done(&fsm, true, "OK", &output);
	zassert_equal(output.count, 2U);
	zassert_equal(output.actions[0].type, MODEM_ACTION_SEND);
	zassert_str_equal(output.actions[0].text, MODEM_RESPONSE_NETTEST_OK);
	zassert_equal(output.actions[1].type, MODEM_ACTION_SEND);
	zassert_str_equal(output.actions[1].text, MODEM_RESPONSE_OK);
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_COMMAND);
}

ZTEST(modem_fsm, test_nettest_result_fail)
{
	struct modem_fsm fsm;
	struct modem_fsm_output output;

	modem_fsm_init(&fsm);
	modem_fsm_nettest_done(&fsm, false, "CONNECT_TIMEOUT", &output);

	zassert_equal(output.count, 2U);
	zassert_str_equal(output.actions[0].text,
			  MODEM_RESPONSE_NETTEST_FAIL "CONNECT_TIMEOUT");
	zassert_equal(output.actions[1].type, MODEM_ACTION_SEND);
	zassert_str_equal(output.actions[1].text, MODEM_RESPONSE_ERROR);
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_COMMAND);
}

ZTEST(modem_fsm, test_nettest_result_long_reason_is_not_truncated)
{
	struct modem_fsm fsm;
	struct modem_fsm_output output;

	modem_fsm_init(&fsm);
	modem_fsm_nettest_done(&fsm, false, "CONNECT_REFUSED", &output);
	zassert_str_equal(output.actions[0].text,
			  MODEM_RESPONSE_NETTEST_FAIL "CONNECT_REFUSED");
}

/* Regression guard: a late probe result emits nothing in DATA mode or
 * JOINING, so it cannot corrupt PPP payload or a join exchange.
 */
ZTEST(modem_fsm, test_nettest_result_in_data_is_dropped)
{
	struct modem_fsm fsm;
	struct modem_fsm_output output;

	modem_fsm_init(&fsm);
	enter_data(&fsm);

	modem_fsm_nettest_done(&fsm, true, "OK", &output);
	zassert_equal(output.count, 0U);
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_DATA);
}

ZTEST(modem_fsm, test_nettest_result_in_joining_is_dropped)
{
	struct modem_fsm fsm;
	struct modem_cred_store store;
	struct modem_fsm_world world;
	struct modem_fsm_output output;
	struct at_command join = make_join("net", "12345678");

	modem_fsm_init(&fsm);
	store_set(&store, "net", "12345678");
	make_world(&world, false, false, &store);

	modem_fsm_command(&fsm, &join, &world, &output);
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_JOINING);

	modem_fsm_nettest_done(&fsm, true, "OK", &output);
	zassert_equal(output.count, 0U);
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_JOINING);
}

ZTEST(modem_fsm, test_join_open_network_does_not_inherit_stored_psk)
{
	struct modem_fsm fsm;
	struct modem_cred_store store;
	struct modem_fsm_world world;
	struct modem_fsm_output output;
	struct at_command command = make_join("OpenNet", "");

	modem_fsm_init(&fsm);
	store_set(&store, "Corp", "secret123");
	make_world(&world, false, false, &store);

	modem_fsm_command(&fsm, &command, &world, &output);
	expect_join(&output, "OpenNet", "");
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_JOINING);

	modem_fsm_event(&fsm, MODEM_EVENT_JOIN_OK, &output);
	zassert_equal(output.count, 2U);
	zassert_equal(output.actions[0].type, MODEM_ACTION_STORE_CREDENTIALS);
	zassert_str_equal(output.actions[0].ssid, "OpenNet");
	zassert_str_equal(output.actions[0].psk, "");
	zassert_equal(output.actions[1].type, MODEM_ACTION_SEND);
	zassert_str_equal(output.actions[1].text, MODEM_RESPONSE_OK);
}

ZTEST(modem_fsm, test_join_same_ssid_open_replaces_stored_wpa2)
{
	struct modem_fsm fsm;
	struct modem_cred_store store;
	struct modem_fsm_world world;
	struct modem_fsm_output output;
	struct at_command command = make_join("Corp", "");

	modem_fsm_init(&fsm);
	store_set(&store, "Corp", "secret123");
	make_world(&world, true, false, &store);

	modem_fsm_command(&fsm, &command, &world, &output);
	expect_join(&output, "Corp", "");
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_JOINING);

	modem_fsm_event(&fsm, MODEM_EVENT_JOIN_OK, &output);
	zassert_equal(output.count, 2U);
	zassert_equal(output.actions[0].type, MODEM_ACTION_STORE_CREDENTIALS);
	zassert_str_equal(output.actions[0].ssid, "Corp");
	zassert_str_equal(output.actions[0].psk, "");
	zassert_equal(output.actions[1].type, MODEM_ACTION_SEND);
	zassert_str_equal(output.actions[1].text, MODEM_RESPONSE_OK);
}

ZTEST(modem_fsm, test_join_empty_ssid_with_psk_rejected)
{
	struct modem_fsm fsm;
	struct modem_cred_store store;
	struct modem_fsm_world world;
	struct modem_fsm_output output;
	struct at_command command = make_join(NULL, "secret123");

	modem_fsm_init(&fsm);
	store_set(&store, "Corp", "secret123");
	make_world(&world, false, false, &store);

	modem_fsm_command(&fsm, &command, &world, &output);
	expect_send(&output, MODEM_RESPONSE_ERROR);
	zassert_equal(modem_fsm_state(&fsm), MODEM_FSM_COMMAND);
}

ZTEST_SUITE(modem_fsm, NULL, NULL, NULL, NULL, NULL);
