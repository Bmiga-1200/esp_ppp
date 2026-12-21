/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

/*
 * Development credential fallback integration suite (VS-IT-02).
 *
 * Runs the real modem control, FSM, parser, credential store and LED logic
 * with module doubles and test-only CONFIG_ESP_PPP_DEV_SSID/PSK fixtures.
 * Protects quiet boot join from an empty store, no persistence of development
 * credentials, and stored credentials taking precedence over the fallback.
 */

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

#include "cred_store.h"
#include "led.h"
#include "modem_control.h"
#include "modem_uart.h"
#include "nat.h"
#include "netprobe.h"
#include "ppp_server.h"
#include "wifi_sta.h"

#define TX_CAP 256

static char tx_buf[TX_CAP];
static size_t tx_len;

static wifi_sta_event_callback_t wifi_cb;
static int wifi_join_calls;
static char wifi_last_ssid[AT_PARSER_MAX_SSID_LEN + 1U];
static char wifi_last_psk[AT_PARSER_MAX_PSK_LEN + 1U];

static enum led_state last_led;

static int cred_load_calls;
static int cred_save_calls;
static bool cred_present;
static const char *cred_ssid = "stored-net";
static const char *cred_psk = "stored-pass";

static void reset_fakes(void)
{
	tx_len = 0U;
	tx_buf[0] = '\0';
	wifi_join_calls = 0;
	memset(wifi_last_ssid, 0, sizeof(wifi_last_ssid));
	memset(wifi_last_psk, 0, sizeof(wifi_last_psk));
	last_led = LED_STATE_AWAIT_CREDS;
	cred_load_calls = 0;
	cred_save_calls = 0;
	cred_present = false;
	cred_ssid = "stored-net";
	cred_psk = "stored-pass";
}

static void wait_wifi_join_calls(int target)
{
	int64_t end = k_uptime_get() + 2000;

	while (wifi_join_calls < target) {
		if (k_uptime_get() >= end) {
			zassert_unreachable("timeout waiting for WiFi join %d",
					    target);
		}
		k_sleep(K_MSEC(1));
	}
}

static void wait_led(enum led_state expected)
{
	int64_t end = k_uptime_get() + 2000;

	while (last_led != expected) {
		if (k_uptime_get() >= end) {
			zassert_unreachable("timeout waiting for LED state %d; got %d",
					    expected, last_led);
		}
		k_sleep(K_MSEC(1));
	}
}

static void fake_wifi_event(enum wifi_sta_event event)
{
	zassert_not_null(wifi_cb);
	wifi_cb(event);
}

/* Fake modem UART */

int modem_uart_init(modem_uart_rx_cb_t rx_cb)
{
	ARG_UNUSED(rx_cb);
	return 0;
}

void modem_uart_rx_start(void)
{
}

void modem_uart_rx_stop(void)
{
}

void modem_uart_rx_reset(void)
{
}

int modem_uart_read(uint8_t *byte)
{
	ARG_UNUSED(byte);
	return 0;
}

bool modem_uart_rx_overflow_take(void)
{
	return false;
}

void modem_uart_write(const char *data, size_t len)
{
	size_t room = sizeof(tx_buf) - 1U - tx_len;

	if (len > room) {
		len = room;
	}
	memcpy(tx_buf + tx_len, data, len);
	tx_len += len;
	tx_buf[tx_len] = '\0';
}

/* Fake Wi-Fi station */

int wifi_sta_join(const char *ssid, const char *psk)
{
	wifi_join_calls++;
	snprintk(wifi_last_ssid, sizeof(wifi_last_ssid), "%s", ssid);
	snprintk(wifi_last_psk, sizeof(wifi_last_psk), "%s", psk);
	return 0;
}

int wifi_sta_disconnect_iface(void)
{
	return 0;
}

void wifi_sta_set_event_callback(wifi_sta_event_callback_t callback)
{
	wifi_cb = callback;
}

int wifi_sta_query(bool *associated, bool *ip_up)
{
	*associated = false;
	*ip_up = false;
	return 0;
}

