/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

/**
 * @file ppp_server.h
 * @brief PPP server lifecycle interface and phase-dead callback.
 */
#ifndef ESP_PPP_SERVER_H
#define ESP_PPP_SERVER_H

/**
 * @brief PHASE_DEAD notification callback.
 *
 * Runs on the network management event context, which must not touch the
 * UART; defer UART and session handling to its own thread.
 */
typedef void (*ppp_server_phase_dead_cb_t)(void);

/**
 * @brief Initialize the PPP server interface, address, and callbacks.
 *
 * Idempotent.
 *
 * @return 0 on success, or a negative error code.
 */
int ppp_server_init(void);

/**
 * @brief Set the PHASE_DEAD callback.
 *
 * @param cb Callback deferred to the command thread, or NULL to clear.
 */
void ppp_server_set_phase_dead_callback(ppp_server_phase_dead_cb_t cb);

/**
 * @brief Bring the PPP interface up and restart LCP.
 *
 * PPP traffic starts after this call; start_ppp() holds k_sched_lock() across
 * this call and the CONNECT write so queued PPP transmit work cannot send LCP
 * bytes before CONNECT.
 *
 * @return 0 on success, or a negative error code.
 */
int ppp_server_start(void);

/**
 * @brief Bring the PPP interface down.
 *
 * @return 0 on success (including already down), or a negative error code.
 */
int ppp_server_stop(void);

#ifdef CONFIG_ZTEST
/**
 * @brief Clear static PPP state and remove the event callback.
 */
void ppp_server_test_reset(void);
#endif

#endif
