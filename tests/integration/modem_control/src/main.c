/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

/*
 * Modem control integration suite (VS-IT-04).
 *
 * Runs the real control, FSM, parser, credential-store and logic modules with
 * fakes for UART, Wi-Fi, PPP, netprobe, NAT, LED and credential persistence.
 * Protects command-mode gating, join coalescing and deadlines, quiet boot
 * joins, NETTEST busy/result handling, teardown ordering, best-effort
 * persistence failure behaviour and boot Wi-Fi state queries.
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/net/net_if.h>
#include <zephyr/sys/printk.h>
#include <zephyr/logging/log.h>
#include <zephyr/logging/log_backend.h>
#include <zephyr/logging/log_backend_std.h>
#include <zephyr/logging/log_output.h>
#include <zephyr/ztest.h>

#include "cred_store.h"
#include "led.h"
#include "modem_control.h"
#include "modem_fsm.h"
#include "modem_uart.h"
#include "nat.h"
#include "netprobe.h"
#include "ppp_server.h"
#include "wifi_sta.h"

#define TX_CAP 4096
#define RX_CAP 1024
#define LOG_CAPTURE_MAX 2048U

static char tx_buf[TX_CAP];
static size_t tx_len;

static char log_capture[LOG_CAPTURE_MAX];
static size_t log_capture_len;
static bool log_capture_enabled;

static int log_capture_out(uint8_t *data, size_t length, void *ctx)
{
	ARG_UNUSED(ctx);

	if (log_capture_enabled) {
		for (size_t i = 0U; i < length; i++) {
			if (log_capture_len + 1U < sizeof(log_capture)) {
				log_capture[log_capture_len++] = (char)data[i];
				log_capture[log_capture_len] = '\0';
			}
		}
	}

	return (int)length;
}

static uint8_t log_capture_output_buf[1];

LOG_OUTPUT_DEFINE(log_output_capture, log_capture_out, log_capture_output_buf,
		  sizeof(log_capture_output_buf));

static void log_capture_process(const struct log_backend *const backend,
				union log_msg_generic *msg)
{
	uint32_t flags = log_backend_std_get_flags();

	ARG_UNUSED(backend);

	log_format_func_t_get(LOG_OUTPUT_TEXT)(&log_output_capture, &msg->log,
					       flags);
}

static void log_capture_init(const struct log_backend *const backend)
{
	ARG_UNUSED(backend);
}

static void log_capture_panic(const struct log_backend *const backend)
{
	ARG_UNUSED(backend);
}

static const struct log_backend_api log_capture_api = {
	.process = log_capture_process,
	.init = log_capture_init,
	.panic = log_capture_panic,
};

LOG_BACKEND_DEFINE(log_backend_capture, log_capture_api, true);

static void log_capture_reset(void)
{
	log_capture_len = 0U;
	log_capture[0] = '\0';
	log_capture_enabled = true;
}

static const char *log_capture_stop(void)
{
	log_capture_enabled = false;

	return log_capture;
}

static uint8_t rx_buf[RX_CAP];
static size_t rx_head;
static size_t rx_tail;
static bool fake_uart_overflow;
static int uart_init_result;
static int uart_init_calls;
static int uart_reset_calls;
static int uart_rx_start_calls;
static int uart_rx_stop_calls;
static int uart_overflow_take_calls;
static modem_uart_rx_cb_t uart_rx_cb;

static wifi_sta_event_callback_t wifi_cb;
static int wifi_join_result;
static int wifi_join_calls;
static int wifi_disconnect_calls;
static int wifi_query_result;
static int wifi_query_calls;
static bool wifi_query_assoc;
static bool wifi_query_ip;
/* Fake Wi-Fi interface presence; modem_control_init() and its boot query
 * only check the returned pointer for NULL.
 */
static uint8_t fake_wifi_iface;
static bool fake_wifi_iface_present = true;
static char wifi_gw_value[16];
static enum wifi_sta_stage wifi_stage_value;
static char wifi_last_ssid[AT_PARSER_MAX_SSID_LEN + 1U];
static char wifi_last_psk[AT_PARSER_MAX_PSK_LEN + 1U];
static bool stale_wifi_event_on_disconnect;

static ppp_server_phase_dead_cb_t ppp_cb;
static int ppp_start_result;
static int ppp_start_calls;
static int ppp_stop_result;
static int ppp_stop_calls;

static netprobe_done_cb_t netprobe_done_cb;
static int netprobe_init_calls;
static bool netprobe_start_result;
static int netprobe_start_calls;
static bool netprobe_busy_value;
static bool netprobe_take_result_value;
static enum netprobe_reason netprobe_take_reason;
static char netprobe_last_ip[32];
static uint16_t netprobe_last_port;

static int nat_stop_calls;

/* Ordered hook trace for UART/PPP/NAT teardown assertions. */
static int trace_seq;
static int trace_rx_stop_seq;
static int trace_nat_stop_seq;
static int trace_ppp_stop_seq;
static int trace_rx_reset_seq;
static int trace_rx_start_seq;

static int led_calls;
static enum led_state last_led;

static bool cred_present;
static int cred_load_result;
static int cred_save_result;
static int cred_save_calls;
static const char *cred_ssid = "net";
static const char *cred_psk = "password1";

static void fake_wifi_event(enum wifi_sta_event event);

static void tx_clear(void)
{
	tx_len = 0U;
	tx_buf[0] = '\0';
}

static void tx_append(const char *data, size_t len)
{
	size_t room = sizeof(tx_buf) - 1U - tx_len;

	if (len > room) {
		len = room;
	}
	memcpy(tx_buf + tx_len, data, len);
	tx_len += len;
	tx_buf[tx_len] = '\0';
}

static bool tx_has_suffix(const char *suffix)
{
	size_t len = strlen(suffix);

	return tx_len >= len && memcmp(tx_buf + tx_len - len, suffix, len) == 0;
}

static void wait_tx_suffix(const char *suffix)
{
	int64_t end = k_uptime_get() + 3000;

	while (!tx_has_suffix(suffix)) {
		if (k_uptime_get() >= end) {
			zassert_unreachable("timeout waiting for \"%s\"; got \"%s\"",
					    suffix, tx_buf);
		}
		k_sleep(K_MSEC(1));
	}
}

