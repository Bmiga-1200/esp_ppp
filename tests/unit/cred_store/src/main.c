/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

/*
 * Credential-store unit suite (VS-UT-02).
 *
 * Uses an in-RAM backend double to protect pair validation and snapshot rules
 * (FR-19, FR-20, FR-24), invalid commit rejection without a backend save,
 * volatile updates, and load handling of empty, open-network and invalid
 * stored pairs. Partial-save rollback is covered by VS-IT-01.
 */

#include <string.h>

#include <zephyr/ztest.h>

#include "cred_store.h"

/* Test backend double: in-RAM values with programmable load/save results. */
static char fake_ssid[AT_PARSER_MAX_SSID_LEN + 1U];
static char fake_psk[AT_PARSER_MAX_PSK_LEN + 1U];
static bool fake_ssid_no_nul;
static bool fake_psk_no_nul;
static bool fake_load_noop;
static int fake_save_result;
static int fake_save_calls;

static void fake_reset(bool present)
{
	strcpy(fake_ssid, present ? "home" : "");
	strcpy(fake_psk, present ? "home-pass" : "");
	fake_ssid_no_nul = false;
	fake_psk_no_nul = false;
	fake_load_noop = false;
	fake_save_result = 0;
	fake_save_calls = 0;
}

static int fake_load(char *ssid, size_t ssid_size, char *psk, size_t psk_size)
{
	if (fake_load_noop) {
		return 0;
	}
	if (fake_ssid_no_nul) {
		memset(ssid, 's', ssid_size);
	} else {
		strncpy(ssid, fake_ssid, ssid_size - 1U);
		ssid[ssid_size - 1U] = '\0';
	}
	if (fake_psk_no_nul) {
		memset(psk, 'p', psk_size);
	} else {
		strncpy(psk, fake_psk, psk_size - 1U);
		psk[psk_size - 1U] = '\0';
	}

	return 0;
}

static int fake_save(const char *ssid, const char *psk)
{
	fake_save_calls++;

	if (fake_save_result < 0) {
		return fake_save_result;
	}

	strcpy(fake_ssid, ssid);
	strcpy(fake_psk, psk);

	return 0;
}

static const struct cred_store_ops fake_ops = {
	.load = fake_load,
	.save = fake_save,
};

ZTEST(cred_store, test_load_empty)
{
	struct cred_store store;

	fake_reset(false);
	cred_store_init(&store, &fake_ops);

	zassert_ok(cred_store_load(&store));
	zassert_false(cred_store_get(&store)->present);
}

ZTEST(cred_store, test_load_present)
{
	struct cred_store store;

	fake_reset(true);
	cred_store_init(&store, &fake_ops);

	zassert_ok(cred_store_load(&store));
	zassert_true(cred_store_get(&store)->present);
	zassert_str_equal(cred_store_get(&store)->ssid, "home");
	zassert_str_equal(cred_store_get(&store)->psk, "home-pass");
}

ZTEST(cred_store, test_commit_success_updates_snapshot)
{
	struct cred_store store;

	fake_reset(false);
	cred_store_init(&store, &fake_ops);
	zassert_ok(cred_store_load(&store));

	zassert_ok(cred_store_commit(&store, "office", "office-pass"));
	zassert_equal(fake_save_calls, 1);
	zassert_true(cred_store_get(&store)->present);
	zassert_str_equal(cred_store_get(&store)->ssid, "office");
	zassert_str_equal(cred_store_get(&store)->psk, "office-pass");
}

ZTEST(cred_store, test_commit_failure_keeps_old_credentials)
{
	struct cred_store store;

	fake_reset(true);
	cred_store_init(&store, &fake_ops);
	zassert_ok(cred_store_load(&store));

	fake_save_result = -EIO;
	zassert_equal(cred_store_commit(&store, "office", "office-pass"), -EIO);
	zassert_str_equal(cred_store_get(&store)->ssid, "home");
	zassert_str_equal(cred_store_get(&store)->psk, "home-pass");

	/* FR-25: a failed commit preserves both the in-memory snapshot and
	 * the backend's previous pair.
	 */
	zassert_str_equal(fake_ssid, "home");
	zassert_str_equal(fake_psk, "home-pass");
}

ZTEST(cred_store, test_commit_without_backend_fails)
{
	struct cred_store store;

	cred_store_init(&store, NULL);
	zassert_equal(cred_store_load(&store), -ENOTSUP);
	zassert_equal(cred_store_commit(&store, "home", "home-pass"), -ENOTSUP);
	zassert_false(cred_store_get(&store)->present);
}

