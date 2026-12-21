/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

/*
 * AT command parser unit suite (VS-UT-01).
 *
 * Covers command recognition, argument case rules, SSID/PSK bounds and
 * character rules (FR-08, FR-19, FR-20), NETTEST token boundaries (FR-30),
 * and a fixed-seed malformed-input stress run with guard bytes.
 */

#include <stdio.h>
#include <string.h>

#include <zephyr/ztest.h>

#include "../../../../src/modem/at_parser.h"

static enum at_parse_result parse(const char *line, struct at_command *command)
{
	return at_parse_line(line, strlen(line), command);
}

ZTEST(at_parser, test_at)
{
	struct at_command command;

	zassert_equal(parse("AT", &command), AT_PARSE_OK);
	zassert_equal(command.type, AT_COMMAND_AT);
}

ZTEST(at_parser, test_ate0)
{
	struct at_command command;

	zassert_equal(parse("ATE0", &command), AT_PARSE_OK);
	zassert_equal(command.type, AT_COMMAND_ECHO_OFF);
}

ZTEST(at_parser, test_ate1)
{
	struct at_command command;

	zassert_equal(parse("ATE1", &command), AT_PARSE_OK);
	zassert_equal(command.type, AT_COMMAND_ECHO_ON);
}

ZTEST(at_parser, test_ati)
{
	struct at_command command;

	zassert_equal(parse("ATI", &command), AT_PARSE_OK);
	zassert_equal(command.type, AT_COMMAND_INFO);
}

ZTEST(at_parser, test_atz)
{
	struct at_command command;

	zassert_equal(parse("ATZ", &command), AT_PARSE_OK);
	zassert_equal(command.type, AT_COMMAND_RESET);
}

ZTEST(at_parser, test_ath)
{
	struct at_command command;

	zassert_equal(parse("ATH", &command), AT_PARSE_OK);
	zassert_equal(command.type, AT_COMMAND_HANGUP);
}

ZTEST(at_parser, test_dial_star99)
{
	struct at_command command;

	zassert_equal(parse("ATD*99#", &command), AT_PARSE_OK);
	zassert_equal(command.type, AT_COMMAND_DIAL);
}

ZTEST(at_parser, test_dial_ppp)
{
	struct at_command command;

	zassert_equal(parse("ATDT ppp", &command), AT_PARSE_OK);
	zassert_equal(command.type, AT_COMMAND_DIAL);
}

ZTEST(at_parser, test_join)
{
	struct at_command command;

	zassert_equal(parse("AT+CWJAP=\"MyNet\",\"Secret123\"", &command),
		      AT_PARSE_OK);
	zassert_equal(command.type, AT_COMMAND_JOIN);
	zassert_str_equal(command.ssid, "MyNet");
	zassert_equal(command.ssid_len, 5U);
	zassert_str_equal(command.psk, "Secret123");
	zassert_equal(command.psk_len, 9U);
}

ZTEST(at_parser, test_join_empty_arguments)
{
	struct at_command command;

	zassert_equal(parse("AT+CWJAP=\"\",\"\"", &command), AT_PARSE_OK);
	zassert_equal(command.type, AT_COMMAND_JOIN);
	zassert_equal(command.ssid_len, 0U);
	zassert_equal(command.psk_len, 0U);
}

ZTEST(at_parser, test_join_empty_ssid_with_psk_rejected)
{
	struct at_command command;

	zassert_equal(parse("AT+CWJAP=\"\",\"secret123\"", &command),
		      AT_PARSE_ERROR_ARGUMENT);
	zassert_equal(command.type, AT_COMMAND_NONE);
	zassert_equal(command.ssid_len, 0U);
	zassert_equal(command.psk_len, 0U);

	zassert_equal(parse("AT+CWJAP=\"\",\"12345678\"", &command),
		      AT_PARSE_ERROR_ARGUMENT);
}