static void wait_int_at_least(volatile int *value, int target,
			      const char *what)
{
	int64_t end = k_uptime_get() + 3000;

	while (*value < target) {
		if (k_uptime_get() >= end) {
			zassert_unreachable("timeout waiting for %s", what);
		}
		k_sleep(K_MSEC(1));
	}
}

static void wait_led(enum led_state expected)
{
	int64_t end = k_uptime_get() + 3000;

	while (last_led != expected) {
		if (k_uptime_get() >= end) {
			zassert_unreachable("timeout waiting for LED state %d; got %d",
					    expected, last_led);
		}
		k_sleep(K_MSEC(1));
	}
}

static void wait_flag_false(volatile bool *flag, const char *what)
{
	int64_t end = k_uptime_get() + 3000;

	while (*flag) {
		if (k_uptime_get() >= end) {
			zassert_unreachable("timeout waiting for %s", what);
		}
		k_sleep(K_MSEC(1));
	}
}

static void fake_uart_push_bytes(const uint8_t *data, size_t len)
{
	zassert_true(rx_tail + len <= sizeof(rx_buf),
		     "fake UART RX queue overflow");
	memcpy(rx_buf + rx_tail, data, len);
	rx_tail += len;
}

static void fake_uart_inject(const char *text, bool overflow)
{
	size_t len = strlen(text);

	fake_uart_push_bytes((const uint8_t *)text, len);
	if (overflow) {
		fake_uart_overflow = true;
	}
	if (uart_rx_cb != NULL) {
		uart_rx_cb();
	}
}

static void send_line(const char *command)
{
	char line[160];

	zassert_true(snprintk(line, sizeof(line), "%s\r", command) <
		     (int)sizeof(line));
	fake_uart_inject(line, false);
}

static void select_echo_off(void)
{
	tx_clear();
	send_line("ATE0");
	wait_tx_suffix("OK\r\n");
	tx_clear();
}

static void reset_fakes_only(void)
{
	tx_clear();
	rx_head = 0U;
	rx_tail = 0U;
	fake_uart_overflow = false;
	uart_init_result = 0;
	uart_init_calls = 0;
	uart_reset_calls = 0;
	uart_rx_start_calls = 0;
	uart_rx_stop_calls = 0;
	uart_overflow_take_calls = 0;

	wifi_join_result = 0;
	wifi_join_calls = 0;
	wifi_disconnect_calls = 0;
	wifi_query_result = 0;
	wifi_query_calls = 0;
	wifi_query_assoc = false;
	wifi_query_ip = false;
	fake_wifi_iface_present = true;
	strcpy(wifi_gw_value, "0.0.0.0");
	wifi_stage_value = WIFI_STA_STAGE_NONE;
	memset(wifi_last_ssid, 0, sizeof(wifi_last_ssid));
	memset(wifi_last_psk, 0, sizeof(wifi_last_psk));
	stale_wifi_event_on_disconnect = false;

	ppp_start_result = 0;
	ppp_start_calls = 0;
	ppp_stop_result = 0;
	ppp_stop_calls = 0;

	netprobe_init_calls = 0;
	netprobe_start_result = true;
	netprobe_start_calls = 0;
	netprobe_busy_value = false;
	netprobe_take_result_value = false;
	netprobe_take_reason = NETPROBE_OK;
	memset(netprobe_last_ip, 0, sizeof(netprobe_last_ip));
	netprobe_last_port = 0U;

	nat_stop_calls = 0;
	trace_seq = 0;
	trace_rx_stop_seq = 0;
	trace_nat_stop_seq = 0;
	trace_ppp_stop_seq = 0;
	trace_rx_reset_seq = 0;
	trace_rx_start_seq = 0;
	led_calls = 0;
	last_led = LED_STATE_AWAIT_CREDS;

	cred_present = false;
	cred_load_result = 0;
	cred_save_result = 0;
	cred_save_calls = 0;
	cred_ssid = "net";
	cred_psk = "password1";
}

static void reset_case(void)
{
	k_sched_lock();
	reset_fakes_only();
	modem_control_test_reset();
	k_sched_unlock();
}

static void reset_case_with_stored_creds(void)
{
	k_sched_lock();
	reset_fakes_only();
	cred_present = true;
	modem_control_test_reset();
	k_sched_unlock();
}

static void join_wifi_ok(void)
{
	send_line("AT+CWJAP=\"new-net\",\"password1\"");
	wait_int_at_least(&wifi_join_calls, 1, "wifi join call");
	fake_wifi_event(WIFI_STA_JOINED);
	wait_tx_suffix("OK\r\n");
	wait_led(LED_STATE_WIFI_READY);
	tx_clear();
}

static void enter_data_ok(void)
{
	join_wifi_ok();
	send_line("ATD*99#");
	wait_tx_suffix("CONNECT\r\n");
	wait_led(LED_STATE_PPP_UP);
	tx_clear();
}

/* Fake modem UART */

int modem_uart_init(modem_uart_rx_cb_t rx_cb)
{
	uart_init_calls++;
	if (uart_init_result < 0) {
		return uart_init_result;
	}
	uart_rx_cb = rx_cb;
	return 0;
}

void modem_uart_rx_start(void)
{
	uart_rx_start_calls++;
	trace_rx_start_seq = ++trace_seq;
}

void modem_uart_rx_stop(void)
{
	uart_rx_stop_calls++;
	if (trace_rx_stop_seq == 0) {
		trace_rx_stop_seq = ++trace_seq;
	}
}

void modem_uart_rx_reset(void)
{
	uart_reset_calls++;
	trace_rx_reset_seq = ++trace_seq;
	rx_head = 0U;
	rx_tail = 0U;
	fake_uart_overflow = false;
}

int modem_uart_read(uint8_t *byte)
{
	if (rx_head >= rx_tail) {
		return 0;
	}
	*byte = rx_buf[rx_head++];
	return 1;
}

bool modem_uart_rx_overflow_take(void)
{
	uart_overflow_take_calls++;
	if (!fake_uart_overflow) {
		return false;
	}
	fake_uart_overflow = false;
	return true;
}

void modem_uart_write(const char *data, size_t len)
{
	tx_append(data, len);
}

/* Fake Wi-Fi station */

