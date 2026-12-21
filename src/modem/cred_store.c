/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

/**
 * @file cred_store.c
 * @brief Credential validation, RAM snapshot, and backend commit operations.
 */
#include <errno.h>
#include <string.h>

#include "cred_store.h"
#include "str_util.h"

/**
 * @brief Measure a NUL-terminated string within a maximum length.
 *
 * @param s String to inspect.
 * @param max_len Maximum allowed length before the terminator.
 * @param len Receives the measured length in bytes.
 * @return True when a terminator is found at or before @p max_len.
 */
static bool bounded_strlen(const char *s, size_t max_len, size_t *len)
{
	size_t i;

	for (i = 0U; i <= max_len; i++)
	{
		if (s[i] == '\0')
		{
			*len = i;
			return true;
		}
	}

	return false;
}

/**
 * @brief Check a byte range for characters forbidden in AT arguments.
 *
 * @param s Bytes to inspect.
 * @param len Number of bytes in @p s.
 * @return True when @p s contains a double quote or backslash.
 */
static bool has_forbidden_char(const char *s, size_t len)
{
	size_t i;

	for (i = 0U; i < len; i++)
	{
		if (s[i] == '"' || s[i] == '\\')
		{
			return true;
		}
	}

	return false;
}

/* Validate credential bounds and forbidden characters. */
int cred_store_validate_pair(const char *ssid, const char *psk)
{
	size_t ssid_len;
	size_t psk_len;

	if (ssid == NULL || psk == NULL)
	{
		return -EINVAL;
	}

	if (!bounded_strlen(ssid, AT_PARSER_MAX_SSID_LEN, &ssid_len) ||
		!bounded_strlen(psk, AT_PARSER_MAX_PSK_LEN, &psk_len))
	{
		return -EINVAL;
	}

	if (ssid_len == 0U)
	{
		return psk_len == 0U ? 0 : -EINVAL;
	}

	if (psk_len != 0U && psk_len < AT_PARSER_MIN_PSK_LEN)
	{
		return -EINVAL;
	}

	if (has_forbidden_char(ssid, ssid_len) ||
		has_forbidden_char(psk, psk_len))
	{
		return -EINVAL;
	}

	return 0;
}

/* Initialize a credential store instance; clears the snapshot and attaches
 * ops.
 */
void cred_store_init(struct cred_store *store,
					 const struct cred_store_ops *ops)
{
	if (store == NULL)
	{
		return;
	}

	memset(store, 0, sizeof(*store));
	store->ops = ops;
}

/* Load and validate credentials from the backend. Clears the snapshot first,
 * wipes the temporary PSK buffer before returning, and leaves the snapshot
 * empty with success when the backend has no stored pair.
 */
int cred_store_load(struct cred_store *store)
{
	char ssid[AT_PARSER_MAX_SSID_LEN + 1U] = {0};
	char psk[AT_PARSER_MAX_PSK_LEN + 1U] = {0};
	int ret;

	if (store == NULL)
	{
		return -EINVAL;
	}

	memset(&store->data, 0, sizeof(store->data));

	if (store->ops == NULL || store->ops->load == NULL)
	{
		ret = -ENOTSUP;
		goto out;
	}

	ret = store->ops->load(ssid, sizeof(ssid), psk, sizeof(psk));
	if (ret < 0)
	{
		goto out;
	}

	if (cred_store_validate_pair(ssid, psk) < 0)
	{
		ret = -EINVAL;
		goto out;
	}

	if (ssid[0] != '\0')
	{
		store->data.present = true;
		str_util_copy(store->data.ssid, sizeof(store->data.ssid), ssid);
		str_util_copy(store->data.psk, sizeof(store->data.psk), psk);
	}

	ret = 0;

out:
	memset(psk, 0, sizeof(psk));
	return ret;
}

/* Get the current credential snapshot; a NULL store returns a static empty
 * snapshot.
 */
const struct modem_cred_store *cred_store_get(const struct cred_store *store)
{
	static const struct modem_cred_store empty;

	if (store == NULL)
	{
		return &empty;
	}

	return &store->data;
}

/* Set a validated credential snapshot in RAM only. Ignores NULL stores,
 * invalid pairs, and an empty SSID; never calls the backend.
 */
void cred_store_set_volatile(struct cred_store *store, const char *ssid,
							 const char *psk)
{
	if (store == NULL)
	{
		return;
	}

	if (cred_store_validate_pair(ssid, psk) < 0 || ssid[0] == '\0')
	{
		return;
	}

	store->data.present = true;
	str_util_copy(store->data.ssid, sizeof(store->data.ssid), ssid);
	str_util_copy(store->data.psk, sizeof(store->data.psk), psk);
}

/* Save credentials to the backend and update the snapshot only after a
 * successful save; on failure the snapshot stays unchanged and the original
 * error is returned.
 */
int cred_store_commit(struct cred_store *store, const char *ssid,
					  const char *psk)
{
	int ret;

	if (store == NULL)
	{
		return -EINVAL;
	}

	if (cred_store_validate_pair(ssid, psk) < 0 || ssid[0] == '\0')
	{
		return -EINVAL;
	}

	if (store->ops == NULL || store->ops->save == NULL)
	{
		return -ENOTSUP;
	}

	ret = store->ops->save(ssid, psk);
	if (ret < 0)
	{
		return ret;
	}

	store->data.present = true;
	str_util_copy(store->data.ssid, sizeof(store->data.ssid), ssid);
	str_util_copy(store->data.psk, sizeof(store->data.psk), psk);

	return 0;
}
