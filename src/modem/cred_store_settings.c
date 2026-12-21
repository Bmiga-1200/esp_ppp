/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

/**
 * @file cred_store_settings.c
 * @brief Settings backend for credential persistence.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/logging/log.h>

#include "cred_store.h"

LOG_MODULE_REGISTER(esp_ppp_cred, CONFIG_LOG_DEFAULT_LEVEL);

#define CRED_STORE_SUBTREE "esp_ppp/wifi"
#define CRED_STORE_KEY_SSID CRED_STORE_SUBTREE "/ssid"
#define CRED_STORE_KEY_PSK CRED_STORE_SUBTREE "/psk"

#define CRED_STORE_KEY_SSID_LEAF "ssid"
#define CRED_STORE_KEY_PSK_LEAF "psk"

#ifdef CONFIG_SETTINGS
#include <zephyr/settings/settings.h>

/** @brief Buffers and status shared with one Settings subtree load. */
struct load_ctx
{
	char *ssid; /**< SSID output buffer. */
	size_t ssid_size; /**< Capacity of @ref ssid in bytes. */
	char *psk; /**< PSK output buffer. */
	size_t psk_size; /**< Capacity of @ref psk in bytes. */
	int error; /**< First callback error, or 0. */
};

/**
 * @brief Load one credential key from the Settings subtree.
 *
 * Called for each key under `esp_ppp/wifi`. Handles the `ssid` and `psk`
 * leaves, ignores other keys, rejects values that do not fit or read short,
 * and copies accepted bytes with a NUL terminator. The first error is stored
 * in @p param because settings_load_subtree_direct() does not propagate
 * callback errors reliably.
 *
 * @param key Leaf key name.
 * @param len Stored value length in bytes.
 * @param read_cb Settings read callback.
 * @param cb_arg Callback argument passed to @p read_cb.
 * @param param Pointer to the load context.
 * @return 0 on success, or a negative error code.
 */
static int load_cb(const char *key, size_t len, settings_read_cb read_cb,
				   void *cb_arg, void *param)
{
	struct load_ctx *ctx = param;
	char *dst;
	size_t size;
	ssize_t rc;

	if (strcmp(key, CRED_STORE_KEY_SSID_LEAF) == 0)
	{
		dst = ctx->ssid;
		size = ctx->ssid_size;
	}
	else if (strcmp(key, CRED_STORE_KEY_PSK_LEAF) == 0)
	{
		dst = ctx->psk;
		size = ctx->psk_size;
	}
	else
	{
		return 0;
	}

	if (len >= size)
	{
		ctx->error = -EINVAL;
		return -EINVAL;
	}

	rc = read_cb(cb_arg, dst, len);
	if (rc < 0)
	{
		ctx->error = (int)rc;
		return (int)rc;
	}
	if ((size_t)rc != len)
	{
		ctx->error = -EINVAL;
		return -EINVAL;
	}

	dst[rc] = '\0';

	return 0;
}

/**
 * @brief Initialize the Settings subsystem before an operation.
 *
 * @return 0 on success, or a negative error code.
 */
static int settings_ensure_ready(void)
{
	return settings_subsys_init();
}

/**
 * @brief Clear credential output buffers.
 *
 * @param ssid SSID buffer to clear.
 * @param psk PSK buffer to clear.
 */
static void clear_creds(char *ssid, char *psk)
{
	ssid[0] = '\0';
	psk[0] = '\0';
}

/**
 * @brief Read raw credential values from the Settings subtree.
 *
 * Clears both buffers before reading and on any failure. Pair semantics are
 * not validated here; cred_store_validate_pair() is the single validator.
 *
 * @param ssid Output buffer for the stored SSID.
 * @param ssid_size Capacity of @p ssid in bytes.
 * @param psk Output buffer for the stored PSK.
 * @param psk_size Capacity of @p psk in bytes.
 * @return 0 on success, or a negative error code.
 */
static int load_creds_raw(char *ssid, size_t ssid_size, char *psk,
						  size_t psk_size)
{
	struct load_ctx ctx = {
		.ssid = ssid,
		.ssid_size = ssid_size,
		.psk = psk,
		.psk_size = psk_size,
	};
	int ret;

	clear_creds(ssid, psk);

	ret = settings_load_subtree_direct(CRED_STORE_SUBTREE, load_cb, &ctx);
	if (ret < 0 || ctx.error < 0)
	{
		clear_creds(ssid, psk);
		return ret < 0 ? ret : ctx.error;
	}

	return 0;
}