int wifi_sta_join(const char *ssid, const char *psk)
{
	wifi_join_calls++;
	snprintk(wifi_last_ssid, sizeof(wifi_last_ssid), "%s", ssid);
	snprintk(wifi_last_psk, sizeof(wifi_last_psk), "%s", psk);
	return wifi_join_result;
}

int wifi_sta_disconnect_iface(void)
{
	wifi_disconnect_calls++;
	if (stale_wifi_event_on_disconnect) {
		stale_wifi_event_on_disconnect = false;
		fake_wifi_event(WIFI_STA_JOINED);
	}
	return 0;
}

void wifi_sta_set_event_callback(wifi_sta_event_callback_t callback)
{
	wifi_cb = callback;
}

struct net_if *__wrap_net_if_get_wifi_sta(void)
{
	return fake_wifi_iface_present ? (struct net_if *)&fake_wifi_iface
				       : NULL;
}

int wifi_sta_query(bool *associated, bool *ip_up)
{
	wifi_query_calls++;
	if (wifi_query_result < 0) {
		return wifi_query_result;
	}
	*associated = wifi_query_assoc;
	*ip_up = wifi_query_ip;
	return 0;
}

int wifi_sta_gateway(char *buf, size_t len)
{
	snprintk(buf, len, "%s", wifi_gw_value);
	return 0;
}

enum wifi_sta_stage wifi_sta_last_stage(void)
{
	return wifi_stage_value;
}

static void fake_wifi_event(enum wifi_sta_event event)
{
	zassert_not_null(wifi_cb);
	wifi_cb(event);
}

/* Fake PPP server */

void ppp_server_set_phase_dead_callback(ppp_server_phase_dead_cb_t cb)
{
	ppp_cb = cb;
}

int ppp_server_start(void)
{
	ppp_start_calls++;
	return ppp_start_result;
}

int ppp_server_stop(void)
{
	ppp_stop_calls++;
	trace_ppp_stop_seq = ++trace_seq;
	return ppp_stop_result;
}

/* Fake netprobe */

void netprobe_init(void)
{
	netprobe_init_calls++;
}

void netprobe_set_done_callback(netprobe_done_cb_t callback)
{
	netprobe_done_cb = callback;
}

bool netprobe_start(const char *ip, uint16_t port)
{
	netprobe_start_calls++;
	snprintk(netprobe_last_ip, sizeof(netprobe_last_ip), "%s", ip);
	netprobe_last_port = port;
	if (netprobe_start_result) {
		netprobe_busy_value = true;
	}
	return netprobe_start_result;
}

bool netprobe_is_busy(void)
{
	return netprobe_busy_value;
}

const char *netprobe_reason_str(enum netprobe_reason reason)
{
	switch (reason) {
	case NETPROBE_OK:
		return "OK";
	case NETPROBE_NO_IP:
		return "NO_IP";
	case NETPROBE_NO_GATEWAY:
		return "NO_GATEWAY";
	case NETPROBE_CONNECT_TIMEOUT:
		return "CONNECT_TIMEOUT";
	case NETPROBE_CONNECT_REFUSED:
		return "CONNECT_REFUSED";
	case NETPROBE_CONNECT_FAILED:
	default:
		return "CONNECT_FAILED";
	}
}

bool netprobe_take_result(enum netprobe_reason *reason)
{
	if (!netprobe_take_result_value) {
		return false;
	}
	*reason = netprobe_take_reason;
	netprobe_take_result_value = false;
	netprobe_busy_value = false;
	return true;
}

/* Fake NAT and LED */

int nat_stop(void)
{
	nat_stop_calls++;
	trace_nat_stop_seq = ++trace_seq;
	return 0;
}

void led_set_state(enum led_state state)
{
	led_calls++;
	last_led = state;
}

/* Fake credential backend */

static int fake_cred_load(char *ssid, size_t ssid_size, char *psk,
			  size_t psk_size)
{
	if (cred_load_result < 0) {
		return cred_load_result;
	}
	if (!cred_present) {
		ssid[0] = '\0';
		psk[0] = '\0';
		return 0;
	}
	snprintk(ssid, ssid_size, "%s", cred_ssid);
	snprintk(psk, psk_size, "%s", cred_psk);
	return 0;
}

static int fake_cred_save(const char *ssid, const char *psk)
{
	ARG_UNUSED(ssid);
	ARG_UNUSED(psk);

	cred_save_calls++;
	return cred_save_result;
}

static const struct cred_store_ops fake_cred_ops = {
	.load = fake_cred_load,
	.save = fake_cred_save,
};

const struct cred_store_ops *cred_store_settings_ops(void)
{
	return &fake_cred_ops;
}

static void *modem_control_setup(void)
{
	reset_fakes_only();
	zassert_ok(modem_control_init());
	return NULL;
}

ZTEST(modem_control, test_rx_overflow_recovery)
{
	int takes_before;

	reset_case();
	select_echo_off();
	takes_before = uart_overflow_take_calls;

	fake_uart_inject("AT+CWJAP=\"partial\"\r", true);
	wait_tx_suffix("ERROR\r\n");
	zassert_str_equal(tx_buf, "ERROR\r\n");
	zassert_equal(wifi_join_calls, 0);
	zassert_equal(uart_overflow_take_calls, takes_before + 1);

	tx_clear();
	send_line("AT");
	wait_tx_suffix("OK\r\n");
	zassert_str_equal(tx_buf, "OK\r\n");
	zassert_equal(wifi_join_calls, 0);
}

ZTEST(modem_control, test_join_deadline_timeout)
{
	reset_case();
	select_echo_off();
	wifi_query_assoc = false;
	wifi_query_ip = false;

	send_line("AT+CWJAP=\"new-net\",\"password1\"");
	wait_int_at_least(&wifi_join_calls, 1, "wifi join call");
	zassert_equal(wifi_query_calls, 0);
	zassert_equal(tx_len, 0U);

	wait_tx_suffix("+CWJAP:FAIL,timeout\r\nERROR\r\n");
	wait_int_at_least(&wifi_disconnect_calls, 1,
			  "disconnect after deadline");
	wait_led(LED_STATE_AWAIT_CREDS);
	zassert_str_equal(wifi_last_ssid, "new-net");
	zassert_str_equal(wifi_last_psk, "password1");
	zassert_true(wifi_query_calls >= 1);
	zassert_str_equal(tx_buf, "+CWJAP:FAIL,timeout\r\nERROR\r\n");

	tx_clear();
	send_line("AT");
	wait_tx_suffix("OK\r\n");
}

