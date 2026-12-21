/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

/**
 * @file at_parser.c
 * @brief AT command parser for the modem command port.
 */

#include "at_parser.h"

#include <stdbool.h>
#include <string.h>

#include <zephyr/net/net_ip.h>
#include <zephyr/net/socket.h>

#define AT_CWJAP_PREFIX "at+cwjap="
#define AT_CWJAP_PREFIX_LEN (sizeof(AT_CWJAP_PREFIX) - 1U)
#define AT_CWJAP_QUERY "at+cwjap?"
#define AT_NETTEST_PREFIX "at+nettest"
#define AT_NETTEST_PREFIX_LEN (sizeof(AT_NETTEST_PREFIX) - 1U)
#define AT_NETTEST_PORT_MAX 65535U

/**
 * @brief Convert one ASCII uppercase letter to lowercase.
 *
 * @param c Character to convert.
 * @return Lowercase character, or @p c unchanged when not A-Z.
 */
static char to_lower(char c)
{
	if (c >= 'A' && c <= 'Z') {
		return (char)(c - 'A' + 'a');
	}

	return c;
}

/**
 * @brief Compare a line to a lowercase literal, case-insensitively.
 *
 * @param line Line bytes to compare.
 * @param len Length of @p line.
 * @param literal Lowercase NUL-terminated literal.
 * @return True when lengths and all bytes match case-insensitively.
 */
static bool match_ci(const char *line, size_t len, const char *literal)
{
	size_t i;

	if (strlen(literal) != len) {
		return false;
	}

	for (i = 0U; i < len; i++) {
		if (to_lower(line[i]) != literal[i]) {
			return false;
		}
	}

	return true;
}

/**
 * @brief Check whether a line starts with a lowercase prefix.
 *
 * @param line Line bytes to inspect.
 * @param len Length of @p line.
 * @param prefix Lowercase NUL-terminated prefix.
 * @return True when @p line begins with @p prefix, case-insensitively.
 */
static bool starts_with_ci(const char *line, size_t len, const char *prefix)
{
	size_t prefix_len = strlen(prefix);
	size_t i;

	if (len < prefix_len) {
		return false;
	}

	for (i = 0U; i < prefix_len; i++) {
		if (to_lower(line[i]) != prefix[i]) {
			return false;
		}
	}

	return true;
}

/**
 * @brief Parse one double-quoted AT argument.
 *
 * Starts at @p *pos, requires an opening and closing double quote, and rejects
 * backslashes inside the value. On success, @p *value points into @p line and
 * @p *pos is advanced past the closing quote.
 *
 * @param line AT command line.
 * @param len Length of @p line.
 * @param pos Cursor position in @p line; updated on success.
 * @param value Receives a pointer to the value bytes.
 * @param value_len Receives the value length in bytes.
 * @return AT_PARSE_OK on success, or a syntax/argument error.
 */
static enum at_parse_result parse_quoted(const char *line, size_t len,
					 size_t *pos, const char **value,
					 size_t *value_len)
{
	size_t start;

	if (*pos >= len || line[*pos] != '"') {
		return AT_PARSE_ERROR_SYNTAX;
	}

	(*pos)++;
	start = *pos;
	while (*pos < len && line[*pos] != '"') {
		if (line[*pos] == '\\') {
			return AT_PARSE_ERROR_ARGUMENT;
		}
		(*pos)++;
	}

	if (*pos >= len) {
		return AT_PARSE_ERROR_SYNTAX;
	}

	*value = line + start;
	*value_len = *pos - start;
	(*pos)++;

	return AT_PARSE_OK;
}

/**
 * @brief Parse the arguments of an AT+CWJAP command.
 *
 * Accepts `"ssid","psk"` with an SSID of 1..32 bytes and an empty or
 * 8..63-byte PSK, rejecting empty-SSID-with-PSK and forbidden characters.
 * Fields are published only after the whole command validates.
 *
 * @param line AT command line starting with `at+cwjap=`.
 * @param len Length of @p line.
 * @param command Command structure to populate on success.
 * @return AT_PARSE_OK on success, or a negative @ref at_parse_result code.
 */
static enum at_parse_result parse_join(const char *line, size_t len,
				       struct at_command *command)
{
	size_t pos = AT_CWJAP_PREFIX_LEN;
	const char *ssid_value;
	const char *psk_value;
	size_t ssid_len;
	size_t psk_len;
	enum at_parse_result ret;

	ret = parse_quoted(line, len, &pos, &ssid_value, &ssid_len);
	if (ret != AT_PARSE_OK) {
		return ret;
	}

	if (ssid_len > AT_PARSER_MAX_SSID_LEN) {
		return AT_PARSE_ERROR_ARGUMENT;
	}

	if (pos >= len || line[pos] != ',') {
		return AT_PARSE_ERROR_SYNTAX;
	}

	pos++;
	ret = parse_quoted(line, len, &pos, &psk_value, &psk_len);
	if (ret != AT_PARSE_OK) {
		return ret;
	}

	if (psk_len != 0U &&
	    (psk_len < AT_PARSER_MIN_PSK_LEN ||
	     psk_len > AT_PARSER_MAX_PSK_LEN)) {
		return AT_PARSE_ERROR_ARGUMENT;
	}

