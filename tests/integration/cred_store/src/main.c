/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

/*
 * Settings/NVS credential-store integration suite (VS-IT-01).
 *
 * Exercises the real Settings backend on simulated flash. Protects durable
 * pair persistence across store instances, removal of the stored PSK for open
 * networks, snapshot clearing on malformed or invalid stored values, and
 * rollback or rollback-failure handling after partial saves.
 */

#include <errno.h>
#include <stdbool.h>
#include <string.h>

#include <zephyr/settings/settings.h>
#include <zephyr/ztest.h>

#include "cred_store.h"

#define SSID_KEY "esp_ppp/wifi/ssid"
#define PSK_KEY "esp_ppp/wifi/psk"

enum load_fault {
	LOAD_FAULT_NONE,
	LOAD_FAULT_SHORT_READ,
	LOAD_FAULT_READ_ERROR,
};

static bool fail_ssid_save;
static bool fail_psk_save;
static bool fail_restore_ssid;
static int ssid_save_calls;
static enum load_fault load_fault;

extern int __real_settings_save_one(const char *name, const void *value,
				    size_t val_len);
extern int __real_settings_load_subtree_direct(const char *subtree,
						settings_load_direct_cb cb, void *param);

static ssize_t fake_short_read(void *cb_arg, void *data, size_t len)
{
	size_t count = len > 1U ? len - 1U : 0U;

	ARG_UNUSED(cb_arg);
	memset(data, 'x', count);
	return (ssize_t)count;
}

static ssize_t fake_read_error(void *cb_arg, void *data, size_t len)
{
	ARG_UNUSED(cb_arg);
	ARG_UNUSED(data);
	ARG_UNUSED(len);
	return -EIO;
}

int __wrap_settings_load_subtree_direct(const char *subtree,
					settings_load_direct_cb cb, void *param)
{
	if (load_fault == LOAD_FAULT_SHORT_READ) {
		return cb("ssid", 4, fake_short_read, NULL, param);
	}
	if (load_fault == LOAD_FAULT_READ_ERROR) {
		return cb("ssid", 4, fake_read_error, NULL, param);
	}

	return __real_settings_load_subtree_direct(subtree, cb, param);
}

int __wrap_settings_save_one(const char *name, const void *value,
			     size_t val_len)
{
	if (fail_ssid_save && strcmp(name, SSID_KEY) == 0) {
		return -EIO;
	}
	if (fail_psk_save && strcmp(name, PSK_KEY) == 0) {
		return -EIO;
	}
	if (strcmp(name, SSID_KEY) == 0) {
		ssid_save_calls++;
		if (fail_restore_ssid && ssid_save_calls == 2) {
			return -ENOSPC;
		}
	}

	return __real_settings_save_one(name, value, val_len);
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	fail_ssid_save = false;
	fail_psk_save = false;
	fail_restore_ssid = false;
	load_fault = LOAD_FAULT_NONE;

	zassert_ok(settings_subsys_init());
	zassert_ok(settings_save_one(SSID_KEY, NULL, 0));
	zassert_ok(settings_save_one(PSK_KEY, NULL, 0));
	ssid_save_calls = 0;
}

/* Real Settings/NVS backend on the flash simulator. */
ZTEST(cred_store_settings, test_commit_persists_across_instances)
{
	struct cred_store first;
	struct cred_store second;
	char buf[64];
	ssize_t len;

	cred_store_init(&first, cred_store_settings_ops());
	zassert_not_null(cred_store_settings_ops());
	zassert_ok(cred_store_load(&first));
	zassert_false(cred_store_get(&first)->present);

	zassert_ok(cred_store_commit(&first, "office", "office-pass"));
	zassert_true(cred_store_get(&first)->present);

	/* The Settings keys use the documented specification paths
	 * (docs/05-interface-specification.md).
	 */
	len = settings_load_one(SSID_KEY, buf, sizeof(buf));
	zassert_equal(len, (ssize_t)strlen("office"));
	zassert_mem_equal(buf, "office", len);

	len = settings_load_one(PSK_KEY, buf, sizeof(buf));
	zassert_equal(len, (ssize_t)strlen("office-pass"));
	zassert_mem_equal(buf, "office-pass", len);

	/* A fresh store loads the persisted pair as at boot. */
	cred_store_init(&second, cred_store_settings_ops());
	zassert_ok(cred_store_load(&second));
	zassert_true(cred_store_get(&second)->present);
	zassert_str_equal(cred_store_get(&second)->ssid, "office");
	zassert_str_equal(cred_store_get(&second)->psk, "office-pass");
}