ZTEST(modem_control, test_join_deadline_dhcp)
{
	reset_case();
	select_echo_off();
	wifi_query_result = 0;
	wifi_query_assoc = true;
	wifi_query_ip = false;

	send_line("AT+CWJAP=\"new-net\",\"password1\"");
	wait_int_at_least(&wifi_join_calls, 1, "wifi join call");
	wait_tx_suffix("+CWJAP:FAIL,dhcp\r\nERROR\r\n");
	wait_int_at_least(&wifi_disconnect_calls, 1,
			  "disconnect after deadline");
	wait_led(LED_STATE_AWAIT_CREDS);
	zassert_str_equal(tx_buf, "+CWJAP:FAIL,dhcp\r\nERROR\r\n");
}

ZTEST(modem_control, test_join_deadline_not_before_expiry)
{
	int64_t started;
	int64_t elapsed;

	reset_case();
	select_echo_off();

	send_line("AT+CWJAP=\"new-net\",\"password1\"");
	wait_int_at_least(&wifi_join_calls, 1, "wifi join call");
	started = k_uptime_get();
	k_sleep(K_MSEC(80));
	zassert_equal(tx_len, 0U, "join failed before the deadline");
	zassert_equal(wifi_disconnect_calls, 0);

	wait_tx_suffix("+CWJAP:FAIL,timeout\r\nERROR\r\n");
	elapsed = k_uptime_get() - started;
	wait_int_at_least(&wifi_disconnect_calls, 1,
			  "disconnect after deadline");
	wait_led(LED_STATE_AWAIT_CREDS);
	zassert_true(elapsed >= 150,
		     "deadline fired too early: %lld ms", elapsed);
}

ZTEST(modem_control, test_ppp_start_failure_then_retry)
{
	reset_case();
	select_echo_off();

	send_line("AT+CWJAP=\"new-net\",\"password1\"");
	wait_int_at_least(&wifi_join_calls, 1, "wifi join call");
	fake_wifi_event(WIFI_STA_JOINED);
	wait_tx_suffix("OK\r\n");
	wait_led(LED_STATE_WIFI_READY);
	tx_clear();

	ppp_start_result = -EIO;
	send_line("ATD*99#");
	wait_tx_suffix("ERROR\r\n");
	zassert_str_equal(tx_buf, "ERROR\r\n");
	zassert_false(strstr(tx_buf, "CONNECT") != NULL);
	zassert_equal(ppp_start_calls, 1);
	zassert_equal(last_led, LED_STATE_WIFI_READY);

	tx_clear();
	send_line("AT");
	wait_tx_suffix("OK\r\n");
	tx_clear();

	ppp_start_result = 0;
	send_line("ATD*99#");
	wait_tx_suffix("CONNECT\r\n");
	zassert_equal(ppp_start_calls, 2);
	wait_led(LED_STATE_PPP_UP);

	tx_clear();
	send_line("AT");
	k_sleep(K_MSEC(40));
	zassert_equal(tx_len, 0U, "DATA mode must ignore AT commands");

	zassert_not_null(ppp_cb);
	ppp_cb();
	wait_tx_suffix("NO CARRIER\r\n");
	zassert_equal(ppp_stop_calls, 1);
	zassert_true(nat_stop_calls >= 1);
	zassert_equal(last_led, LED_STATE_PPP_LOST);

	tx_clear();
	send_line("AT");
	wait_tx_suffix("OK\r\n");
}

ZTEST(modem_control, test_boot_join_success_is_quiet)
{
	reset_case_with_stored_creds();
	tx_clear();

	k_sched_lock();
	modem_control_test_post_boot_join();
	k_sched_unlock();
	wait_int_at_least(&wifi_join_calls, 1, "boot join call");
	zassert_equal(tx_len, 0U);
	zassert_str_equal(wifi_last_ssid, "net");
	zassert_str_equal(wifi_last_psk, "password1");

	fake_wifi_event(WIFI_STA_JOINED);
	wait_led(LED_STATE_WIFI_READY);
	zassert_equal(tx_len, 0U, "quiet boot join must not send OK");

	tx_clear();
	send_line("AT");
	wait_tx_suffix("OK\r\n");
}

ZTEST(modem_control, test_boot_join_expiry_is_quiet)
{
	reset_case_with_stored_creds();
	tx_clear();
	wifi_query_assoc = false;

	k_sched_lock();
	modem_control_test_post_boot_join();
	k_sched_unlock();
	wait_int_at_least(&wifi_join_calls, 1, "boot join call");
	wait_int_at_least(&wifi_disconnect_calls, 1,
			  "disconnect after boot deadline");
	wait_led(LED_STATE_AWAIT_CREDS);
	zassert_equal(tx_len, 0U, "quiet boot join must not send ERROR");

	tx_clear();
	send_line("AT");
	wait_tx_suffix("OK\r\n");
}

ZTEST(modem_control, test_start_join_failure)
{
	reset_case();
	select_echo_off();
	wifi_join_result = -EIO;

	send_line("AT+CWJAP=\"new-net\",\"password1\"");
	wait_tx_suffix("+CWJAP:FAIL,assoc\r\nERROR\r\n");
	zassert_equal(wifi_join_calls, 1);
	zassert_equal(wifi_disconnect_calls, 0);
	zassert_str_equal(tx_buf, "+CWJAP:FAIL,assoc\r\nERROR\r\n");
	zassert_equal(last_led, LED_STATE_AWAIT_CREDS);

	tx_clear();
	send_line("AT");
	wait_tx_suffix("OK\r\n");
}

