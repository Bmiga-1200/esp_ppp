/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

/*
 * Startup initialization integration suite (VS-IT-07).
 *
 * Runs the real esp_ppp_main() with module doubles, captured logs and a
 * wrapped sys_reboot(). Protects initialization order, fatal Wi-Fi, PPP and
 * modem failures stopping remaining initialization with one cold reboot, and
 * non-fatal NAT failure continuing the remaining startup.
 */

#include <errno.h>
#include <setjmp.h>
#include <stdio.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/logging/log_backend.h>
#include <zephyr/logging/log_backend_std.h>
#include <zephyr/logging/log_output.h>
#include <zephyr/sys/reboot.h>
#include <zephyr/ztest.h>

#include "led.h"
#include "modem_control.h"
#include "nat.h"
#include "ppp_server.h"
#include "wifi_sta.h"

int esp_ppp_main(void);

#define LOG_CAPTURE_MAX 2048U

enum init_step {
	STEP_LED,
	STEP_WIFI,
	STEP_PPP,
	STEP_NAT,
	STEP_MODEM,
	STEP_COUNT,
};

static int steps[STEP_COUNT];
static size_t step_count;
static int wifi_result;
static int ppp_result;
static int nat_result;
static int modem_result;

static jmp_buf reboot_env;
static int reboot_count;
static int reboot_type;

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

static void record_step(enum init_step step)
{
	zassert_true(step_count < STEP_COUNT, "too many init calls");
	steps[step_count++] = step;
}

void led_init(void)
{
	record_step(STEP_LED);
}

int wifi_sta_init(void)
{
	record_step(STEP_WIFI);
	return wifi_result;
}

int ppp_server_init(void)
{
	record_step(STEP_PPP);
	return ppp_result;
}

int nat_init(void)
{
	record_step(STEP_NAT);
	return nat_result;
}

int modem_control_init(void)
{
	record_step(STEP_MODEM);
	return modem_result;
}

void __wrap_sys_reboot(int type)
{
	reboot_count++;
	reboot_type = type;
	longjmp(reboot_env, 1);
}

static void reset_fakes(void)
{
	step_count = 0U;
	wifi_result = 0;
	ppp_result = 0;
	nat_result = 0;
	modem_result = 0;
}

static void prepare_case(void)
{
	reset_fakes();
	reboot_count = 0;
	reboot_type = 0;
	log_capture_reset();
}

static bool run_startup(void)
{
	if (setjmp(reboot_env) == 0) {
		zassert_equal(esp_ppp_main(), 0);
		return false;
	}

	return true;
}

static void assert_order(void)
{
	static const int expected[] = {
		STEP_LED, STEP_WIFI, STEP_PPP, STEP_NAT, STEP_MODEM,
	};

	zassert_equal(step_count, ARRAY_SIZE(expected));
	for (size_t i = 0U; i < ARRAY_SIZE(expected); i++) {
		zassert_equal(steps[i], expected[i], "step %zu", i);
	}
}

static void assert_steps_prefix(size_t expected_count)
{
	static const int expected[] = {
		STEP_LED, STEP_WIFI, STEP_PPP, STEP_NAT, STEP_MODEM,
	};

	zassert_true(expected_count <= ARRAY_SIZE(expected));
	zassert_equal(step_count, expected_count,
		      "step_count %zu expected %zu", step_count,
		      expected_count);
	for (size_t i = 0U; i < expected_count; i++) {
		zassert_equal(steps[i], expected[i], "step %zu", i);
	}
}

static void assert_log_has(const char *text, const char *format, int value)
{
	char expected[64];

	snprintk(expected, sizeof(expected), format, value);
	zassert_not_null(strstr(text, expected), "missing \"%s\" in %s",
			 expected, text);
}

ZTEST(startup, test_startup_runs_all_inits_in_order)
{
	const char *text;

	prepare_case();

	zassert_false(run_startup());
	text = log_capture_stop();

	assert_order();
	zassert_equal(reboot_count, 0);
	zassert_equal(strstr(text, "failed"), NULL,
		      "unexpected startup failure log: %s", text);
}

ZTEST(startup, test_wifi_init_failure_reboots_and_stops)
{
	const char *text;

	prepare_case();
	wifi_result = -ENODEV;

	zassert_true(run_startup());
	text = log_capture_stop();

	assert_steps_prefix(2U);
	assert_log_has(text, "Wi-Fi init failed: %d", wifi_result);
	zassert_equal(reboot_count, 1);
	zassert_equal(reboot_type, SYS_REBOOT_COLD);
	zassert_equal(strstr(text, "PPP init failed"), NULL,
		      "later init ran after Wi-Fi failure: %s", text);
	zassert_equal(strstr(text, "NAT init failed"), NULL,
		      "NAT init ran after Wi-Fi failure: %s", text);
	zassert_equal(strstr(text, "modem control init failed"), NULL,
		      "modem init ran after Wi-Fi failure: %s", text);
}

ZTEST(startup, test_ppp_init_failure_reboots_and_stops)
{
	const char *text;

	prepare_case();
	ppp_result = -EIO;

	zassert_true(run_startup());
	text = log_capture_stop();

	assert_steps_prefix(3U);
	assert_log_has(text, "PPP init failed: %d", ppp_result);
	zassert_equal(reboot_count, 1);
	zassert_equal(reboot_type, SYS_REBOOT_COLD);
	zassert_equal(strstr(text, "NAT init failed"), NULL,
		      "NAT init ran after PPP failure: %s", text);
	zassert_equal(strstr(text, "modem control init failed"), NULL,
		      "modem init ran after PPP failure: %s", text);
}

ZTEST(startup, test_modem_init_failure_after_nat_reboots)
{
	const char *text;

	prepare_case();
	modem_result = -ENODEV;

	zassert_true(run_startup());
	text = log_capture_stop();

	assert_order();
	assert_log_has(text, "modem control init failed: %d", modem_result);
	zassert_equal(strstr(text, "NAT init failed"), NULL,
		      "unexpected NAT failure: %s", text);
	zassert_equal(reboot_count, 1);
	zassert_equal(reboot_type, SYS_REBOOT_COLD);
}

ZTEST(startup, test_nat_init_failure_warns_and_continues)
{
	const char *text;

	prepare_case();
	nat_result = -ENOTSUP;

	zassert_false(run_startup());
	text = log_capture_stop();

	assert_order();
	assert_log_has(text, "NAT init failed: %d", nat_result);
	zassert_equal(reboot_count, 0);
	zassert_equal(strstr(text, "Wi-Fi init failed"), NULL,
		      "unexpected Wi-Fi failure: %s", text);
	zassert_equal(strstr(text, "PPP init failed"), NULL,
		      "unexpected PPP failure: %s", text);
	zassert_equal(strstr(text, "modem control init failed"), NULL,
		      "unexpected modem failure: %s", text);
}

ZTEST(startup, test_nat_and_core_failure_still_reboots)
{
	const char *text;

	prepare_case();
	nat_result = -ENOTSUP;
	modem_result = -EIO;

	zassert_true(run_startup());
	text = log_capture_stop();

	assert_order();
	assert_log_has(text, "NAT init failed: %d", nat_result);
	assert_log_has(text, "modem control init failed: %d", modem_result);
	zassert_equal(reboot_count, 1);
	zassert_equal(reboot_type, SYS_REBOOT_COLD);
}

ZTEST_SUITE(startup, NULL, NULL, NULL, NULL, NULL);