	if (ssid_len == 0U && psk_len != 0U) {
		return AT_PARSE_ERROR_ARGUMENT;
	}

	if (pos != len) {
		return AT_PARSE_ERROR_SYNTAX;
	}

	/* Only publish fields after the whole command has been validated, so
	 * an error result leaves command initialised with empty fields.
	 */
	command->ssid_len = ssid_len;
	memcpy(command->ssid, ssid_value, ssid_len);
	command->ssid[ssid_len] = '\0';

	command->psk_len = psk_len;
	memcpy(command->psk, psk_value, psk_len);
	command->psk[psk_len] = '\0';

	command->type = AT_COMMAND_JOIN;
	return AT_PARSE_OK;
}

/**
 * @brief Parse an AT+NETTEST command token and its arguments.
 *
 * Accepts the exact token `AT+NETTEST` (optionally followed by
 * `="<ip>",<port>`). The exact token always yields AT_COMMAND_NETTEST with
 * AT_PARSE_OK; malformed arguments leave nettest_valid false so the FSM can
 * distinguish a busy probe from bad arguments.
 *
 * @param line AT command line starting with `at+nettest`.
 * @param len Length of @p line.
 * @param command Command structure to populate.
 * @return AT_PARSE_OK (including for valid token with bad arguments).
 */
static enum at_parse_result parse_nettest(const char *line, size_t len,
					  struct at_command *command)
{
	size_t pos = AT_NETTEST_PREFIX_LEN;
	size_t digits = 0U;
	unsigned long port = 0UL;
	const char *value;
	size_t value_len;
	struct net_in_addr addr;

	command->type = AT_COMMAND_NETTEST;
	command->nettest_valid = false;

	if (pos >= len || line[pos] != '=') {
		return AT_PARSE_OK;
	}

	pos++;
	if (parse_quoted(line, len, &pos, &value, &value_len) != AT_PARSE_OK ||
	    value_len == 0U || value_len > AT_PARSER_MAX_IP_LEN) {
		return AT_PARSE_OK;
	}

	memcpy(command->nettest_ip, value, value_len);
	command->nettest_ip[value_len] = '\0';

	if (pos >= len || line[pos] != ',') {
		return AT_PARSE_OK;
	}

	pos++;
	while (pos < len && line[pos] >= '0' && line[pos] <= '9') {
		if (digits >= 5U) {
			return AT_PARSE_OK;
		}

		port = port * 10UL + (unsigned long)(line[pos] - '0');
		digits++;
		pos++;
	}

	if (digits == 0U || pos != len || port == 0UL ||
	    port > AT_NETTEST_PORT_MAX) {
		return AT_PARSE_OK;
	}

	if (zsock_inet_pton(NET_AF_INET, command->nettest_ip, &addr) != 1) {
		return AT_PARSE_OK;
	}

	command->nettest_port = (uint16_t)port;
	command->nettest_valid = true;

	return AT_PARSE_OK;
}

/* Parse one AT command line without its CR/LF terminator. Clears command even
 * when parsing fails; lines longer than AT_PARSER_MAX_LINE_LEN return
 * AT_PARSE_ERROR_TOO_LONG.
 */
enum at_parse_result at_parse_line(const char *line, size_t len,
				   struct at_command *command)
{
	if (command == NULL) {
		return AT_PARSE_ERROR_SYNTAX;
	}

	memset(command, 0, sizeof(*command));
	command->type = AT_COMMAND_NONE;

	if (line == NULL || len == 0U) {
		return AT_PARSE_ERROR_SYNTAX;
	}

	if (len > AT_PARSER_MAX_LINE_LEN) {
		return AT_PARSE_ERROR_TOO_LONG;
	}

	if (match_ci(line, len, "at")) {
		command->type = AT_COMMAND_AT;
	} else if (match_ci(line, len, "ate0")) {
		command->type = AT_COMMAND_ECHO_OFF;
	} else if (match_ci(line, len, "ate1")) {
		command->type = AT_COMMAND_ECHO_ON;
	} else if (match_ci(line, len, "ati")) {
		command->type = AT_COMMAND_INFO;
	} else if (match_ci(line, len, "atz")) {
		command->type = AT_COMMAND_RESET;
	} else if (match_ci(line, len, AT_CWJAP_QUERY)) {
		command->type = AT_COMMAND_JOIN_QUERY;
	} else if (starts_with_ci(line, len, AT_CWJAP_PREFIX)) {
		return parse_join(line, len, command);
	} else if (starts_with_ci(line, len, AT_NETTEST_PREFIX) &&
		   (len == AT_NETTEST_PREFIX_LEN ||
		    line[AT_NETTEST_PREFIX_LEN] == '=')) {
		return parse_nettest(line, len, command);
	} else if (starts_with_ci(line, len, "atd")) {
		const char *rest = line + 3U;
		size_t rest_len = len - 3U;

		if (!match_ci(rest, rest_len, "*99#") &&
		    !match_ci(rest, rest_len, "t ppp")) {
			return AT_PARSE_ERROR_SYNTAX;
		}

		command->type = AT_COMMAND_DIAL;
	} else if (match_ci(line, len, "ath")) {
		command->type = AT_COMMAND_HANGUP;
	} else {
		return AT_PARSE_ERROR_SYNTAX;
	}

	return AT_PARSE_OK;
}