ZTEST(modem_control, test_duplicate_join_coalesces_success_once)
{
	reset_case_with_stored_creds();
	select_echo_off();

	send_line("AT+CWJAP=\"new-net\",\"new-pass\"");
	wait_int_at_least(&wifi_join_calls, 1, "wifi join call");
	zassert_equal(tx_len, 0U);

	send_line("AT+CWJAP=\"new-net\",\"new-pass\"");
	k_sleep(K_MSEC(20));
	zassert_equal(wifi_join_calls, 1);
	zassert_equal(tx_len, 0U, "duplicate join must not reply");
	zassert_equal(cred_save_calls, 0);

	fake_wifi_event(WIFI_STA_JOINED);
	wait_tx_suffix("OK\r\n");
	wait_led(LED_STATE_WIFI_READY);
	k_sleep(K_MSEC(20));
	zassert_str_equal(tx_buf, "OK\r\n");
	zassert_equal(cred_save_calls, 1);
	zassert_str_equal(wifi_last_ssid, "new-net");
	zassert_str_equal(wifi_last_psk, "new-pass");
}

ZTEST(modem_control, test_duplicate_join_coalesces_failure_once)
{
	reset_case_with_stored_creds();
	select_echo_off();

	send_line("AT+CWJAP=\"new-net\",\"new-pass\"");
	wait_int_at_least(&wifi_join_calls, 1, "wifi join call");
	zassert_equal(tx_len, 0U);

	send_line("AT+CWJAP=\"new-net\",\"new-pass\"");
	k_sleep(K_MSEC(20));
	zassert_equal(wifi_join_calls, 1);
	zassert_equal(tx_len, 0U, "duplicate join must not reply");

	wifi_stage_value = WIFI_STA_STAGE_ASSOC;
	fake_wifi_event(WIFI_STA_EXHAUSTED);
	wait_tx_suffix("+CWJAP:FAIL,assoc\r\nERROR\r\n");
	wait_led(LED_STATE_AWAIT_CREDS);
	k_sleep(K_MSEC(20));
	zassert_str_equal(tx_buf, "+CWJAP:FAIL,assoc\r\nERROR\r\n");
	zassert_equal(cred_save_calls, 0);
}

ZTEST(modem_control, test_duplicate_join_during_quiet_boot_join_answers_once)
{
	reset_case_with_stored_creds();
	select_echo_off();
	tx_clear();

	k_sched_lock();
	modem_control_test_post_boot_join();
	k_sched_unlock();
	wait_int_at_least(&wifi_join_calls, 1, "boot join call");
	zassert_equal(tx_len, 0U);

	send_line("AT+CWJAP=\"net\",\"password1\"");
	k_sleep(K_MSEC(20));
	zassert_equal(wifi_join_calls, 1);
	zassert_equal(tx_len, 0U, "duplicate boot join must not reply");

	fake_wifi_event(WIFI_STA_JOINED);
	wait_tx_suffix("OK\r\n");
	wait_led(LED_STATE_WIFI_READY);
	k_sleep(K_MSEC(20));
	zassert_str_equal(tx_buf, "OK\r\n");
	zassert_equal(cred_save_calls, 0);
}

ZTEST(modem_control, test_nettest_token_boundaries)
{
	reset_case();
	select_echo_off();

	send_line("AT+NETTESTX=\"192.0.2.5\",443");
	wait_tx_suffix("ERROR\r\n");
	zassert_str_equal(tx_buf, "ERROR\r\n");
	zassert_equal(netprobe_start_calls, 0);
	tx_clear();

	send_line("AT+NETTEST?");
	wait_tx_suffix("ERROR\r\n");
	zassert_str_equal(tx_buf, "ERROR\r\n");
	tx_clear();

	send_line("AT+NETTEST");
	wait_tx_suffix("+NETTEST:FAIL,BAD_ARGS\r\nERROR\r\n");
	zassert_str_equal(tx_buf, "+NETTEST:FAIL,BAD_ARGS\r\nERROR\r\n");
	tx_clear();

	send_line("AT+NETTEST=");
	wait_tx_suffix("+NETTEST:FAIL,BAD_ARGS\r\nERROR\r\n");
	zassert_str_equal(tx_buf, "+NETTEST:FAIL,BAD_ARGS\r\nERROR\r\n");
	zassert_equal(netprobe_start_calls, 0);

	tx_clear();
	send_line("AT");
	wait_tx_suffix("OK\r\n");
}

ZTEST(modem_control, test_join_success_with_persist_failure_replies_ok)
{
	const char *text;
	int save_calls;

	reset_case_with_stored_creds();
	select_echo_off();
	cred_save_result = -EIO;
	save_calls = cred_save_calls;
	log_capture_reset();

	send_line("AT+CWJAP=\"new-net\",\"new-pass\"");
	wait_int_at_least(&wifi_join_calls, 1, "wifi join call");
	fake_wifi_event(WIFI_STA_JOINED);
	wait_tx_suffix("OK\r\n");
	wait_led(LED_STATE_WIFI_READY);

	zassert_str_equal(tx_buf, "OK\r\n");
	zassert_equal(cred_save_calls, save_calls + 1);
	text = log_capture_stop();
	zassert_not_null(strstr(text, "credentials not persisted"),
			 "missing persistence failure log: %s", text);
	zassert_not_null(strstr(text, "SSID new-net"),
			 "missing SSID in log: %s", text);
	zassert_not_null(strstr(text, "-5"),
			 "missing error code in log: %s", text);
	zassert_not_null(strstr(text, "previous stored pair remains"),
			 "missing fallback note in log: %s", text);
	zassert_true(strstr(text, "new-pass") == NULL, "PSK leaked in log: %s",
		     text);

	/* The session uses the joined pair while the durable snapshot keeps the
	 * stored pair, so joining new-net again must issue a new join.
	 */
	tx_clear();
	send_line("AT+CWJAP=\"new-net\",\"new-pass\"");
	wait_int_at_least(&wifi_join_calls, 2,
			  "join after persistence failure");
	zassert_str_equal(wifi_last_ssid, "new-net");
	zassert_str_equal(wifi_last_psk, "new-pass");
}

