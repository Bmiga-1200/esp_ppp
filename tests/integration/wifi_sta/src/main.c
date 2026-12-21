/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

/*
 * Wi-Fi station integration suite (VS-IT-08).
 *
 * Compiles the real Wi-Fi station and retry modules against fake Zephyr
 * connectivity and event hooks. Protects join validation, open versus PSK
 * security selection, retry budget reset, delayed-retry cancellation, owned
 * credential copies, status/gateway mapping and connect-result error handling.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/net/conn_mgr/connectivity_wifi_mgmt.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/net_offload.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/ztest.h>

#include "at_parser.h"
#include "wifi_sta.h"

static const uint8_t fake_mac[6] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x01};
static atomic_t connect_calls;
static atomic_t disconnect_calls;
static int fake_connect_status;
static enum wifi_security_type fake_connect_security;
static char fake_connect_ssid[AT_PARSER_MAX_SSID_LEN + 1U];
static char fake_connect_psk[AT_PARSER_MAX_PSK_LEN + 1U];
static int fake_iface_status_result;
static int fake_iface_status_state;
static struct k_sem disconnected;
K_MSGQ_DEFINE(wifi_events, sizeof(enum wifi_sta_event), 8, sizeof(void *));

static int fake_net_get(net_sa_family_t family, enum net_sock_type type,
			enum net_ip_protocol ip_proto,
			struct net_context **context)
{
	ARG_UNUSED(family);
	ARG_UNUSED(type);
	ARG_UNUSED(ip_proto);
	ARG_UNUSED(context);

	return -ENOTSUP;
}

static struct net_offload fake_net_offload = {
	.get = fake_net_get,
};

static void wifi_iface_init(struct net_if *iface)
{
	net_if_set_link_addr(iface, fake_mac, sizeof(fake_mac), NET_LINK_ETHERNET);
	net_if_offload_set(iface, &fake_net_offload);
}

static enum offloaded_net_if_types fake_wifi_get_type(void)
{
	return L2_OFFLOADED_NET_IF_TYPE_WIFI;
}

static int fake_connect(const struct device *dev, struct net_if *iface,
			struct wifi_connect_req_params *params)
{
	size_t len;

	ARG_UNUSED(dev);

	atomic_inc(&connect_calls);
	fake_connect_security = params->security;
	memset(fake_connect_ssid, 0, sizeof(fake_connect_ssid));
	memset(fake_connect_psk, 0, sizeof(fake_connect_psk));
	len = params->ssid_length;
	if (params->ssid != NULL && len < sizeof(fake_connect_ssid)) {
		memcpy(fake_connect_ssid, params->ssid, len);
	}
	len = params->psk_length;
	if (params->psk != NULL && len < sizeof(fake_connect_psk)) {
		memcpy(fake_connect_psk, params->psk, len);
	}
	wifi_mgmt_raise_connect_result_event(iface, fake_connect_status);
	return 0;
}

static int fake_wifi_enable(const struct net_if *iface, bool state)
{
	ARG_UNUSED(iface);
	ARG_UNUSED(state);

	return 0;
}

static int fake_disconnect(const struct device *dev, struct net_if *iface)
{
	ARG_UNUSED(dev);

	atomic_inc(&disconnect_calls);
	wifi_mgmt_raise_disconnect_result_event(iface, 0);
	k_sem_give(&disconnected);
	return 0;
}

static int fake_iface_status(const struct device *dev, struct net_if *iface,
			     struct wifi_iface_status *status)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(iface);

	if (fake_iface_status_result < 0) {
		return fake_iface_status_result;
	}
	status->state = fake_iface_status_state;
	return 0;
}

static const struct wifi_mgmt_ops fake_wifi_mgmt_api = {
	.connect = fake_connect,
	.disconnect = fake_disconnect,
	.iface_status = fake_iface_status,
};

static DEVICE_API(wifi_offload, fake_wifi_api) = {
	.wifi_iface.iface_api.init = wifi_iface_init,
	.wifi_iface.enable = fake_wifi_enable,
	.wifi_iface.get_type = fake_wifi_get_type,
	.wifi_mgmt_api = &fake_wifi_mgmt_api,
};

static int fake_wifi_init(const struct device *dev)
{
	ARG_UNUSED(dev);
	k_sem_init(&disconnected, 0, 1);
	return 0;
}

NET_DEVICE_OFFLOAD_INIT(fake_wifi, "fake_wifi", fake_wifi_init, NULL, NULL, NULL,
			CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &fake_wifi_api,
			NET_ETH_MTU);

CONNECTIVITY_WIFI_MGMT_BIND(fake_wifi);

static void wifi_event_callback(enum wifi_sta_event event)
{
	(void)k_msgq_put(&wifi_events, &event, K_NO_WAIT);
}

static void expect_event(enum wifi_sta_event expected)
{
	enum wifi_sta_event actual;

	zassert_ok(k_msgq_get(&wifi_events, &actual, K_FOREVER));
	zassert_equal(actual, expected);
}

static void *wifi_sta_setup(void)
{
	struct net_if *iface = net_if_get_wifi_sta();

	zassert_not_null(iface);
	if (!net_if_is_up(iface)) {
		zassert_ok(net_if_up(iface));
	}
	k_msgq_purge(&wifi_events);
	wifi_sta_set_event_callback(wifi_event_callback);
	zassert_ok(wifi_sta_init());
	return NULL;
}

ZTEST(wifi_sta, test_connect_retry_exhaustion_and_disconnect_policy)
{
	int calls_before_disconnect;
	int calls_before_failures;

	fake_connect_status = 0;
	zassert_ok(wifi_sta_join("success", "valid-pass"));
	expect_event(WIFI_STA_JOINING);
	expect_event(WIFI_STA_JOINED);
	zassert_equal(atomic_get(&connect_calls), 1);
	zassert_equal(wifi_sta_last_stage(), WIFI_STA_STAGE_NONE);

	fake_connect_status = -EACCES;
	calls_before_failures = atomic_get(&connect_calls);
	zassert_ok(wifi_sta_join("wrong", "wrong-pass"));
	expect_event(WIFI_STA_JOINING);
	expect_event(WIFI_STA_FAILED);
	expect_event(WIFI_STA_JOINING);
	expect_event(WIFI_STA_EXHAUSTED);
	zassert_equal(atomic_get(&connect_calls),
		      calls_before_failures + CONFIG_ESP_PPP_WIFI_MAX_RETRY + 1);
	zassert_equal(wifi_sta_last_stage(), WIFI_STA_STAGE_ASSOC);

	fake_connect_status = 0;
	zassert_ok(wifi_sta_join("success", "valid-pass"));
	expect_event(WIFI_STA_JOINING);
	expect_event(WIFI_STA_JOINED);

	fake_connect_status = -EACCES;
	zassert_ok(wifi_sta_join("wrong", "wrong-pass"));
	expect_event(WIFI_STA_JOINING);
	expect_event(WIFI_STA_FAILED);
	calls_before_disconnect = atomic_get(&connect_calls);
	zassert_ok(wifi_sta_disconnect_iface());
	zassert_ok(k_sem_take(&disconnected, K_FOREVER));
	zassert_equal(atomic_get(&disconnect_calls), 1);
	zassert_equal(atomic_get(&connect_calls), calls_before_disconnect);
}

ZTEST(wifi_sta, test_new_join_after_exhaustion_gets_fresh_retry_budget)
{
	int calls_before_second;

	fake_connect_status = -EACCES;
	zassert_ok(wifi_sta_join("first-wrong", "wrong-pass"));
	expect_event(WIFI_STA_JOINING);
	expect_event(WIFI_STA_FAILED);
	expect_event(WIFI_STA_JOINING);
	expect_event(WIFI_STA_EXHAUSTED);

	calls_before_second = atomic_get(&connect_calls);
	zassert_ok(wifi_sta_join("second-wrong", "wrong-pass"));
	expect_event(WIFI_STA_JOINING);
	expect_event(WIFI_STA_FAILED);
	expect_event(WIFI_STA_JOINING);
	expect_event(WIFI_STA_EXHAUSTED);
	zassert_equal(atomic_get(&connect_calls),
		      calls_before_second + CONFIG_ESP_PPP_WIFI_MAX_RETRY + 1);
}

ZTEST(wifi_sta, test_pending_retry_canceled_by_new_join)
{
	int calls_before;

	fake_connect_status = -EACCES;
	zassert_ok(wifi_sta_join("old-wrong", "wrong-pass"));
	expect_event(WIFI_STA_JOINING);
	expect_event(WIFI_STA_FAILED);

	fake_connect_status = 0;
	calls_before = atomic_get(&connect_calls);
	zassert_ok(wifi_sta_join("new-good", "valid-pass"));
	expect_event(WIFI_STA_JOINING);
	expect_event(WIFI_STA_JOINED);
	zassert_equal(atomic_get(&connect_calls), calls_before + 1);

	k_sleep(K_MSEC(1300));
	zassert_equal(k_msgq_num_used_get(&wifi_events), 0U);
	zassert_equal(atomic_get(&connect_calls), calls_before + 1);
}

ZTEST(wifi_sta, test_join_security_matches_psk)
{
	fake_connect_status = 0;
	zassert_ok(wifi_sta_join("open-net", ""));
	expect_event(WIFI_STA_JOINING);
	expect_event(WIFI_STA_JOINED);
	zassert_equal(fake_connect_security, WIFI_SECURITY_TYPE_NONE);

	zassert_ok(wifi_sta_join("secure-net", "valid-pass"));
	expect_event(WIFI_STA_JOINING);
	expect_event(WIFI_STA_JOINED);
	zassert_equal(fake_connect_security, WIFI_SECURITY_TYPE_PSK);
}

ZTEST(wifi_sta, test_join_validation_errors)
{
	char long_ssid[AT_PARSER_MAX_SSID_LEN + 2U];
	char long_psk[AT_PARSER_MAX_PSK_LEN + 2U];
	int calls = atomic_get(&connect_calls);

	memset(long_ssid, 's', sizeof(long_ssid) - 1U);
	long_ssid[sizeof(long_ssid) - 1U] = '\0';
	memset(long_psk, 'p', sizeof(long_psk) - 1U);
	long_psk[sizeof(long_psk) - 1U] = '\0';
	zassert_equal(strlen(long_ssid), AT_PARSER_MAX_SSID_LEN + 1U);
	zassert_equal(strlen(long_psk), AT_PARSER_MAX_PSK_LEN + 1U);

	zassert_equal(wifi_sta_join(NULL, "valid-pass"), -EINVAL);
	zassert_equal(wifi_sta_join("success", NULL), -EINVAL);
	zassert_equal(wifi_sta_join("", "valid-pass"), -EINVAL);
	zassert_equal(wifi_sta_join(long_ssid, "valid-pass"), -EINVAL);
	zassert_equal(wifi_sta_join("success", long_psk), -EINVAL);
	zassert_equal(atomic_get(&connect_calls), calls);
	zassert_true(k_msgq_num_used_get(&wifi_events) == 0U);
}

ZTEST(wifi_sta, test_query_gateway_and_errors)
{
	struct net_if *iface = net_if_get_wifi_sta();
	struct net_in_addr addr;
	struct net_in_addr gw;
	bool associated = true;
	bool ip_up = true;
	char buf[NET_IPV4_ADDR_LEN];

	zassert_not_null(iface);
	zassert_equal(wifi_sta_query(NULL, &ip_up), -EINVAL);
	zassert_equal(wifi_sta_query(&associated, NULL), -EINVAL);

	fake_iface_status_result = 0;
	fake_iface_status_state = WIFI_STATE_ASSOCIATED;
	zassert_ok(wifi_sta_query(&associated, &ip_up));
	zassert_true(associated);
	zassert_false(ip_up);

	zassert_ok(net_addr_pton(NET_AF_INET, "192.0.2.10", &addr));
	zassert_not_null(net_if_ipv4_addr_add(iface, &addr,
					      NET_ADDR_PREFERRED, 0));
	zassert_ok(wifi_sta_query(&associated, &ip_up));
	zassert_true(associated);
	zassert_true(ip_up);

	fake_iface_status_state = WIFI_STATE_DISCONNECTED;
	zassert_ok(wifi_sta_query(&associated, &ip_up));
	zassert_false(associated);

	fake_iface_status_result = -EIO;
	zassert_equal(wifi_sta_query(&associated, &ip_up), -EIO);

	zassert_equal(wifi_sta_gateway(NULL, sizeof(buf)), -EINVAL);
	zassert_equal(wifi_sta_gateway(buf, 4U), -EINVAL);
	zassert_ok(wifi_sta_gateway(buf, sizeof(buf)));
	zassert_str_equal(buf, "0.0.0.0");

	zassert_ok(net_addr_pton(NET_AF_INET, "192.0.2.1", &gw));
	net_if_ipv4_set_gw(iface, &gw);
	zassert_ok(wifi_sta_gateway(buf, sizeof(buf)));
	zassert_str_equal(buf, "192.0.2.1");
}

ZTEST(wifi_sta, test_status_stage_timeout_mapping)
{
	fake_connect_status = 0;
	zassert_ok(wifi_sta_join("success", "valid-pass"));
	expect_event(WIFI_STA_JOINING);
	expect_event(WIFI_STA_JOINED);
	zassert_equal(wifi_sta_last_stage(), WIFI_STA_STAGE_NONE);

	fake_connect_status = WIFI_STATUS_CONN_TIMEOUT;
	zassert_ok(wifi_sta_join("timeout", "valid-pass"));
	expect_event(WIFI_STA_JOINING);
	expect_event(WIFI_STA_FAILED);
	expect_event(WIFI_STA_JOINING);
	expect_event(WIFI_STA_EXHAUSTED);
	zassert_equal(wifi_sta_last_stage(), WIFI_STA_STAGE_TIMEOUT);
}

ZTEST(wifi_sta, test_retry_uses_owned_credential_copy)
{
	char ssid[AT_PARSER_MAX_SSID_LEN + 1U] = "owned-net";
	char psk[AT_PARSER_MAX_PSK_LEN + 1U] = "owned-pass";
	int calls_before;

	fake_connect_status = -EACCES;
	calls_before = atomic_get(&connect_calls);
	zassert_ok(wifi_sta_join(ssid, psk));
	expect_event(WIFI_STA_JOINING);
	expect_event(WIFI_STA_FAILED);
	zassert_equal(atomic_get(&connect_calls), calls_before + 1);
	zassert_str_equal(fake_connect_ssid, "owned-net");
	zassert_str_equal(fake_connect_psk, "owned-pass");

	/* Overwrite the caller buffers after the first attempt. The pending
	 * retry must still use the owned copy, not these stack buffers.
	 */
	memset(ssid, 'X', strlen(ssid));
	memset(psk, 'Y', strlen(psk));

	fake_connect_status = 0;
	expect_event(WIFI_STA_JOINING);
	expect_event(WIFI_STA_JOINED);
	zassert_equal(atomic_get(&connect_calls), calls_before + 2);
	zassert_str_equal(fake_connect_ssid, "owned-net");
	zassert_str_equal(fake_connect_psk, "owned-pass");
}

