/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

/**
 * @file cred_store.h
 * @brief Credential validation, RAM snapshot, and settings backend interface.
 */

#ifndef ESP_PPP_CRED_STORE_H
#define ESP_PPP_CRED_STORE_H

#include <stdbool.h>
#include <stddef.h>

#include "at_parser.h"

/** @brief Snapshot of the current stored credentials. */
struct modem_cred_store
{
	bool present; /**< True when an SSID/PSK pair is stored. */
	char ssid[AT_PARSER_MAX_SSID_LEN + 1U]; /**< NUL-terminated SSID. */
	char psk[AT_PARSER_MAX_PSK_LEN + 1U]; /**< NUL-terminated PSK; empty for open networks. */
};

/** @brief Persistence operations for the credential backend.
 *
 * The FSM only reads a snapshot. cred_store_commit() writes the backend and
 * updates the snapshot only after a successful save.
 */
struct cred_store_ops
{
	/**
	 * @brief Read the persisted credentials.
	 *
	 * @param ssid Output buffer for the SSID.
	 * @param ssid_size Capacity of @p ssid in bytes.
	 * @param psk Output buffer for the PSK.
	 * @param psk_size Capacity of @p psk in bytes.
	 * @return 0 when nothing is stored or loading succeeds, or a negative
	 * error code on failure.
	 */
	int (*load)(char *ssid, size_t ssid_size, char *psk, size_t psk_size);
	/**
	 * @brief Persist both credential values.
	 *
	 * An empty @p psk represents an open network and removes any stored PSK.
	 * The backend must leave the previous pair intact on failure.
	 *
	 * @param ssid SSID to persist.
	 * @param psk PSK to persist.
	 * @return 0 on success, or a negative error code on failure.
	 */
	int (*save)(const char *ssid, const char *psk);
};

/** @brief Credential store state and backend operations. */
struct cred_store
{
	const struct cred_store_ops *ops; /**< Backend operations, or NULL. */
	struct modem_cred_store data; /**< In-RAM credential snapshot. */
};

/**
 * @brief Initialize a credential store instance.
 *
 * Clears the instance and attaches @p ops without touching storage.
 *
 * @param store Store to initialize.
 * @param ops Backend operations, or NULL for a read-only-empty store.
 */
void cred_store_init(struct cred_store *store,
					 const struct cred_store_ops *ops);

/**
 * @brief Validate a credential pair with the AT+CWJAP rules.
 *
 * The pair is valid when both values are empty (absent store), or when the
 * SSID is 1..32 bytes and the PSK is either empty (open network) or 8..63
 * bytes. Neither value may contain a double quote or backslash. A non-empty
 * PSK with an empty SSID is invalid.
 *
 * @param ssid NUL-terminated SSID to validate.
 * @param psk NUL-terminated PSK to validate.
 * @return 0 when valid, or -EINVAL when invalid or a pointer is NULL.
 */
int cred_store_validate_pair(const char *ssid, const char *psk);

/**
 * @brief Load credentials from the configured backend into the snapshot.
 *
 * Clears the snapshot before loading. Leaves it empty on error or when the
 * backend reports no stored pair.
 *
 * @param store Store to update.
 * @return 0 on success, -EINVAL for an invalid store or pair, or another
 * negative backend error code.
 */
int cred_store_load(struct cred_store *store);

/**
 * @brief Get the current credential snapshot.
 *
 * @param store Store to read.
 * @return Pointer to the internal snapshot, or a static empty snapshot when
 * @p store is NULL.
 */
const struct modem_cred_store *cred_store_get(const struct cred_store *store);

/**
 * @brief Persist a validated pair and update the snapshot.
 *
 * Writes the backend first. On success the snapshot is replaced; on failure
 * the previous snapshot remains intact.
 *
 * @param store Store to update.
 * @param ssid NUL-terminated SSID.
 * @param psk NUL-terminated PSK, or empty for an open network.
 * @return 0 on success, -EINVAL for invalid input, -ENOTSUP without a save
 * operation, or the backend error code.
 */
int cred_store_commit(struct cred_store *store, const char *ssid,
					  const char *psk);

/**
 * @brief Populate the snapshot in RAM without using the backend.
 *
 * Intended for the development-only Kconfig credential fallback; the values
 * are never persisted. Invalid pairs and empty SSIDs are ignored.
 *
 * @param store Store to update.
 * @param ssid NUL-terminated SSID.
 * @param psk NUL-terminated PSK.
 */
void cred_store_set_volatile(struct cred_store *store, const char *ssid,
							 const char *psk);

/**
 * @brief Get the Settings backend operations.
 *
 * @return Operations pointer, or NULL when CONFIG_SETTINGS is disabled.
 */
const struct cred_store_ops *cred_store_settings_ops(void);

#endif