ZTEST(modem_control, test_wifi_exhausted_stage_mapping)
{
	static const struct {
		enum wifi_sta_stage stage;
		const char *reason;
	} cases[] = {
		{WIFI_STA_STAGE_DHCP, "dhcp"},
		{WIFI_STA_STAGE_TIMEOUT, "timeout"},
		{WIFI_STA_STAGE_ASSOC, "assoc"},
		{WIFI_STA_STAGE_NONE, "assoc"},
	};
	size_t i;

	for (i = 0U; i < sizeof(cases) / sizeof(cases[0]); i++) {
		char expected[64];

		reset_case();
		select_echo_off();
		wifi_stage_value = cases[i].stage;
		send_line("AT+CWJAP=\"new-net\",\"password1\"");
		wait_int_at_least(&wifi_join_calls, 1, "wifi join call");

		fake_wifi_event(WIFI_STA_EXHAUSTED);
		snprintk(expected, sizeof(expected),
			 "+CWJAP:FAIL,%s\r\nERROR\r\n", cases[i].reason);
		wait_tx_suffix(expected);
		wait_led(LED_STATE_AWAIT_CREDS);
		zassert_str_equal(tx_buf, expected);

		tx_clear();
		send_line("AT");
		wait_tx_suffix("OK\r\n");
	}
}

ZTEST(modem_control, test_phase_dead_stop_errors_still_reclaim)
{
	static const int stop_results[] = {-ENODEV, -EIO};
	size_t i;

	for (i = 0U; i < sizeof(stop_results) / sizeof(stop_results[0]); i++) {
		int ppp_stops;
		int uart_resets;
		int rx_stops;
		int rx_starts;

		reset_case();
		select_echo_off();
		enter_data_ok();
		ppp_stop_result = stop_results[i];
		ppp_stops = ppp_stop_calls;
		uart_resets = uart_reset_calls;
		rx_stops = uart_rx_stop_calls;
		rx_starts = uart_rx_start_calls;

		zassert_not_null(ppp_cb);
		ppp_cb();
		wait_tx_suffix("NO CARRIER\r\n");
		zassert_str_equal(tx_buf, "NO CARRIER\r\n");
		zassert_equal(ppp_stop_calls, ppp_stops + 1);
		zassert_equal(nat_stop_calls, 1);
		zassert_equal(uart_rx_stop_calls, rx_stops + 2,
			      "early quiesce plus reclaim stop");
		zassert_equal(uart_reset_calls, uart_resets + 1);
		zassert_equal(uart_rx_start_calls, rx_starts + 1);
		zassert_equal(last_led, LED_STATE_PPP_LOST);

		tx_clear();
		send_line("AT");
		wait_tx_suffix("OK\r\n");
	}
}

ZTEST(modem_control, test_phase_dead_quiesces_rx_before_teardown)
{
	reset_case();
	select_echo_off();
	enter_data_ok();

	zassert_not_null(ppp_cb);
	ppp_cb();
	wait_tx_suffix("NO CARRIER\r\n");
	zassert_str_equal(tx_buf, "NO CARRIER\r\n");

	zassert_true(trace_rx_stop_seq > 0, "RX stop must run");
	zassert_true(trace_nat_stop_seq > trace_rx_stop_seq,
		     "RX stop %d must precede nat_stop %d",
		     trace_rx_stop_seq, trace_nat_stop_seq);
	zassert_true(trace_ppp_stop_seq > trace_nat_stop_seq,
		     "nat_stop %d must precede ppp_server_stop %d",
		     trace_nat_stop_seq, trace_ppp_stop_seq);
	zassert_true(trace_rx_reset_seq > trace_ppp_stop_seq,
		     "reset_input %d must follow ppp_server_stop %d",
		     trace_rx_reset_seq, trace_ppp_stop_seq);
	zassert_true(trace_rx_start_seq > trace_rx_reset_seq,
		     "RX start %d must follow reset %d",
		     trace_rx_start_seq, trace_rx_reset_seq);
	zassert_equal(last_led, LED_STATE_PPP_LOST);
}

ZTEST(modem_control, test_phase_dead_outside_data_does_not_quiesce_rx)
{
	int rx_starts;
	int rx_stops;
	int rx_resets;
	int led_before;

	reset_case();
	select_echo_off();
	join_wifi_ok();
	tx_clear();
	rx_starts = uart_rx_start_calls;
	rx_stops = uart_rx_stop_calls;
	rx_resets = uart_reset_calls;
	led_before = led_calls;

	zassert_not_null(ppp_cb);
	ppp_cb();
	k_sleep(K_MSEC(30));

	zassert_equal(uart_rx_stop_calls, rx_stops,
		      "stray PHASE_DEAD must not stop command-mode RX");
	zassert_equal(uart_rx_start_calls, rx_starts,
		      "stray PHASE_DEAD must not restart command-mode RX");
	zassert_equal(uart_reset_calls, rx_resets,
		      "stray PHASE_DEAD must not clear command-mode RX");
	zassert_equal(nat_stop_calls, 0,
		      "stray PHASE_DEAD must not stop NAT");
	zassert_equal(ppp_stop_calls, 0,
		      "stray PHASE_DEAD must not stop PPP");
	zassert_equal(last_led, LED_STATE_WIFI_READY,
		      "stray PHASE_DEAD must not change LED state");
	zassert_equal(led_calls, led_before,
		      "stray PHASE_DEAD must not refresh the LED");
	zassert_equal(tx_len, 0U);

	send_line("AT");
	wait_tx_suffix("OK\r\n");
}

ZTEST(modem_control, test_phase_dead_discards_stale_app_rx_bytes)
{
	reset_case();
	select_echo_off();
	enter_data_ok();

	/* Stale bytes already in the app ring when PHASE_DEAD arrives are
	 * discarded before command mode returns.
	 */
	fake_uart_push_bytes((const uint8_t *)"stale-junk\r", 11U);
	zassert_not_null(ppp_cb);
	ppp_cb();

	wait_tx_suffix("NO CARRIER\r\n");
	k_sleep(K_MSEC(30));
	zassert_str_equal(tx_buf, "NO CARRIER\r\n",
			  "unexpected stale output: \"%s\"", tx_buf);

	tx_clear();
	send_line("AT");
	wait_tx_suffix("OK\r\n");
	k_sleep(K_MSEC(20));
	zassert_str_equal(tx_buf, "OK\r\n",
			  "stale bytes must not corrupt the next AT line");
}

