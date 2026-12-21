/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

/**
 * @file modem_control.h
 * @brief Modem command thread, AT processing, and session coordination.
 */

#ifndef ESP_PPP_MODEM_CONTROL_H
#define ESP_PPP_MODEM_CONTROL_H

/**
 * @brief Initialize the modem command thread and its dependencies.
 *
 * Initializes the modem UART, credential store, FSM, probe callback, and PPP
 * phase-dead callback, samples the boot Wi-Fi state, and starts the command
 * thread. The initial stored-credential join runs on that thread.
 *
 * @return 0 on success, or a negative error code if UART initialization fails.
 */
int modem_control_init(void);

/**
 * @brief Notify the command thread that the PPP link reached PHASE_DEAD.
 *
 * May be called from the PPP event context. Only posts an event; the command
 * thread performs UART, NAT, PPP, and response handling.
 */
void modem_control_notify_phase_dead(void);

#ifdef CONFIG_ZTEST
/** @brief Reset static command-thread state between ztest cases. */
void modem_control_test_reset(void);
/** @brief Post a boot-join event to the command thread. */
void modem_control_test_post_boot_join(void);
/** @brief Run the boot Wi-Fi state query and refresh the LED. */
void modem_control_test_query_boot_wifi(void);
#endif

#endif