ZTEST(cred_store_settings, test_malformed_values_rejected)
{
	char oversized_ssid[AT_PARSER_MAX_SSID_LEN + 1U];
	char oversized_psk[AT_PARSER_MAX_PSK_LEN + 1U];
	struct cred_store store;

	memset(oversized_ssid, 'S', sizeof(oversized_ssid));
	memset(oversized_psk, 'P', sizeof(oversized_psk));
	cred_store_init(&store, cred_store_settings_ops());

	/* An oversized SSID with a valid PSK is rejected and clears the
	 * snapshot.
	 */
	zassert_ok(settings_save_one(SSID_KEY, oversized_ssid,
				     sizeof(oversized_ssid)));
	zassert_ok(settings_save_one(PSK_KEY, "office-pass",
				     strlen("office-pass")));
	zassert_equal(cred_store_load(&store), -EINVAL);
	zassert_false(cred_store_get(&store)->present);

	/* A valid SSID with an oversized PSK is rejected and clears the
	 * snapshot.
	 */
	zassert_ok(settings_save_one(SSID_KEY, NULL, 0));
	zassert_ok(settings_save_one(PSK_KEY, NULL, 0));
	zassert_ok(settings_save_one(SSID_KEY, "office", strlen("office")));
	zassert_ok(settings_save_one(PSK_KEY, oversized_psk,
				     sizeof(oversized_psk)));
	zassert_equal(cred_store_load(&store), -EINVAL);
	zassert_false(cred_store_get(&store)->present);

	/* Storage with a PSK but no SSID is malformed and clears the snapshot. */
	zassert_ok(settings_save_one(PSK_KEY, NULL, 0));
	zassert_ok(settings_save_one(SSID_KEY, NULL, 0));
	zassert_ok(settings_save_one(PSK_KEY, "office-pass",
				     strlen("office-pass")));
	zassert_equal(cred_store_load(&store), -EINVAL);
	zassert_false(cred_store_get(&store)->present);

	/* Unknown keys in the subtree are ignored when the stored pair is valid. */
	zassert_ok(settings_save_one(SSID_KEY, "office", strlen("office")));
	zassert_ok(settings_save_one("esp_ppp/wifi/extra", "x", 1));
	zassert_ok(cred_store_load(&store));
	zassert_true(cred_store_get(&store)->present);
	zassert_str_equal(cred_store_get(&store)->ssid, "office");
	zassert_str_equal(cred_store_get(&store)->psk, "office-pass");
}