ZTEST(modem_control, test_nettest_start_failure_answers_busy)
{
	reset_case();
	select_echo_off();
	netprobe_start_result = false;

	send_line("AT+NETTEST=\"192.0.2.5\",443");
	wait_tx_suffix("BUSY\r\n");
	zassert_str_equal(tx_buf, "BUSY\r\n");
	zassert_equal(netprobe_start_calls, 1);
	zassert_str_equal(netprobe_last_ip, "192.0.2.5");
	zassert_equal(netprobe_last_port, 443);

	tx_clear();
	send_line("AT");
	wait_tx_suffix("OK\r\n");
}

ZTEST(modem_control, test_nettest_result_dropped_outside_command)
{
	reset_case();
	select_echo_off();

	send_line("AT+CWJAP=\"new-net\",\"password1\"");
	wait_int_at_least(&wifi_join_calls, 1, "wifi join call");
	netprobe_take_result_value = true;
	netprobe_take_reason = NETPROBE_OK;
	zassert_not_null(netprobe_done_cb);
	netprobe_done_cb();
	wait_flag_false(&netprobe_take_result_value,
			"nettest result take in JOINING");
	k_sleep(K_MSEC(20));
	zassert_equal(tx_len, 0U, "result must be dropped while JOINING");

	tx_clear();
	send_line("ATD*99#");
	wait_tx_suffix("NO CARRIER\r\n");
	tx_clear();

	wifi_stage_value = WIFI_STA_STAGE_ASSOC;
	fake_wifi_event(WIFI_STA_EXHAUSTED);
	wait_tx_suffix("+CWJAP:FAIL,assoc\r\nERROR\r\n");
	wait_led(LED_STATE_AWAIT_CREDS);
	tx_clear();
	send_line("AT");
	wait_tx_suffix("OK\r\n");
}

ZTEST(modem_control, test_nettest_pending_result_blocks_commands)
{
	reset_case();
	select_echo_off();
	/* A finished probe leaves a pending result waiting for take; commands
	 * that need the probe or data mode answer BUSY.
	 */
	netprobe_busy_value = true;
	netprobe_take_result_value = true;
	netprobe_take_reason = NETPROBE_NO_IP;

	send_line("AT+NETTEST=\"192.0.2.5\",443");
	wait_tx_suffix("BUSY\r\n");
	zassert_equal(netprobe_start_calls, 0);
	tx_clear();

	send_line("ATD*99#");
	wait_tx_suffix("BUSY\r\n");
	zassert_equal(ppp_start_calls, 0);
	tx_clear();

	send_line("AT+CWJAP=\"new-net\",\"password1\"");
	wait_tx_suffix("BUSY\r\n");
	zassert_equal(wifi_join_calls, 0);
	tx_clear();

	zassert_not_null(netprobe_done_cb);
	netprobe_done_cb();
	wait_tx_suffix("+NETTEST:FAIL,NO_IP\r\nERROR\r\n");
	zassert_false(netprobe_busy_value);
	zassert_str_equal(tx_buf, "+NETTEST:FAIL,NO_IP\r\nERROR\r\n");

	tx_clear();
	netprobe_done_cb();
	k_sleep(K_MSEC(20));
	zassert_equal(tx_len, 0U);

	send_line("AT");
	wait_tx_suffix("OK\r\n");
	zassert_str_equal(tx_buf, "OK\r\n");
}

ZTEST(modem_control, test_nettest_result_formats)
{
	reset_case();
	select_echo_off();

	send_line("AT+NETTEST=\"192.0.2.5\",443");
	wait_int_at_least(&netprobe_start_calls, 1, "netprobe start");
	zassert_equal(tx_len, 0U);
	zassert_str_equal(netprobe_last_ip, "192.0.2.5");
	zassert_equal(netprobe_last_port, 443);

	netprobe_take_result_value = true;
	netprobe_take_reason = NETPROBE_CONNECT_REFUSED;
	zassert_not_null(netprobe_done_cb);
	netprobe_done_cb();
	wait_tx_suffix("+NETTEST:FAIL,CONNECT_REFUSED\r\nERROR\r\n");
	zassert_str_equal(tx_buf,
			  "+NETTEST:FAIL,CONNECT_REFUSED\r\nERROR\r\n");

	tx_clear();
	send_line("AT+NETTEST=\"192.0.2.5\",443");
	wait_int_at_least(&netprobe_start_calls, 2, "second netprobe start");
	netprobe_take_result_value = true;
	netprobe_take_reason = NETPROBE_OK;
	netprobe_done_cb();
	wait_tx_suffix("+NETTEST:OK\r\nOK\r\n");
	zassert_str_equal(tx_buf, "+NETTEST:OK\r\nOK\r\n");

	tx_clear();
	send_line("AT");
	wait_tx_suffix("OK\r\n");
}

ZTEST(modem_control, test_line_echo_toggle)
{
	reset_case();
	tx_clear();

	send_line("AT");
	wait_tx_suffix("OK\r\n");
	zassert_str_equal(tx_buf, "AT\r\nOK\r\n");

	tx_clear();
	send_line("ATE0");
	wait_tx_suffix("OK\r\n");
	zassert_str_equal(tx_buf, "ATE0\r\nOK\r\n");

	tx_clear();
	send_line("AT");
	wait_tx_suffix("OK\r\n");
	zassert_str_equal(tx_buf, "OK\r\n");

	tx_clear();
	send_line("ATE1");
	wait_tx_suffix("OK\r\n");
	zassert_str_equal(tx_buf, "OK\r\n");

	tx_clear();
	send_line("AT");
	wait_tx_suffix("OK\r\n");
	zassert_str_equal(tx_buf, "AT\r\nOK\r\n");
}

ZTEST(modem_control, test_line_overflow_and_empty_errors)
{
	char long_line[131];

	memset(long_line, 'A', 129U);
	long_line[129] = '\r';
	long_line[130] = '\0';

	reset_case();
	select_echo_off();
	tx_clear();

	send_line("");
	wait_tx_suffix("ERROR\r\n");
	zassert_str_equal(tx_buf, "ERROR\r\n");
	tx_clear();

	send_line("FOO");
	wait_tx_suffix("ERROR\r\n");
	zassert_str_equal(tx_buf, "ERROR\r\n");
	tx_clear();

	fake_uart_inject(long_line, false);
	wait_tx_suffix("ERROR\r\n");
	zassert_str_equal(tx_buf, "ERROR\r\n");
	tx_clear();

	send_line("AT");
	wait_tx_suffix("OK\r\n");
	zassert_str_equal(tx_buf, "OK\r\n");
}

