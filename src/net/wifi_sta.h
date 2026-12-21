/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

/**
 * @file wifi_sta.h
 * @brief Wi-Fi station join, retry, status, and router interface.
 */

#ifndef ESP_PPP_WIFI_STA_H
#define ESP_PPP_WIFI_STA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct net_if;
struct net_in_addr;

/* wifi_connect_req_params.timeout is in seconds, and 0 means "no timer":
 * the ESP32 driver arms its connect timer only when it is greater than 0.
 * 30 s stays inside the 60 s the driver's Wi-Fi connect test allows.
 */
#define WIFI_STA_CONNECT_TIMEOUT_S 30

/* The driver cancels its connect timer when association completes and raises
 * the join result only from the DHCP bound event, so the modem FSM allows a
 * 15 s DHCP grace period on top of the driver connect timeout.
 */
#define WIFI_STA_JOIN_DEADLINE_MS \
	(WIFI_STA_CONNECT_TIMEOUT_S * 1000U + 15000U)

/** @brief Wi-Fi station events. */
enum wifi_sta_event
{
	WIFI_STA_JOINING,	/**< Join attempt started. */
	WIFI_STA_JOINED,	/**< Join succeeded. */
	WIFI_STA_FAILED,	/**< One join attempt failed and a retry is scheduled. */
	WIFI_STA_EXHAUSTED, /**< All retry attempts failed. */
};

/** @brief Station event callback type. */
typedef void (*wifi_sta_event_callback_t)(enum wifi_sta_event event);

/** @brief Last join failure stage.
 *
 * The ESP32 driver maps its connected state to WIFI_STATE_COMPLETED;
 * WIFI_STATE_ASSOCIATED is the first state that reports the station on an AP.
 */
enum wifi_sta_stage
{
	WIFI_STA_STAGE_NONE = 0, /**< No failure stage. */
	WIFI_STA_STAGE_ASSOC,	 /**< Association failed. */
	WIFI_STA_STAGE_DHCP,	 /**< Associated but no IPv4 address by the deadline. */
	WIFI_STA_STAGE_TIMEOUT,	 /**< Driver connect timed out. */
};

/**
 * @brief Initialize the Wi-Fi station interface and event callbacks.
 *
 * Idempotent.
 *
 * @return 0 on success, or a negative error code.
 */
int wifi_sta_init(void);

/**
 * @brief Start joining a Wi-Fi network.
 *
 * Validates lengths, starts retry accounting from zero, snapshots the
 * credentials, and requests the connection with a 30 s driver timeout.
 *
 * @param ssid NUL-terminated SSID, 1..32 bytes.
 * @param psk NUL-terminated PSK; empty selects an open network.
 * @return 0 on success, or a negative error code.
 */
int wifi_sta_join(const char *ssid, const char *psk);

/**
 * @brief Disconnect the station interface and cancel any pending retry.
 *
 * @return 0 on success, -ENODEV before initialization, or a negative error.
 */
int wifi_sta_disconnect_iface(void);

/**
 * @brief Register the station event callback.
 *
 * @param callback Event callback, or NULL to clear.
 */
void wifi_sta_set_event_callback(wifi_sta_event_callback_t callback);

/**
 * @brief Query association and IPv4 address status.
 *
 * Both outputs stay false when the driver cannot answer. Used by AT+CWJAP?
 * to distinguish an association stall from a DHCP stall.
 *
 * @param associated Receives association status.
 * @param ip_up Receives whether the interface has a preferred IPv4 address.
 * @return 0 on success, or a negative error code.
 */
int wifi_sta_query(bool *associated, bool *ip_up);

/**
 * @brief Format the Wi-Fi interface gateway as dotted-quad text.
 *
 * Writes "0.0.0.0" when DHCP set no gateway, so AT+CWJAP? always has a third
 * field.
 *
 * @param buf Output buffer of at least NET_IPV4_ADDR_LEN bytes.
 * @param len Capacity of @p buf.
 * @return 0 on success, -EINVAL for invalid output parameters, or -ENODEV
 * before the station interface is available (after writing "0.0.0.0").
 */
int wifi_sta_gateway(char *buf, size_t len);

/**
 * @brief Get the last join failure stage.
 *
 * @return Stage of the last failed join, or NONE after a success.
 */
enum wifi_sta_stage wifi_sta_last_stage(void);

/**
 * @brief Install the DHCP gateway as the interface default router.
 *
 * Replaces any router installed by an earlier DHCP bind. Called on
 * NET_EVENT_IPV4_DHCP_BOUND. A lifetime of 0 or UINT32_MAX means "never
 * expires". The gateway is also stored as the interface gateway value.
 *
 * @param iface Wi-Fi interface.
 * @param gw Gateway address.
 * @param lease_s Lease duration in seconds.
 * @return 0 on success, or a negative error code.
 */
int wifi_sta_router_install(struct net_if *iface, const struct net_in_addr *gw,
							uint32_t lease_s);

/**
 * @brief Remove the default router installed for a gateway.
 *
 * @param iface Interface to modify.
 * @param gw Gateway address to remove.
 * @return 0 on success, -ENOENT when no matching router exists, or another
 * negative error code.
 */
int wifi_sta_router_remove(struct net_if *iface, const struct net_in_addr *gw);

#ifdef CONFIG_ZTEST
/**
 * @brief Clear static station state and remove event callbacks for testing.
 */
void wifi_sta_test_reset(void);
#endif

#endif
