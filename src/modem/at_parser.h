/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

/**
 * @file at_parser.h
 * @brief AT command parser interface for the modem command port.
 */

#ifndef ESP_PPP_AT_PARSER_H
#define ESP_PPP_AT_PARSER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/** @brief Maximum AT command line length in bytes. */
#define AT_PARSER_MAX_LINE_LEN 128U
/** @brief Maximum SSID length in bytes. */
#define AT_PARSER_MAX_SSID_LEN 32U
/** @brief Minimum non-empty PSK length in characters. */
#define AT_PARSER_MIN_PSK_LEN 8U
/** @brief Maximum PSK length in characters. */
#define AT_PARSER_MAX_PSK_LEN 63U
/** @brief Maximum dotted-quad IPv4 text length ("255.255.255.255"). */
#define AT_PARSER_MAX_IP_LEN 15U

/** @brief Parsed AT command types. */
enum at_command_type {
	AT_COMMAND_NONE = 0, /**< No command (or parser failure). */
	AT_COMMAND_AT, /**< `AT` presence check. */
	AT_COMMAND_ECHO_OFF, /**< `ATE0` echo disable. */
	AT_COMMAND_ECHO_ON, /**< `ATE1` echo enable. */
	AT_COMMAND_INFO, /**< `ATI` identification. */
	AT_COMMAND_RESET, /**< `ATZ` reset to command defaults. */
	AT_COMMAND_JOIN, /**< `AT+CWJAP` join request. */
	AT_COMMAND_JOIN_QUERY, /**< `AT+CWJAP?` join status query. */
	AT_COMMAND_DIAL, /**< `ATD` dial request. */
	AT_COMMAND_HANGUP, /**< `ATH` hang-up request. */
	AT_COMMAND_NETTEST, /**< `AT+NETTEST` reachability probe request. */
};

/** @brief AT parser result codes. */
enum at_parse_result {
	AT_PARSE_OK = 0, /**< Command parsed successfully. */
	AT_PARSE_ERROR_SYNTAX = -1, /**< Unknown command or malformed syntax. */
	AT_PARSE_ERROR_TOO_LONG = -2, /**< Line exceeds AT_PARSER_MAX_LINE_LEN. */
	AT_PARSE_ERROR_ARGUMENT = -3, /**< Argument violates the command contract. */
};

/** @brief Parsed AT command and its arguments. */
struct at_command {
	enum at_command_type type; /**< Parsed command type. */
	/** NUL-terminated SSID; length excludes the terminator. For JOIN, an
	 * empty value requests the stored credentials
	 * (docs/05-interface-specification.md).
	 */
	char ssid[AT_PARSER_MAX_SSID_LEN + 1U];
	size_t ssid_len; /**< SSID length in bytes. */
	char psk[AT_PARSER_MAX_PSK_LEN + 1U]; /**< NUL-terminated PSK. */
	size_t psk_len; /**< PSK length in bytes. */
	/** NETTEST dotted-quad text. */
	char nettest_ip[AT_PARSER_MAX_IP_LEN + 1U];
	uint16_t nettest_port; /**< NETTEST TCP port. */
	/** True only when the NETTEST IP and port arguments are valid; the FSM
	 * maps false to `+NETTEST:FAIL,BAD_ARGS` followed by `ERROR`.
	 */
	bool nettest_valid;
};

/**
 * @brief Parse one AT command line without its CR/LF terminator.
 *
 * Command names are matched case-insensitively; SSID and PSK values keep
 * their original case. SSID and PSK values may not contain a double quote
 * or backslash. @p command is cleared and initialised even when parsing
 * fails, unless it is NULL.
 *
 * @param line AT command text without CR/LF.
 * @param len Length of @p line in bytes.
 * @param command Structure populated with the parsed command.
 * @return AT_PARSE_OK on success, or a negative @ref at_parse_result code.
 */
enum at_parse_result at_parse_line(const char *line, size_t len,
				   struct at_command *command);

#endif