ZTEST(cred_store, test_volatile_set_does_not_persist)
{
	struct cred_store store;

	fake_reset(false);
	cred_store_init(&store, &fake_ops);

	cred_store_set_volatile(&store, "devnet", "dev-pass");
	zassert_true(cred_store_get(&store)->present);
	zassert_str_equal(cred_store_get(&store)->ssid, "devnet");
	zassert_equal(fake_save_calls, 0);
	zassert_str_equal(fake_ssid, "");
}

ZTEST(cred_store, test_commit_rejects_empty_ssid)
{
	struct cred_store store;

	fake_reset(false);
	cred_store_init(&store, &fake_ops);

	zassert_equal(cred_store_commit(&store, "", "home-pass"), -EINVAL);
	zassert_equal(fake_save_calls, 0);
}

ZTEST(cred_store, test_validate_pair_rules)
{
	char long_ssid[AT_PARSER_MAX_SSID_LEN + 2U];
	char long_psk[AT_PARSER_MAX_PSK_LEN + 2U];

	memset(long_ssid, 's', sizeof(long_ssid) - 1U);
	long_ssid[sizeof(long_ssid) - 1U] = '\0';
	memset(long_psk, 'p', sizeof(long_psk) - 1U);
	long_psk[sizeof(long_psk) - 1U] = '\0';

	zassert_equal(cred_store_validate_pair(NULL, ""), -EINVAL);
	zassert_equal(cred_store_validate_pair("home", NULL), -EINVAL);

	/* FR-19: an empty pair means no stored credentials, and a valid SSID
	 * with an empty PSK means an open network.
	 */
	zassert_ok(cred_store_validate_pair("", ""));
	zassert_ok(cred_store_validate_pair("home", ""));

	/* FR-19: PSK length is empty or 8..63 characters; 7 and 64 are
	 * rejected.
	 */
	zassert_equal(cred_store_validate_pair("home", "1234567"), -EINVAL);
	zassert_ok(cred_store_validate_pair("home", "12345678"));
	long_psk[AT_PARSER_MAX_PSK_LEN] = '\0';
	zassert_ok(cred_store_validate_pair("home", long_psk));
	long_psk[AT_PARSER_MAX_PSK_LEN] = 'p';
	long_psk[AT_PARSER_MAX_PSK_LEN + 1U] = '\0';
	zassert_equal(cred_store_validate_pair("home", long_psk), -EINVAL);

	/* FR-19: SSID length is 1..32 bytes; 32 is accepted and 33 is
	 * rejected.
	 */
	long_ssid[AT_PARSER_MAX_SSID_LEN] = '\0';
	zassert_ok(cred_store_validate_pair(long_ssid, ""));
	long_ssid[AT_PARSER_MAX_SSID_LEN] = 's';
	long_ssid[AT_PARSER_MAX_SSID_LEN + 1U] = '\0';
	zassert_equal(cred_store_validate_pair(long_ssid, ""), -EINVAL);

	/* FR-20: quote and backslash characters are rejected in both the SSID
	 * and the PSK.
	 */
	zassert_equal(cred_store_validate_pair("ho\"me", "home-pass"), -EINVAL);
	zassert_equal(cred_store_validate_pair("ho\\me", "home-pass"), -EINVAL);
	zassert_equal(cred_store_validate_pair("home", "home\"pass"), -EINVAL);
	zassert_equal(cred_store_validate_pair("home", "home\\pass"), -EINVAL);

	/* FR-19: a non-empty PSK requires a non-empty SSID. */
	zassert_equal(cred_store_validate_pair("", "home-pass"), -EINVAL);
}

ZTEST(cred_store, test_load_rejects_invalid_pairs)
{
	static const struct {
		const char *name;
		const char *ssid;
		const char *psk;
		bool raw_ssid;
		bool raw_psk;
	} cases[] = {
		{"short psk", "home", "1234567", false, false},
		{"64-char psk", "home", "", false, true},
		{"quote in psk", "home", "home\"pass", false, false},
		{"backslash in psk", "home", "home\\pass", false, false},
		{"quote in ssid", "ho\"me", "home-pass", false, false},
		{"backslash in ssid", "ho\\me", "home-pass", false, false},
		{"oversized ssid", "", "home-pass", true, false},
		{"psk without ssid", "", "home-pass", false, false},
	};
	struct cred_store store;
	size_t i;

	for (i = 0U; i < ARRAY_SIZE(cases); i++) {
		fake_reset(true);
		if (!cases[i].raw_ssid) {
			strcpy(fake_ssid, cases[i].ssid);
		}
		if (!cases[i].raw_psk) {
			strcpy(fake_psk, cases[i].psk);
		}
		fake_ssid_no_nul = cases[i].raw_ssid;
		fake_psk_no_nul = cases[i].raw_psk;

		cred_store_init(&store, &fake_ops);
		cred_store_set_volatile(&store, "old-net", "old-pass");

		zassert_equal(cred_store_load(&store), -EINVAL, "%s",
			      cases[i].name);
		zassert_false(cred_store_get(&store)->present, "%s",
			      cases[i].name);
		zassert_str_equal(cred_store_get(&store)->ssid, "",
				  "%s", cases[i].name);
		zassert_str_equal(cred_store_get(&store)->psk, "",
				  "%s", cases[i].name);
	}
}