int wifi_sta_gateway(char *buf, size_t len)
{
	snprintk(buf, len, "0.0.0.0");
	return 0;
}

enum wifi_sta_stage wifi_sta_last_stage(void)
{
	return WIFI_STA_STAGE_NONE;
}

/* Fake PPP server and probe */

void ppp_server_set_phase_dead_callback(ppp_server_phase_dead_cb_t cb)
{
	ARG_UNUSED(cb);
}

int ppp_server_start(void)
{
	return 0;
}

int ppp_server_stop(void)
{
	return 0;
}

void netprobe_init(void)
{
}

void netprobe_set_done_callback(netprobe_done_cb_t callback)
{
	ARG_UNUSED(callback);
}

bool netprobe_start(const char *ip, uint16_t port)
{
	ARG_UNUSED(ip);
	ARG_UNUSED(port);
	return true;
}

bool netprobe_is_busy(void)
{
	return false;
}

bool netprobe_take_result(enum netprobe_reason *reason)
{
	ARG_UNUSED(reason);
	return false;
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

/* Fake NAT, LED and credential backend */

int nat_stop(void)
{
	return 0;
}

void led_set_state(enum led_state state)
{
	last_led = state;
}

static int fake_cred_load(char *ssid, size_t ssid_size, char *psk,
			  size_t psk_size)
{
	cred_load_calls++;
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
	return 0;
}

static const struct cred_store_ops fake_cred_ops = {
	.load = fake_cred_load,
	.save = fake_cred_save,
};

const struct cred_store_ops *cred_store_settings_ops(void)
{
	return &fake_cred_ops;
}

ZTEST(dev_credentials, test_dev_credentials_boot_join_and_precedence)
{
	zassert_true(CONFIG_ESP_PPP_DEV_SSID[0] != '\0',
		     "dev SSID must be configured for this suite");
	zassert_true(CONFIG_ESP_PPP_DEV_PSK[0] != '\0',
		     "dev PSK fixture must be configured for this suite");

	/* With an empty backend, fresh init joins using the Kconfig dev
	 * fallback quietly.
	 */
	reset_fakes();
	zassert_ok(modem_control_init());
	wait_wifi_join_calls(1);
	zassert_equal(cred_load_calls, 1);
	zassert_str_equal(wifi_last_ssid, CONFIG_ESP_PPP_DEV_SSID);
	zassert_str_equal(wifi_last_psk, CONFIG_ESP_PPP_DEV_PSK);
	zassert_equal(tx_len, 0U, "dev boot join must be quiet");
	zassert_equal(cred_save_calls, 0,
		      "dev credentials must never be persisted");

	fake_wifi_event(WIFI_STA_JOINED);
	wait_led(LED_STATE_WIFI_READY);
	zassert_equal(tx_len, 0U, "joined dev boot join must stay quiet");
	zassert_equal(cred_save_calls, 0);

	/* Stored backend credentials take precedence over the dev fallback
	 * and join quietly.
	 */
	k_sched_lock();
	reset_fakes();
	cred_present = true;
	modem_control_test_reset();
	k_sched_unlock();

	zassert_equal(cred_load_calls, 1);

	k_sched_lock();
	modem_control_test_post_boot_join();
	k_sched_unlock();

	wait_wifi_join_calls(1);
	zassert_str_equal(wifi_last_ssid, "stored-net");
	zassert_str_equal(wifi_last_psk, "stored-pass");
	zassert_true(strcmp(wifi_last_ssid,
			    CONFIG_ESP_PPP_DEV_SSID) != 0,
		     "stored SSID must win over dev fallback");
	zassert_true(strcmp(wifi_last_psk,
			    CONFIG_ESP_PPP_DEV_PSK) != 0,
		     "stored PSK must win over dev fallback");
	zassert_equal(tx_len, 0U, "stored boot join must be quiet");
	zassert_equal(cred_save_calls, 0);

	fake_wifi_event(WIFI_STA_JOINED);
	wait_led(LED_STATE_WIFI_READY);
	zassert_equal(tx_len, 0U);
}

ZTEST_SUITE(dev_credentials, NULL, NULL, NULL, NULL, NULL);
