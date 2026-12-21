/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

/**
 * @file modem_uart.c
 * @brief Modem AT/PPP UART transport and interrupt-driven receive ring.
 */

#include <errno.h>

#include <zephyr/drivers/uart.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/ring_buffer.h>

#include "modem_uart.h"

LOG_MODULE_REGISTER(esp_ppp_modem_uart, CONFIG_LOG_DEFAULT_LEVEL);

/* The UART is the devicetree chosen node. Its baud rate is the node's
 * current-speed property, applied by the UART driver at initialization.
 */
static const struct device *const modem_uart_dev =
	DEVICE_DT_GET(DT_CHOSEN(zephyr_ppp_uart));

BUILD_ASSERT(DT_PROP(DT_CHOSEN(zephyr_ppp_uart), current_speed) > 0,
	     "PPP UART must define current-speed in devicetree");

static uint8_t rx_buf[CONFIG_ESP_PPP_AT_RX_BUF_LEN];
static struct ring_buf rx_ring;
static struct k_spinlock rx_lock;
static bool rx_overflow;
static modem_uart_rx_cb_t rx_cb;

static void modem_uart_isr(const struct device *dev, void *user_data);

/**
 * @brief Append received bytes to the RX ring and notify the reader.
 *
 * Drops any bytes that do not fit, sets the sticky overflow flag under the
 * RX spinlock, and invokes the registered callback outside that lock.
 *
 * @param data Bytes received from the UART.
 * @param len Number of bytes in @p data.
 */
static void rx_accept(const uint8_t *data, uint32_t len)
{
	k_spinlock_key_t key = k_spin_lock(&rx_lock);
	uint32_t written = ring_buf_put(&rx_ring, data, len);

	if (written != len) {
		rx_overflow = true;
	}
	k_spin_unlock(&rx_lock, key);

	/* Invoke the reader callback only after releasing the ring lock. */
	if (rx_cb != NULL) {
		rx_cb();
	}
}

/**
 * @brief Drain ready bytes from the UART hardware FIFO into the RX ring.
 *
 * Runs in UART interrupt context.
 *
 * @param dev UART device handle.
 * @param user_data Unused callback argument.
 */
static void modem_uart_isr(const struct device *dev, void *user_data)
{
	uint8_t buf[16];
	int read;

	ARG_UNUSED(user_data);

	uart_irq_update(dev);

	while (uart_irq_rx_ready(dev)) {
		read = uart_fifo_read(dev, buf, sizeof(buf));
		if (read <= 0) {
			break;
		}

		rx_accept(buf, (uint32_t)read);
	}
}

/* Initialize the chosen UART's RX ring and callback; leaves RX interrupts
 * disabled until modem_uart_rx_start().
 */
int modem_uart_init(modem_uart_rx_cb_t cb)
{
	if (!device_is_ready(modem_uart_dev)) {
		LOG_ERR("PPP UART device is not ready");
		return -ENODEV;
	}

	rx_cb = cb;
	ring_buf_init(&rx_ring, sizeof(rx_buf), rx_buf);
	rx_overflow = false;

	return 0;
}

/* Install the ISR callback and enable RX interrupts. */
void modem_uart_rx_start(void)
{
	uart_irq_rx_disable(modem_uart_dev);
	uart_irq_callback_user_data_set(modem_uart_dev, modem_uart_isr, NULL);
	uart_irq_rx_enable(modem_uart_dev);
}

/* Disable RX interrupts and drain the hardware FIFO. */
void modem_uart_rx_stop(void)
{
	uint8_t byte;

	uart_irq_rx_disable(modem_uart_dev);
	uart_irq_update(modem_uart_dev);

	while (uart_fifo_read(modem_uart_dev, &byte, 1) == 1) {
	}
}

/* Empty the RX ring buffer and clear the overflow flag; does not drain the
 * hardware FIFO or touch the line parser state.
 */
void modem_uart_rx_reset(void)
{
	k_spinlock_key_t key = k_spin_lock(&rx_lock);

	ring_buf_reset(&rx_ring);
	rx_overflow = false;
	k_spin_unlock(&rx_lock, key);
}

/* Pop one byte from the RX ring; byte must not be NULL. Returns 1 when a byte
 * was read and 0 when the ring is empty.
 */
int modem_uart_read(uint8_t *byte)
{
	k_spinlock_key_t key = k_spin_lock(&rx_lock);
	int ret = ring_buf_get(&rx_ring, byte, 1);

	k_spin_unlock(&rx_lock, key);

	return ret;
}

/* Read and clear the sticky RX overflow flag; true once after bytes were
 * dropped because the ring was full.
 */
bool modem_uart_rx_overflow_take(void)
{
	k_spinlock_key_t key = k_spin_lock(&rx_lock);
	bool taken = rx_overflow;

	rx_overflow = false;
	k_spin_unlock(&rx_lock, key);

	return taken;
}

/* Write bytes synchronously by polling the UART transmitter. */
void modem_uart_write(const char *data, size_t len)
{
	size_t i;

	for (i = 0U; i < len; i++) {
		uart_poll_out(modem_uart_dev, data[i]);
	}
}

#ifdef CONFIG_ZTEST
/* Inject bytes through the RX ring path for testing. Feeds data in 16-byte
 * chunks through rx_accept(), matching the ISR path including overflow and
 * callback behavior.
 */
void modem_uart_test_rx_inject(const uint8_t *data, size_t len)
{
	size_t offset = 0U;

	if (data == NULL) {
		return;
	}

	while (offset < len) {
		size_t chunk = len - offset > 16U ? 16U : len - offset;

		rx_accept(data + offset, (uint32_t)chunk);
		offset += chunk;
	}
}
#endif