/**
 * @brief Load credential values from the Settings backend.
 *
 * Validates the output buffers, initializes Settings, and reads the subtree.
 * Buffers are cleared on failure.
 *
 * @param ssid Output buffer for the stored SSID.
 * @param ssid_size Capacity of @p ssid in bytes.
 * @param psk Output buffer for the stored PSK.
 * @param psk_size Capacity of @p psk in bytes.
 * @return 0 on success, or a negative error code.
 */
static int settings_load_creds(char *ssid, size_t ssid_size, char *psk,
							   size_t psk_size)
{
	int ret;

	if (ssid == NULL || psk == NULL || ssid_size == 0U || psk_size == 0U)
	{
		return -EINVAL;
	}

	ret = settings_ensure_ready();
	if (ret < 0)
	{
		clear_creds(ssid, psk);
		return ret;
	}

	return load_creds_raw(ssid, ssid_size, psk, psk_size);
}

/**
 * @brief Save credential values to the Settings backend.
 *
 * Writes the SSID and PSK as two separate keys; an empty PSK deletes the PSK
 * key for an open network. If the PSK write fails, the previous SSID is
 * restored (or removed if none existed) and the original write error is
 * returned. The pair is not power-loss atomic across the two keys; on a later
 * boot, a mismatched pair is rejected by the pair validator.
 *
 * @param ssid SSID to save.
 * @param psk PSK to save, or empty for an open network.
 * @return 0 on success, or a negative error code.
 */
static int settings_save_creds(const char *ssid, const char *psk)
{
	char old_ssid[AT_PARSER_MAX_SSID_LEN + 1U];
	char old_psk[AT_PARSER_MAX_PSK_LEN + 1U];
	int ret;
	int restore;

	ret = settings_ensure_ready();
	if (ret < 0)
	{
		return ret;
	}

	/* Capture the old pair so a failed PSK write can restore the SSID. */
	ret = load_creds_raw(old_ssid, sizeof(old_ssid),
						 old_psk, sizeof(old_psk));
	if (ret < 0)
	{
		clear_creds(old_ssid, old_psk);
	}

	/* The SSID and PSK are separate Settings keys, so the pair is not
	 * power-loss atomic across the two writes. If a reset lands between
	 * them, the next boot can see a mismatched pair, which the pair
	 * validator rejects instead of joining with it.
	 */
	ret = settings_save_one(CRED_STORE_KEY_SSID, ssid, strlen(ssid));
	if (ret < 0)
	{
		memset(old_psk, 0, sizeof(old_psk));
		return ret;
	}

	/* Settings deletes a key when the value length is zero; an open network
	 * has no PSK key.
	 */
	ret = psk[0] == '\0'
			  ? settings_save_one(CRED_STORE_KEY_PSK, NULL, 0)
			  : settings_save_one(CRED_STORE_KEY_PSK, psk, strlen(psk));
	if (ret < 0)
	{
		int write_ret = ret;

		restore = old_ssid[0] != '\0'
					  ? settings_save_one(CRED_STORE_KEY_SSID, old_ssid,
										  strlen(old_ssid))
					  : settings_save_one(CRED_STORE_KEY_SSID, NULL, 0);
		if (restore < 0)
		{
			LOG_WRN("failed to restore SSID after PSK write error: %d",
					restore);
		}
		memset(old_psk, 0, sizeof(old_psk));
		return write_ret;
	}

	memset(old_psk, 0, sizeof(old_psk));
	return 0;
}

/** @brief Settings-backed credential store operations. */
static const struct cred_store_ops settings_ops = {
	.load = settings_load_creds,
	.save = settings_save_creds,
};
#endif /* CONFIG_SETTINGS */

/* Get the Settings-backed credential store operations; NULL when
 * CONFIG_SETTINGS is disabled.
 */
const struct cred_store_ops *cred_store_settings_ops(void)
{
#ifdef CONFIG_SETTINGS
	return &settings_ops;
#else
	return NULL;
#endif
}
