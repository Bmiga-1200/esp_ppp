/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

/**
 * @file modem_uart.h
 * @brief Modem AT/PPP UART transport interface.
 */

#ifndef ESP_PPP_MODEM_UART_H
#define ESP_PPP_MODEM_UART_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/**
 * @brief RX notification callback.
 *
 * Invoked from the UART ISR after received bytes are queued in the ring
 * buffer. The callback runs outside the ring spinlock.
 */
typedef void (*modem_uart_rx_cb_t)(void);

/**
 * @brief Resolve and initialize the devicetree-chosen UART.
 *
 * Resets the RX ring and overflow flag and stores @p rx_cb. RX interrupts
 * remain disabled until modem_uart_rx_start().
 *
 * @param rx_cb Callback invoked when bytes are received, or NULL.
 * @return 0 on success, or -ENODEV when the UART device is not ready.
 */
int modem_uart_init(modem_uart_rx_cb_t rx_cb);

/** @brief Install the ISR handler and enable UART RX interrupts. */
void modem_uart_rx_start(void);

/** @brief Disable UART RX interrupts and drain the hardware FIFO. */
void modem_uart_rx_stop(void);

/** @brief Empty the RX ring buffer and clear the overflow flag. */
void modem_uart_rx_reset(void);

/**
 * @brief Pop one byte from the RX ring buffer.
 *
 * @param byte Destination for the received byte.
 * @return 1 when a byte was read, 0 when the ring is empty.
 */
int modem_uart_read(uint8_t *byte);

/**
 * @brief Read and clear the RX overflow flag atomically.
 *
 * @return True once after the ISR dropped bytes because the ring was full.
 */
bool modem_uart_rx_overflow_take(void);

/**
 * @brief Write bytes synchronously to the UART.
 *
 * @param data Bytes to write.
 * @param len Number of bytes in @p data.
 */
void modem_uart_write(const char *data, size_t len);

#ifdef CONFIG_ZTEST
/**
 * @brief Inject bytes through the RX ring and callback path for testing.
 *
 * @param data Bytes to inject.
 * @param len Number of bytes in @p data.
 */
void modem_uart_test_rx_inject(const uint8_t *data, size_t len);
#endif

#endif
