/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/net/conn_mgr/connectivity_wifi_mgmt.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_offload.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/ztest.h>

#include "wifi_sta.h"

static const uint8_t fake_mac[6] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x01};
static atomic_t connect_calls;
static atomic_t disconnect_calls;
static int fake_connect_status;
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
	ARG_UNUSED(dev);
	ARG_UNUSED(params);

	atomic_inc(&connect_calls);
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

static const struct wifi_mgmt_ops fake_wifi_mgmt_api = {
	.connect = fake_connect,
	.disconnect = fake_disconnect,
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

	fake_connect_status = -EACCES;
	calls_before_failures = atomic_get(&connect_calls);
	zassert_ok(wifi_sta_join("wrong", "wrong-pass"));
	expect_event(WIFI_STA_JOINING);
	expect_event(WIFI_STA_FAILED);
	expect_event(WIFI_STA_JOINING);
	expect_event(WIFI_STA_EXHAUSTED);
	zassert_equal(atomic_get(&connect_calls),
		      calls_before_failures + CONFIG_ESP_PPP_WIFI_MAX_RETRY + 1);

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

ZTEST_SUITE(wifi_sta, NULL, wifi_sta_setup, NULL, NULL, NULL);