ZTEST(cred_store_settings, test_open_network_persists_and_rolls_back)
{
	struct cred_store open;
	struct cred_store check;
	char buf[64];
	ssize_t len;

	cred_store_init(&open, cred_store_settings_ops());
	zassert_ok(cred_store_commit(&open, "open-net", ""));
	zassert_true(cred_store_get(&open)->present);
	zassert_str_equal(cred_store_get(&open)->ssid, "open-net");
	zassert_str_equal(cred_store_get(&open)->psk, "");

	len = settings_load_one(SSID_KEY, buf, sizeof(buf));
	zassert_equal(len, (ssize_t)strlen("open-net"));
	zassert_mem_equal(buf, "open-net", len);
	zassert_equal(settings_load_one(PSK_KEY, buf, sizeof(buf)), 0);

	cred_store_init(&check, cred_store_settings_ops());
	zassert_ok(cred_store_load(&check));
	zassert_true(cred_store_get(&check)->present);
	zassert_str_equal(cred_store_get(&check)->ssid, "open-net");
	zassert_str_equal(cred_store_get(&check)->psk, "");

	/* A failed PSK write keeps the stored open network intact in RAM and
	 * NVS.
	 */
	fail_psk_save = true;
	zassert_equal(cred_store_commit(&open, "new-net", "new-pass"), -EIO);
	fail_psk_save = false;
	zassert_true(cred_store_get(&open)->present);
	zassert_str_equal(cred_store_get(&open)->ssid, "open-net");
	zassert_str_equal(cred_store_get(&open)->psk, "");
	len = settings_load_one(SSID_KEY, buf, sizeof(buf));
	zassert_equal(len, (ssize_t)strlen("open-net"));
	zassert_mem_equal(buf, "open-net", len);
	zassert_equal(settings_load_one(PSK_KEY, buf, sizeof(buf)), 0);

	cred_store_init(&check, cred_store_settings_ops());
	zassert_ok(cred_store_load(&check));
	zassert_true(cred_store_get(&check)->present);
	zassert_str_equal(cred_store_get(&check)->ssid, "open-net");
	zassert_str_equal(cred_store_get(&check)->psk, "");

	/* Switching from open to secured to open removes the stored PSK key. */
	zassert_ok(cred_store_commit(&open, "new-net", "new-pass"));
	cred_store_init(&check, cred_store_settings_ops());
	zassert_ok(cred_store_load(&check));
	zassert_true(cred_store_get(&check)->present);
	zassert_str_equal(cred_store_get(&check)->ssid, "new-net");
	zassert_str_equal(cred_store_get(&check)->psk, "new-pass");

	zassert_ok(cred_store_commit(&open, "open-net", ""));
	zassert_equal(settings_load_one(PSK_KEY, buf, sizeof(buf)), 0);
	cred_store_init(&check, cred_store_settings_ops());
	zassert_ok(cred_store_load(&check));
	zassert_true(cred_store_get(&check)->present);
	zassert_str_equal(cred_store_get(&check)->ssid, "open-net");
	zassert_str_equal(cred_store_get(&check)->psk, "");
}

ZTEST(cred_store_settings, test_load_read_errors_clear_store)
{
	struct cred_store store;

	cred_store_init(&store, cred_store_settings_ops());

	load_fault = LOAD_FAULT_SHORT_READ;
	zassert_equal(cred_store_load(&store), -EINVAL);
	zassert_false(cred_store_get(&store)->present);

	load_fault = LOAD_FAULT_READ_ERROR;
	zassert_equal(cred_store_load(&store), -EIO);
	zassert_false(cred_store_get(&store)->present);
}

ZTEST(cred_store_settings, test_partial_save_restores_previous_pair)
{
	struct cred_store first;
	struct cred_store second;
	struct cred_store check;
	char buf[64];
	ssize_t len;

	cred_store_init(&first, cred_store_settings_ops());
	zassert_ok(cred_store_commit(&first, "old-net", "old-pass"));

	cred_store_init(&second, cred_store_settings_ops());
	zassert_ok(cred_store_load(&second));

	fail_psk_save = true;
	zassert_equal(cred_store_commit(&second, "new-net", "new-pass"), -EIO);
	zassert_str_equal(cred_store_get(&second)->ssid, "old-net");
	zassert_str_equal(cred_store_get(&second)->psk, "old-pass");
	fail_psk_save = false;

	len = settings_load_one(SSID_KEY, buf, sizeof(buf));
	zassert_equal(len, (ssize_t)strlen("old-net"));
	zassert_mem_equal(buf, "old-net", len);
	len = settings_load_one(PSK_KEY, buf, sizeof(buf));
	zassert_equal(len, (ssize_t)strlen("old-pass"));
	zassert_mem_equal(buf, "old-pass", len);

	cred_store_init(&check, cred_store_settings_ops());
	zassert_ok(cred_store_load(&check));
	zassert_true(cred_store_get(&check)->present);
	zassert_str_equal(cred_store_get(&check)->ssid, "old-net");
	zassert_str_equal(cred_store_get(&check)->psk, "old-pass");
}

