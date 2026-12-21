/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

/*
 * Modem UART transport unit suite (VS-UT-05).
 *
 * Runs the real modem_uart module against the vnd,serial fake UART: ring
 * overflow and take-once, reset recovery, real ISR FIFO draining, RX
 * stop/start, a 128-byte line plus CR in the 256-byte ring, and the
 * device-not-ready path (NFR-04, FR-07).
 */

#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/drivers/uart/serial_test.h>
#include <zephyr/ztest.h>

#include "modem_uart.h"

static int rx_notifications;
static const struct device *const test_uart =
	DEVICE_DT_GET(DT_CHOSEN(zephyr_ppp_uart));

static void rx_callback(void)
{
	rx_notifications++;
}

static void *modem_uart_setup(void)
{
	zassert_ok(modem_uart_init(rx_callback));

	return NULL;
}

static void modem_uart_before(void *fixture)
{
	ARG_UNUSED(fixture);

	modem_uart_rx_stop();
	rx_notifications = 0;
	modem_uart_rx_reset();
}

ZTEST(modem_uart, test_ring_overflow_take_once_and_reset)
{
	static uint8_t data[300];
	uint8_t byte;
	size_t read = 0U;
	int notifications = rx_notifications;

	memset(data, 'A', sizeof(data));

	zassert_false(modem_uart_rx_overflow_take());
	modem_uart_test_rx_inject(data, sizeof(data));
	zassert_true(rx_notifications > notifications,
		     "RX callback did not run on injection");
	zassert_true(modem_uart_rx_overflow_take(),
		     "full ring must report overflow");
	zassert_false(modem_uart_rx_overflow_take(),
		      "overflow flag is taken once");

	while (modem_uart_read(&byte) == 1) {
		zassert_equal(byte, 'A');
		read++;
	}
	zassert_true(read > 0U && read < sizeof(data),
		     "ring must hold some bytes and report the rest dropped");

	modem_uart_rx_reset();
	zassert_false(modem_uart_rx_overflow_take());
	zassert_equal(modem_uart_read(&byte), 0);
}

ZTEST(modem_uart, test_rx_reset_clears_overflow_and_recovers)
{
	static uint8_t overflow_data[300];
	static const uint8_t command[] = "AT\r";
	uint8_t out[sizeof(command)] = {0};
	uint8_t byte;
	size_t i;

	memset(overflow_data, 'x', sizeof(overflow_data));
	modem_uart_rx_reset();
	modem_uart_test_rx_inject(overflow_data, sizeof(overflow_data));
	zassert_true(modem_uart_rx_overflow_take());

	modem_uart_test_rx_inject(overflow_data, sizeof(overflow_data));
	modem_uart_rx_reset();
	zassert_false(modem_uart_rx_overflow_take(),
		      "reset must clear the overflow flag");
	zassert_equal(modem_uart_read(&byte), 0,
		      "reset must empty the ring");

	modem_uart_test_rx_inject(command, sizeof(command) - 1U);
	for (i = 0U; i < sizeof(command) - 1U; i++) {
		zassert_equal(modem_uart_read(&out[i]), 1);
	}
	zassert_mem_equal(out, command, sizeof(command) - 1U);
	zassert_false(modem_uart_rx_overflow_take());
}

ZTEST(modem_uart, test_real_isr_drains_fifo_across_chunks)
{
	static const uint8_t payload[] = "0123456789ABCDEFGHIJ";
	uint8_t byte;
	size_t i;

	zassert_equal(serial_vnd_queue_in_data(test_uart, payload,
					       sizeof(payload) - 1U),
		      sizeof(payload) - 1U);
	zassert_equal(rx_notifications, 0);

	modem_uart_rx_start();
	zassert_equal(rx_notifications, 2,
		      "ISR must read 16 bytes then the remaining 4");

	for (i = 0U; i < sizeof(payload) - 1U; i++) {
		zassert_equal(modem_uart_read(&byte), 1);
		zassert_equal(byte, payload[i]);
	}
	zassert_equal(modem_uart_read(&byte), 0);
	zassert_false(modem_uart_rx_overflow_take());
}