ZTEST(at_parser, test_command_letters_case_insensitive)
{
	struct at_command command;

	zassert_equal(parse("at", &command), AT_PARSE_OK);
	zassert_equal(command.type, AT_COMMAND_AT);
	zassert_equal(parse("aTe0", &command), AT_PARSE_OK);
	zassert_equal(command.type, AT_COMMAND_ECHO_OFF);
	zassert_equal(parse("atdt PPP", &command), AT_PARSE_OK);
	zassert_equal(command.type, AT_COMMAND_DIAL);
	zassert_equal(parse("at+cwjap=\"net\",\"12345678\"", &command),
		      AT_PARSE_OK);
	zassert_equal(command.type, AT_COMMAND_JOIN);
}

ZTEST(at_parser, test_join_keeps_argument_case)
{
	struct at_command command;

	zassert_equal(parse("AT+CWJAP=\"MiXeD\",\"PaSsWoRd\"", &command),
		      AT_PARSE_OK);
	zassert_str_equal(command.ssid, "MiXeD");
	zassert_str_equal(command.psk, "PaSsWoRd");
}

ZTEST(at_parser, test_unknown_command)
{
	struct at_command command;

	zassert_equal(parse("AT+X", &command), AT_PARSE_ERROR_SYNTAX);
	zassert_equal(parse("ATD123", &command), AT_PARSE_ERROR_SYNTAX);
	zassert_equal(parse("AT+CWJAP", &command), AT_PARSE_ERROR_SYNTAX);
}

ZTEST(at_parser, test_empty_line)
{
	struct at_command command;

	zassert_equal(at_parse_line("", 0U, &command), AT_PARSE_ERROR_SYNTAX);
}

ZTEST(at_parser, test_line_too_long)
{
	struct at_command command;
	char line[AT_PARSER_MAX_LINE_LEN + 2U];

	memset(line, 'a', sizeof(line) - 1U);
	line[sizeof(line) - 1U] = '\0';

	zassert_equal(at_parse_line(line, AT_PARSER_MAX_LINE_LEN + 1U, &command),
		      AT_PARSE_ERROR_TOO_LONG);
	/* FR-09: only lines longer than 128 bytes are TOO_LONG; exactly
	 * 128 bytes is parsed and fails as a syntax error.
	 */
	zassert_equal(at_parse_line(line, AT_PARSER_MAX_LINE_LEN, &command),
		      AT_PARSE_ERROR_SYNTAX);
}

ZTEST(at_parser, test_quote_in_argument)
{
	struct at_command command;

	/* FR-20: an embedded quote closes the SSID early, so the remaining
	 * arguments are malformed.
	 */
	zassert_not_equal(parse("AT+CWJAP=\"ne\"t\",\"12345678\"", &command),
			  AT_PARSE_OK);
}

ZTEST(at_parser, test_backslash_in_argument)
{
	struct at_command command;

	zassert_equal(parse("AT+CWJAP=\"ne\\\\t\",\"12345678\"", &command),
		      AT_PARSE_ERROR_ARGUMENT);
	zassert_equal(parse("AT+CWJAP=\"net\",\"1234\\\\678\"", &command),
		      AT_PARSE_ERROR_ARGUMENT);
}

ZTEST(at_parser, test_ssid_length_bounds)
{
	struct at_command command;
	char ssid[AT_PARSER_MAX_SSID_LEN + 2U];
	char line[AT_PARSER_MAX_LINE_LEN];
	size_t len;

	memset(ssid, 'a', sizeof(ssid) - 1U);
	ssid[sizeof(ssid) - 1U] = '\0';

	snprintf(line, sizeof(line), "AT+CWJAP=\"%s\",\"12345678\"", ssid);
	len = strlen(line);
	zassert_equal(at_parse_line(line, len, &command),
		      AT_PARSE_ERROR_ARGUMENT);

	ssid[AT_PARSER_MAX_SSID_LEN] = '\0';
	snprintf(line, sizeof(line), "AT+CWJAP=\"%s\",\"12345678\"", ssid);
	zassert_equal(parse(line, &command), AT_PARSE_OK);
	zassert_equal(command.ssid_len, AT_PARSER_MAX_SSID_LEN);
}