ZTEST(wifi_sta, test_connect_result_null_info_ignored)
{
	struct net_if *iface = net_if_get_wifi_sta();
	int calls = atomic_get(&connect_calls);

	zassert_not_null(iface);
	k_msgq_purge(&wifi_events);
	net_mgmt_event_notify_with_info(NET_EVENT_WIFI_CONNECT_RESULT, iface,
					NULL, 0);
	k_sleep(K_MSEC(30));
	zassert_equal(atomic_get(&connect_calls), calls);
	zassert_equal(k_msgq_num_used_get(&wifi_events), 0U,
		      "NULL connect status must not emit an event");
	zassert_equal(wifi_sta_last_stage(), WIFI_STA_STAGE_NONE);
}

ZTEST(wifi_sta, test_repeated_init_is_idempotent)
{
	fake_connect_status = 0;
	k_msgq_purge(&wifi_events);

	zassert_ok(wifi_sta_init());
	zassert_ok(wifi_sta_init());
	zassert_ok(wifi_sta_join("idem-net", "valid-pass"));
	expect_event(WIFI_STA_JOINING);
	expect_event(WIFI_STA_JOINED);
	zassert_equal(k_msgq_num_used_get(&wifi_events), 0U,
		      "callback must be registered once");
}

ZTEST(wifi_sta, test_disconnect_before_init_returns_enodev)
{
	wifi_sta_test_reset();

	zassert_equal(wifi_sta_disconnect_iface(), -ENODEV);
	zassert_equal(wifi_sta_join("net", "valid-pass"), -EINVAL);

	wifi_sta_set_event_callback(wifi_event_callback);
	zassert_ok(wifi_sta_init());
	zassert_ok(wifi_sta_disconnect_iface());
	zassert_ok(k_sem_take(&disconnected, K_FOREVER));
}

ZTEST_SUITE(wifi_sta, NULL, wifi_sta_setup, NULL, NULL, NULL);