ZTEST(modem_uart, test_rx_stop_drains_fifo_before_restart)
{
	static const uint8_t stale[] = "stale";
	static const uint8_t fresh[] = "AT\r";
	uint8_t out[sizeof(fresh)] = {0};
	uint8_t byte;
	size_t i;

	modem_uart_rx_start();
	uart_irq_rx_disable(test_uart);
	zassert_equal(serial_vnd_queue_in_data(test_uart, stale,
					       sizeof(stale) - 1U),
		      sizeof(stale) - 1U);
	zassert_equal(rx_notifications, 0);

	modem_uart_rx_stop();
	modem_uart_rx_start();
	zassert_equal(modem_uart_read(&byte), 0,
		      "stopped UART must drain pending FIFO bytes");
	zassert_equal(rx_notifications, 0);

	zassert_equal(serial_vnd_queue_in_data(test_uart, fresh,
					       sizeof(fresh) - 1U),
		      sizeof(fresh) - 1U);
	zassert_equal(rx_notifications, 1);
	for (i = 0U; i < sizeof(fresh) - 1U; i++) {
		zassert_equal(modem_uart_read(&out[i]), 1);
	}
	zassert_mem_equal(out, fresh, sizeof(fresh) - 1U);
}

ZTEST(modem_uart, test_overflow_take_after_reinject)
{
	static uint8_t data[300];
	uint8_t byte;

	memset(data, 'B', sizeof(data));
	modem_uart_rx_reset();

	modem_uart_test_rx_inject(data, sizeof(data));
	zassert_true(modem_uart_rx_overflow_take(),
		     "first overflow must be reported");
	zassert_false(modem_uart_rx_overflow_take(),
		      "overflow flag is taken once");

	/* VS-UT-05: overflow caused by newly injected bytes after a previous
	 * take is reported again, not swallowed by that take.
	 */
	modem_uart_test_rx_inject(data, sizeof(data));
	zassert_true(modem_uart_rx_overflow_take(),
		     "second overflow must be reported");
	zassert_false(modem_uart_rx_overflow_take());

	modem_uart_test_rx_inject(data, sizeof(data));
	modem_uart_rx_reset();
	zassert_false(modem_uart_rx_overflow_take(),
		      "reset must clear a pending overflow flag");
	zassert_equal(modem_uart_read(&byte), 0,
		      "reset must empty the ring");
}

ZTEST(modem_uart, test_max_line_and_terminator_fit_ring)
{
	static uint8_t line[129];
	uint8_t out[sizeof(line)];
	uint8_t byte;
	size_t i;

	for (i = 0U; i < 128U; i++) {
		line[i] = (uint8_t)('A' + (i % 26U));
	}
	line[128] = '\r';

	modem_uart_rx_reset();
	modem_uart_test_rx_inject(line, sizeof(line));
	zassert_false(modem_uart_rx_overflow_take(),
		      "128-byte line plus CR must fit");

	for (i = 0U; i < sizeof(line); i++) {
		zassert_equal(modem_uart_read(&out[i]), 1,
			      "missing byte at %zu", i);
	}
	zassert_mem_equal(out, line, sizeof(line));
	zassert_equal(modem_uart_read(&byte), 0);
}

ZTEST(modem_uart, test_init_device_not_ready)
{
	bool was_ready = device_is_ready(test_uart);
	int ret;

	zassert_true(was_ready);

	test_uart->state->initialized = false;
	ret = modem_uart_init(rx_callback);
	test_uart->state->initialized = was_ready;

	zassert_equal(ret, -ENODEV);
	zassert_ok(modem_uart_init(rx_callback));
}

ZTEST_SUITE(modem_uart, NULL, modem_uart_setup, modem_uart_before, NULL, NULL);