ZTEST(at_parser, test_psk_length_bounds)
{
	struct at_command command;
	char psk[AT_PARSER_MAX_PSK_LEN + 2U];
	char line[AT_PARSER_MAX_LINE_LEN];

	memset(psk, 'p', sizeof(psk) - 1U);
	psk[sizeof(psk) - 1U] = '\0';

	snprintf(line, sizeof(line), "AT+CWJAP=\"net\",\"%s\"", psk);
	zassert_equal(parse(line, &command), AT_PARSE_ERROR_ARGUMENT);

	psk[AT_PARSER_MAX_PSK_LEN] = '\0';
	snprintf(line, sizeof(line), "AT+CWJAP=\"net\",\"%s\"", psk);
	zassert_equal(parse(line, &command), AT_PARSE_OK);
	zassert_equal(command.psk_len, AT_PARSER_MAX_PSK_LEN);

	psk[AT_PARSER_MIN_PSK_LEN] = '\0';
	snprintf(line, sizeof(line), "AT+CWJAP=\"net\",\"%s\"", psk);
	zassert_equal(parse(line, &command), AT_PARSE_OK);

	psk[AT_PARSER_MIN_PSK_LEN - 1U] = '\0';
	snprintf(line, sizeof(line), "AT+CWJAP=\"net\",\"%s\"", psk);
	zassert_equal(parse(line, &command), AT_PARSE_ERROR_ARGUMENT);
}

ZTEST(at_parser, test_psk_rejects_64_hex_wpa_key)
{
	struct at_command command;
	static const char lower_hex[] =
		"0123456789abcdef0123456789abcdef"
		"0123456789abcdef0123456789abcdef";
	static const char upper_hex[] =
		"0123456789ABCDEF0123456789ABCDEF"
		"0123456789ABCDEF0123456789ABCDEF";
	char line[AT_PARSER_MAX_LINE_LEN];

	zassert_equal(strlen(lower_hex), 64U);
	zassert_equal(strlen(upper_hex), 64U);

	/* FR-19/FR-20: the PSK rule is empty or 8..63 characters; a
	 * 64-character hex WPA key is an argument error, not silently
	 * accepted.
	 */
	snprintf(line, sizeof(line), "AT+CWJAP=\"net\",\"%s\"", lower_hex);
	zassert_equal(parse(line, &command), AT_PARSE_ERROR_ARGUMENT);

	snprintf(line, sizeof(line), "AT+CWJAP=\"net\",\"%s\"", upper_hex);
	zassert_equal(parse(line, &command), AT_PARSE_ERROR_ARGUMENT);
}

ZTEST(at_parser, test_malformed_join)
{
	struct at_command command;

	zassert_equal(parse("AT+CWJAP=\"net\"", &command),
		      AT_PARSE_ERROR_SYNTAX);
	zassert_equal(parse("AT+CWJAP=\"net\",\"12345678\"X", &command),
		      AT_PARSE_ERROR_SYNTAX);
	zassert_equal(parse("AT+CWJAP=net,\"12345678\"", &command),
		      AT_PARSE_ERROR_SYNTAX);
}

ZTEST(at_parser, test_join_query)
{
	struct at_command command;

	zassert_equal(parse("AT+CWJAP?", &command), AT_PARSE_OK);
	zassert_equal(command.type, AT_COMMAND_JOIN_QUERY);
	zassert_equal(parse("at+cwjap?", &command), AT_PARSE_OK);
	zassert_equal(command.type, AT_COMMAND_JOIN_QUERY);
}

ZTEST(at_parser, test_nettest_valid)
{
	struct at_command command;

	zassert_equal(parse("AT+NETTEST=\"1.1.1.1\",443", &command),
		      AT_PARSE_OK);
	zassert_equal(command.type, AT_COMMAND_NETTEST);
	zassert_true(command.nettest_valid);
	zassert_str_equal(command.nettest_ip, "1.1.1.1");
	zassert_equal(command.nettest_port, 443);

	zassert_equal(parse("at+nettest=\"255.255.255.255\",1", &command),
		      AT_PARSE_OK);
	zassert_true(command.nettest_valid);
	zassert_str_equal(command.nettest_ip, "255.255.255.255");
	zassert_equal(command.nettest_port, 1);

	zassert_equal(parse("AT+NETTEST=\"192.168.11.1\",65535", &command),
		      AT_PARSE_OK);
	zassert_true(command.nettest_valid);
	zassert_equal(command.nettest_port, 65535);
}