ZTEST(cred_store_settings, test_partial_save_from_empty_leaves_none)
{
	struct cred_store store;
	struct cred_store check;
	char buf[64];

	cred_store_init(&store, cred_store_settings_ops());

	fail_psk_save = true;
	zassert_equal(cred_store_commit(&store, "new-net", "new-pass"), -EIO);
	zassert_false(cred_store_get(&store)->present);
	fail_psk_save = false;

	cred_store_init(&check, cred_store_settings_ops());
	zassert_ok(cred_store_load(&check));
	zassert_false(cred_store_get(&check)->present);
	zassert_equal(settings_load_one(SSID_KEY, buf, sizeof(buf)), 0);

	fail_ssid_save = true;
	zassert_equal(cred_store_commit(&store, "new-net", "new-pass"), -EIO);
	zassert_false(cred_store_get(&store)->present);
	fail_ssid_save = false;

	cred_store_init(&check, cred_store_settings_ops());
	zassert_ok(cred_store_load(&check));
	zassert_false(cred_store_get(&check)->present);
}

ZTEST(cred_store_settings, test_semantically_invalid_values_rejected)
{
	static const struct {
		const char *name;
		const char *ssid;
		const char *psk;
	} cases[] = {
		{"short psk", "office", "short77"},
		{"64-hex psk", "office",
		 "0123456789abcdef0123456789abcdef"
		 "0123456789abcdef0123456789abcdef"},
		{"quote in ssid", "of\"fice", "office-pass"},
		{"backslash in psk", "office", "off\\ice-pass"},
	};
	struct cred_store store;
	size_t i;

	cred_store_init(&store, cred_store_settings_ops());

	for (i = 0U; i < ARRAY_SIZE(cases); i++) {
		char buf[64];

		/* Rejection clears the snapshot even when a valid durable pair
		 * exists.
		 */
		zassert_ok(cred_store_commit(&store, "old-net", "old-pass"));
		zassert_true(cred_store_get(&store)->present);

		zassert_ok(settings_save_one(SSID_KEY, cases[i].ssid,
					     strlen(cases[i].ssid)));
		zassert_ok(settings_save_one(PSK_KEY, cases[i].psk,
					     strlen(cases[i].psk)));
		zassert_equal(cred_store_load(&store), -EINVAL, "%s",
			      cases[i].name);
		zassert_false(cred_store_get(&store)->present, "%s",
			      cases[i].name);
		zassert_str_equal(cred_store_get(&store)->ssid, "", "%s",
				  cases[i].name);
		zassert_str_equal(cred_store_get(&store)->psk, "", "%s",
				  cases[i].name);

		/* Malformed keys remain in Settings/NVS; only the RAM snapshot
		 * is cleared.
		 */
		zassert_equal(settings_load_one(SSID_KEY, buf, sizeof(buf)),
			      (ssize_t)strlen(cases[i].ssid));
		zassert_mem_equal(buf, cases[i].ssid, strlen(cases[i].ssid));
		zassert_equal(settings_load_one(PSK_KEY, buf, sizeof(buf)),
			      (ssize_t)strlen(cases[i].psk));
		zassert_mem_equal(buf, cases[i].psk, strlen(cases[i].psk));
	}
}

ZTEST(cred_store_settings, test_partial_save_keeps_write_error_when_restore_fails)
{
	struct cred_store store;

	cred_store_init(&store, cred_store_settings_ops());
	zassert_ok(cred_store_commit(&store, "old-net", "old-pass"));

	ssid_save_calls = 0;
	fail_psk_save = true;
	fail_restore_ssid = true;
	zassert_equal(cred_store_commit(&store, "new-net", "new-pass"), -EIO);
	fail_psk_save = false;
	fail_restore_ssid = false;

	/* The initial write error takes precedence over the rollback error. */
	zassert_true(ssid_save_calls >= 2, "restore write was attempted");
	zassert_str_equal(cred_store_get(&store)->ssid, "old-net");
	zassert_str_equal(cred_store_get(&store)->psk, "old-pass");
}

ZTEST_SUITE(cred_store_settings, NULL, NULL, before, NULL, NULL);