ZTEST(modem_control, test_transient_wifi_events_ignored)
{
	reset_case();
	select_echo_off();
	tx_clear();

	fake_wifi_event(WIFI_STA_JOINING);
	fake_wifi_event(WIFI_STA_FAILED);
	k_sleep(K_MSEC(30));
	zassert_equal(tx_len, 0U);
	zassert_equal(last_led, LED_STATE_AWAIT_CREDS);

	join_wifi_ok();
	send_line("AT");
	wait_tx_suffix("OK\r\n");
}

ZTEST(modem_control, test_batch_stray_phase_dead_still_drains_rx)
{
	reset_case();
	select_echo_off();

	k_sched_lock();
	fake_uart_inject("AT\r", false);
	zassert_not_null(ppp_cb);
	ppp_cb();
	k_sched_unlock();

	wait_tx_suffix("OK\r\n");
	k_sleep(K_MSEC(20));
	zassert_str_equal(tx_buf, "OK\r\n");
	zassert_equal(nat_stop_calls, 0);
	zassert_equal(ppp_stop_calls, 0);
	zassert_equal(last_led, LED_STATE_AWAIT_CREDS);
}

ZTEST(modem_control, test_start_join_clears_stale_wifi_events)
{
	reset_case_with_stored_creds();
	select_echo_off();

	send_line("AT+CWJAP=\"old-net\",\"password1\"");
	wait_int_at_least(&wifi_join_calls, 1, "first wifi join call");
	zassert_equal(tx_len, 0U);

	/* A late result from the replaced attempt arrives while the new join
	 * starts (inside disconnect). start_join() clears it so it cannot
	 * resolve the new join before the driver reports its own result.
	 */
	stale_wifi_event_on_disconnect = true;
	send_line("AT+CWJAP=\"new-net\",\"password2\"");
	wait_int_at_least(&wifi_disconnect_calls, 1,
			  "disconnect on join replacement");
	wait_int_at_least(&wifi_join_calls, 2, "replacement wifi join call");
	k_sleep(K_MSEC(30));
	zassert_str_equal(wifi_last_ssid, "new-net");
	zassert_str_equal(wifi_last_psk, "password2");
	zassert_equal(cred_save_calls, 0);
	zassert_equal(tx_len, 0U, "stale Wi-Fi event resolved the new join");

	fake_wifi_event(WIFI_STA_JOINED);
	wait_tx_suffix("OK\r\n");
	wait_led(LED_STATE_WIFI_READY);
	zassert_str_equal(tx_buf, "OK\r\n");
	zassert_equal(cred_save_calls, 1);
}

ZTEST(modem_control, test_batch_phase_dead_suppresses_rx)
{
	int uart_resets;

	reset_case();
	select_echo_off();
	enter_data_ok();
	uart_resets = uart_reset_calls;

	k_sched_lock();
	fake_uart_inject("AT\r", false);
	zassert_not_null(ppp_cb);
	ppp_cb();
	k_sched_unlock();

	wait_tx_suffix("NO CARRIER\r\n");
	k_sleep(K_MSEC(30));
	zassert_str_equal(tx_buf, "NO CARRIER\r\n");
	zassert_equal(uart_reset_calls, uart_resets + 1);
	zassert_equal(last_led, LED_STATE_PPP_LOST);

	tx_clear();
	send_line("AT");
	wait_tx_suffix("OK\r\n");
}

ZTEST(modem_control, test_batch_nettest_result_before_rx)
{
	reset_case();
	select_echo_off();

	send_line("AT+NETTEST=\"192.0.2.5\",443");
	wait_int_at_least(&netprobe_start_calls, 1, "netprobe start");
	netprobe_take_result_value = true;
	netprobe_take_reason = NETPROBE_NO_IP;

	k_sched_lock();
	zassert_not_null(netprobe_done_cb);
	netprobe_done_cb();
	fake_uart_inject("AT\r", false);
	k_sched_unlock();

	wait_tx_suffix("OK\r\n");
	zassert_str_equal(tx_buf, "+NETTEST:FAIL,NO_IP\r\nERROR\r\nOK\r\n");
}

ZTEST(modem_control, test_boot_wifi_state_query)
{
	reset_case();
	wifi_query_assoc = true;
	wifi_query_ip = true;
	modem_control_test_query_boot_wifi();
	zassert_equal(wifi_query_calls, 1);
	zassert_equal(last_led, LED_STATE_WIFI_READY,
		      "associated + IPv4 must set wifi_up");

	reset_case();
	wifi_query_assoc = true;
	wifi_query_ip = false;
	modem_control_test_query_boot_wifi();
	zassert_equal(last_led, LED_STATE_AWAIT_CREDS,
		      "associated without IPv4 must not set wifi_up");

	reset_case();
	wifi_query_result = -EIO;
	wifi_query_assoc = true;
	wifi_query_ip = true;
	modem_control_test_query_boot_wifi();
	zassert_equal(last_led, LED_STATE_AWAIT_CREDS,
		      "query failure must leave wifi_up false");

	reset_case();
	fake_wifi_iface_present = false;
	modem_control_test_query_boot_wifi();
	zassert_equal(wifi_query_calls, 0,
		      "no Wi-Fi interface must skip the query");
	zassert_equal(last_led, LED_STATE_AWAIT_CREDS);
	fake_wifi_iface_present = true;
}

ZTEST(modem_control, test_init_uart_failure_returns_error)
{
	int init_calls;
	int netprobe_calls;
	int led_before;

	reset_case();
	init_calls = uart_init_calls;
	netprobe_calls = netprobe_init_calls;
	led_before = led_calls;
	uart_init_result = -ENODEV;

	zassert_equal(modem_control_init(), -ENODEV);
	zassert_equal(uart_init_calls, init_calls + 1);
	zassert_equal(netprobe_init_calls, netprobe_calls);
	zassert_equal(led_calls, led_before);
	zassert_equal(tx_len, 0U);
	uart_init_result = 0;

	send_line("AT");
	wait_tx_suffix("OK\r\n");
}

ZTEST_SUITE(modem_control, NULL, modem_control_setup, NULL, NULL, NULL);