ZTEST(at_parser, test_nettest_bad_ip)
{
	struct at_command command;

	zassert_equal(parse("AT+NETTEST=\"1.1.1\",443", &command),
		      AT_PARSE_OK);
	zassert_false(command.nettest_valid);

	zassert_equal(parse("AT+NETTEST=\"999.1.1.1\",443", &command),
		      AT_PARSE_OK);
	zassert_false(command.nettest_valid);

	zassert_equal(parse("AT+NETTEST=\"abc\",443", &command),
		      AT_PARSE_OK);
	zassert_false(command.nettest_valid);

	zassert_equal(parse("AT+NETTEST=\"\",443", &command), AT_PARSE_OK);
	zassert_false(command.nettest_valid);

	zassert_equal(parse("AT+NETTEST=\"1.1.1.1.1\",443", &command),
		      AT_PARSE_OK);
	zassert_false(command.nettest_valid);
}

ZTEST(at_parser, test_nettest_port_bounds)
{
	struct at_command command;

	zassert_equal(parse("AT+NETTEST=\"1.1.1.1\",0", &command),
		      AT_PARSE_OK);
	zassert_false(command.nettest_valid);

	zassert_equal(parse("AT+NETTEST=\"1.1.1.1\",65536", &command),
		      AT_PARSE_OK);
	zassert_false(command.nettest_valid);

	zassert_equal(parse("AT+NETTEST=\"1.1.1.1\",999999", &command),
		      AT_PARSE_OK);
	zassert_false(command.nettest_valid);

	zassert_equal(parse("AT+NETTEST=\"1.1.1.1\",", &command),
		      AT_PARSE_OK);
	zassert_false(command.nettest_valid);

	zassert_equal(parse("AT+NETTEST=\"1.1.1.1\",-1", &command),
		      AT_PARSE_OK);
	zassert_false(command.nettest_valid);
}

ZTEST(at_parser, test_nettest_missing_quotes)
{
	struct at_command command;

	zassert_equal(parse("AT+NETTEST=1.1.1.1,443", &command),
		      AT_PARSE_OK);
	zassert_false(command.nettest_valid);

	zassert_equal(parse("AT+NETTEST=\"1.1.1.1,443", &command),
		      AT_PARSE_OK);
	zassert_false(command.nettest_valid);

	zassert_equal(parse("AT+NETTEST=\"1.1.1.1\",443X", &command),
		      AT_PARSE_OK);
	zassert_false(command.nettest_valid);

	zassert_equal(parse("AT+NETTEST", &command), AT_PARSE_OK);
	zassert_false(command.nettest_valid);
}

ZTEST(at_parser, test_nettest_command_token_boundaries)
{
	struct at_command command;

	zassert_equal(parse("AT+NETTEST=\"192.0.2.1\",443", &command),
		      AT_PARSE_OK);
	zassert_equal(command.type, AT_COMMAND_NETTEST);
	zassert_true(command.nettest_valid);
	zassert_str_equal(command.nettest_ip, "192.0.2.1");
	zassert_equal(command.nettest_port, 443);

	zassert_equal(parse("at+nettest=\"192.0.2.1\",443", &command),
		      AT_PARSE_OK);
	zassert_equal(command.type, AT_COMMAND_NETTEST);
	zassert_true(command.nettest_valid);

	/* FR-30: only the exact token followed by '=' or end-of-line is
	 * NETTEST; other suffixes are unknown commands, not BAD_ARGS.
	 */
	zassert_equal(parse("AT+NETTESTX=\"192.0.2.1\",443", &command),
		      AT_PARSE_ERROR_SYNTAX);
	zassert_equal(parse("AT+NETTEST?", &command),
		      AT_PARSE_ERROR_SYNTAX);
	zassert_equal(parse("AT+NETTESTFOO", &command),
		      AT_PARSE_ERROR_SYNTAX);
	zassert_equal(parse("AT+NETTEST1=\"192.0.2.1\",443", &command),
		      AT_PARSE_ERROR_SYNTAX);

	/* FR-30: bare AT+NETTEST and AT+NETTEST= parse as NETTEST with invalid
	 * arguments, so the FSM answers BAD_ARGS rather than unknown command.
	 */
	zassert_equal(parse("AT+NETTEST", &command), AT_PARSE_OK);
	zassert_equal(command.type, AT_COMMAND_NETTEST);
	zassert_false(command.nettest_valid);
	zassert_equal(parse("AT+NETTEST=", &command), AT_PARSE_OK);
	zassert_equal(command.type, AT_COMMAND_NETTEST);
	zassert_false(command.nettest_valid);
}