ZTEST(cred_store, test_load_open_network)
{
	struct cred_store store;

	fake_reset(true);
	strcpy(fake_ssid, "open-net");
	fake_psk[0] = '\0';
	cred_store_init(&store, &fake_ops);

	zassert_ok(cred_store_load(&store));
	zassert_true(cred_store_get(&store)->present);
	zassert_str_equal(cred_store_get(&store)->ssid, "open-net");
	zassert_str_equal(cred_store_get(&store)->psk, "");
}

ZTEST(cred_store, test_commit_rejects_invalid_pairs_without_save)
{
	static const struct {
		const char *ssid;
		const char *psk;
	} cases[] = {
		{"office", "1234567"},
		{"office", "home\"pass"},
		{"office", "home\\pass"},
		{"of\"fice", "office-pass"},
		{"of\\fice", "office-pass"},
	};
	char psk64[AT_PARSER_MAX_PSK_LEN + 2U];
	struct cred_store store;
	size_t i;

	fake_reset(true);
	cred_store_init(&store, &fake_ops);
	zassert_ok(cred_store_load(&store));
	memset(psk64, 'p', sizeof(psk64) - 1U);
	psk64[sizeof(psk64) - 1U] = '\0';
	zassert_equal(strlen(psk64), 64U);

	for (i = 0U; i < ARRAY_SIZE(cases); i++) {
		zassert_equal(cred_store_commit(&store, cases[i].ssid,
						cases[i].psk),
			      -EINVAL);
		zassert_equal(fake_save_calls, 0);
		zassert_str_equal(cred_store_get(&store)->ssid, "home");
		zassert_str_equal(cred_store_get(&store)->psk, "home-pass");
	}

	zassert_equal(cred_store_commit(&store, "office", psk64), -EINVAL);
	zassert_equal(cred_store_commit(&store, "office", "12345678"),
		      0);
	zassert_equal(fake_save_calls, 1);
	zassert_str_equal(cred_store_get(&store)->ssid, "office");
	zassert_str_equal(cred_store_get(&store)->psk, "12345678");
}

ZTEST(cred_store, test_volatile_rejects_invalid_pairs)
{
	struct cred_store store;

	fake_reset(false);
	cred_store_init(&store, &fake_ops);

	cred_store_set_volatile(&store, "devnet", "short77");
	zassert_false(cred_store_get(&store)->present);

	cred_store_set_volatile(&store, "devnet", "dev\"pass");
	zassert_false(cred_store_get(&store)->present);

	cred_store_set_volatile(&store, "dev\\net", "dev-pass");
	zassert_false(cred_store_get(&store)->present);

	cred_store_set_volatile(&store, "devnet", "dev-pass");
	zassert_true(cred_store_get(&store)->present);
	zassert_str_equal(cred_store_get(&store)->ssid, "devnet");
	zassert_str_equal(cred_store_get(&store)->psk, "dev-pass");

	cred_store_set_volatile(&store, "open-net", "");
	zassert_true(cred_store_get(&store)->present);
	zassert_str_equal(cred_store_get(&store)->ssid, "open-net");
	zassert_str_equal(cred_store_get(&store)->psk, "");
}

ZTEST(cred_store, test_load_backend_noop_returns_empty)
{
	struct cred_store store;

	fake_reset(true);
	fake_load_noop = true;
	cred_store_init(&store, &fake_ops);
	cred_store_set_volatile(&store, "old-net", "old-pass");

	/* FR-24 regression: a backend that returns 0 without writing leaves an
	 * empty store, not garbage from uninitialized stack buffers.
	 */
	zassert_ok(cred_store_load(&store));
	zassert_false(cred_store_get(&store)->present);
	zassert_str_equal(cred_store_get(&store)->ssid, "");
	zassert_str_equal(cred_store_get(&store)->psk, "");
}

ZTEST_SUITE(cred_store, NULL, NULL, NULL, NULL, NULL);