static uint32_t stress_next(uint32_t *state)
{
	uint32_t x = *state;

	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	*state = x;

	return x;
}

struct guarded_command {
	uint8_t before[16];
	struct at_command command;
	uint8_t after[16];
};

ZTEST(at_parser, test_stress_malformed_inputs_stay_bounded)
{
	static const char *const templates[] = {
		"AT", "ATE0", "ATE1", "ATI", "ATZ",
		"AT+CWJAP=\"net\",\"12345678\"",
		"AT+CWJAP?",
		"ATD*99#", "ATDT ppp", "ATH",
		"AT+NETTEST=\"192.0.2.1\",443",
		"AT+NETTEST", "AT+NETTEST=",
		"at+cwjap=\"Mixed\",\"PaSsWoRd\"",
		"at+nettest=\"10.0.0.1\",1",
	};
	static const char *const prefixes[] = {
		"AT+CWJAP=\"", "AT+NETTEST=\"", "AT+NETTEST",
		"AT", "ATD", "AT+CWJAP?", "at+cwjap=",
	};
	static const char alphabet[] =
		"\"\\=,.*#?+ATDd0123456789 ntp";
	uint32_t rng = 0x12345678U;
	uint8_t line[192];
	uint8_t snapshot[sizeof(line)];

	for (size_t iter = 0U; iter < 4000U; iter++) {
		struct guarded_command guarded;
		enum at_parse_result result;
		const struct at_command *cmd = &guarded.command;
		size_t len;
		uint32_t mode = stress_next(&rng) % 3U;

		if (mode == 0U) {
			len = (size_t)(stress_next(&rng) % sizeof(line));
			for (size_t i = 0U; i < len; i++) {
				line[i] = (uint8_t)(stress_next(&rng) & 0xFFU);
			}
		} else if (mode == 1U) {
			const char *tmpl = templates[stress_next(&rng) %
						     (sizeof(templates) /
						      sizeof(templates[0]))];
			size_t tlen = strlen(tmpl);
			uint32_t op = stress_next(&rng) % 4U;

			memcpy(line, tmpl, tlen);
			len = tlen;
			if (op == 0U) {
				len = (size_t)(stress_next(&rng) %
					       (tlen + 1U));
			} else if (op == 1U) {
				size_t extra = stress_next(&rng) % 140U;
				size_t room = sizeof(line) - 1U - len;

				if (extra > room) {
					extra = room;
				}
				for (size_t i = 0U; i < extra; i++) {
					line[len + i] = (uint8_t)
						alphabet[stress_next(&rng) %
							 (sizeof(alphabet) - 1U)];
				}
				len += extra;
			} else if (op == 2U) {
				size_t changes = stress_next(&rng) % 5U;

				for (size_t i = 0U;
				     i < changes && len > 0U; i++) {
					size_t pos = (size_t)(stress_next(&rng) %
							      len);

					line[pos] = (uint8_t)
						alphabet[stress_next(&rng) %
							 (sizeof(alphabet) - 1U)];
				}
			} else {
				/* Append one truncated copy of the template to
				 * keep stress lines bounded and combined.
				 */
				size_t room = sizeof(line) - 1U - len;

				if (tlen > room) {
					tlen = room;
				}
				memcpy(line + len, tmpl, tlen);
				len += tlen;
			}
		} else {
			const char *prefix = prefixes[stress_next(&rng) %
						      (sizeof(prefixes) /
						       sizeof(prefixes[0]))];
			size_t plen = strlen(prefix);
			size_t extra = stress_next(&rng) % 150U;
			size_t room = sizeof(line) - 1U - plen;

			if (extra > room) {
				extra = room;
			}
			memcpy(line, prefix, plen);
			for (size_t i = 0U; i < extra; i++) {
				line[plen + i] = (uint8_t)
					alphabet[stress_next(&rng) %
						 (sizeof(alphabet) - 1U)];
			}
			len = plen + extra;
		}

		for (size_t i = len; i < sizeof(line); i++) {
			line[i] = 0xE7U;
		}
		memcpy(snapshot, line, sizeof(line));

		memset(guarded.before, 0xA5, sizeof(guarded.before));
		memset(&guarded.command, 0xCC, sizeof(guarded.command));
		memset(guarded.after, 0x5A, sizeof(guarded.after));

		result = at_parse_line((const char *)line, len,
				       &guarded.command);

		zassert_true(result == AT_PARSE_OK ||
			     result == AT_PARSE_ERROR_SYNTAX ||
			     result == AT_PARSE_ERROR_TOO_LONG ||
			     result == AT_PARSE_ERROR_ARGUMENT,
			     "unknown parse result %d", (int)result);
		zassert_equal(result == AT_PARSE_ERROR_TOO_LONG,
			      len > AT_PARSER_MAX_LINE_LEN,
			      "too-long classification mismatch");
		if (len == 0U) {
			zassert_equal(result, AT_PARSE_ERROR_SYNTAX);
		}
		for (size_t i = 0U; i < sizeof(guarded.before); i++) {
			zassert_equal(guarded.before[i], 0xA5U,
				      "write before command buffer");
		}
		for (size_t i = 0U; i < sizeof(guarded.after); i++) {
			zassert_equal(guarded.after[i], 0x5AU,
				      "write after command buffer");
		}
		zassert_mem_equal(line, snapshot, sizeof(line),
				  "parser modified input line");

		if (result == AT_PARSE_OK) {
			zassert_true(cmd->type >= AT_COMMAND_NONE &&
				     cmd->type <= AT_COMMAND_NETTEST,
				     "invalid command type %d",
				     (int)cmd->type);
			zassert_true(cmd->ssid_len <=
				     AT_PARSER_MAX_SSID_LEN);
			zassert_true(cmd->psk_len <=
				     AT_PARSER_MAX_PSK_LEN);
			zassert_equal(cmd->ssid[cmd->ssid_len], '\0');
			zassert_equal(cmd->psk[cmd->psk_len], '\0');
			zassert_not_null(memchr(cmd->ssid, '\0',
						sizeof(cmd->ssid)));
			zassert_not_null(memchr(cmd->psk, '\0',
						sizeof(cmd->psk)));
			if (cmd->type == AT_COMMAND_JOIN) {
				zassert_true(cmd->psk_len == 0U ||
					     (cmd->psk_len >=
						      AT_PARSER_MIN_PSK_LEN &&
					      cmd->psk_len <=
						      AT_PARSER_MAX_PSK_LEN));
			} else {
				zassert_equal(cmd->ssid_len, 0U);
				zassert_equal(cmd->psk_len, 0U);
			}
			if (cmd->type == AT_COMMAND_NETTEST) {
				zassert_not_null(memchr(cmd->nettest_ip, '\0',
							sizeof(cmd->nettest_ip)));
				zassert_equal(
					cmd->nettest_ip[AT_PARSER_MAX_IP_LEN],
					'\0');
				if (cmd->nettest_valid) {
					zassert_not_equal(cmd->nettest_port,
							  0U);
					zassert_true(cmd->nettest_ip[0] != '\0');
				} else {
					zassert_equal(cmd->nettest_port, 0U);
				}
			} else {
				zassert_false(cmd->nettest_valid);
				zassert_equal(cmd->nettest_port, 0U);
			}
		} else {
			zassert_equal(cmd->type, AT_COMMAND_NONE);
			zassert_equal(cmd->ssid_len, 0U);
			zassert_equal(cmd->psk_len, 0U);
			zassert_false(cmd->nettest_valid);
			zassert_equal(cmd->nettest_port, 0U);
		}
	}
}

ZTEST_SUITE(at_parser, NULL, NULL, NULL, NULL, NULL);
