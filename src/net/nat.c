/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

/**
 * @file nat.c
 * @brief IPv4 NAT rule installation, teardown, and PPP-loopback drop filter.
 */

#include <string.h>

#include <zephyr/kernel.h>

#include "nat.h"

#if IS_ENABLED(CONFIG_NET_IPV4_NAT)

#include <zephyr/logging/log.h>
#include <zephyr/net/ipv4_nat.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/net_pkt_filter.h>
#include <zephyr/net/ppp.h>

/* Raise this module's log level only when the NAT debug diagnostic choice is
 * enabled. CONFIG_LOG_DEFAULT_LEVEL stays at its release value so kernel and
 * architecture modules do not flood the device log.
 */
#if defined(CONFIG_NET_IPV4_LOG_LEVEL_DBG)
#define NAT_LOG_LEVEL LOG_LEVEL_DBG
#else
#define NAT_LOG_LEVEL CONFIG_LOG_DEFAULT_LEVEL
#endif

LOG_MODULE_REGISTER(esp_ppp_nat, NAT_LOG_LEVEL);

/* NAT source matching uses the PPP server's /24 subnet. Derive the subnet
 * from the configured server address rather than a second address constant.
 */
#define NAT_SRC_PREFIX_LEN 24U
#define NAT_RULE_PRIORITY 5U

/** @brief Installed NAT rule set and interface binding. */
struct nat_state
{
	bool wanted;				  /**< True after start() until stop(). */
	bool active;				  /**< True while rules and route are installed. */
	int ppp_iface_idx;			  /**< PPP interface index for rule matching. */
	int wifi_iface_idx;			  /**< Wi-Fi interface index for rule egress. */
	int rule_idx[NAT_RULE_COUNT]; /**< Installed rule indices, or -1. */
	struct net_if *ppp_iface;	  /**< Interface the current rules target. */
	struct net_if *wifi_iface;	  /**< Interface the current rules forward to. */
	struct net_in_addr ppp_net;	  /**< PPP /24 used by the loopback drop hook. */
};

static struct nat_state nat;
static K_MUTEX_DEFINE(nat_lock);
static struct net_mgmt_event_callback nat_cb;
static struct net_mgmt_event_callback nat_if_cb;

/** @brief Protocols forwarded for each NAT rule. */
static const enum net_ip_protocol nat_protos[NAT_RULE_COUNT] = {
	[NAT_RULE_TCP] = NET_IPPROTO_TCP,	/**< TCP. */
	[NAT_RULE_UDP] = NET_IPPROTO_UDP,	/**< UDP. */
	[NAT_RULE_ICMP] = NET_IPPROTO_ICMP, /**< ICMP. */
};

/**
 * @brief Parse a dotted-quad IPv4 address.
 *
 * @param text Address text.
 * @param addr Destination address.
 * @return 0 on success, or -EINVAL when parsing fails.
 */
static int parse_addr(const char *text, struct net_in_addr *addr)
{
	int ret = net_addr_pton(NET_AF_INET, text, addr);

	return ret < 0 ? -EINVAL : 0;
}

/**
 * @brief Remove every installed rule and clear the interface binding.
 *
 * Caller must hold @ref nat_lock.
 */
static void rules_remove_locked(void)
{
	size_t step;

	/* Rules are independent; reverse teardown keeps the order symmetrical
	 * and matches the pure plan helpers covered by host tests.
	 */
	for (step = 0U; step < nat_rule_count(); step++)
	{
		size_t index = nat_teardown_index(step);

		if (nat.rule_idx[index] >= 0)
		{
			net_ipv4_table_rule_del(nat.rule_idx[index]);
			nat.rule_idx[index] = -1;
		}
	}

	nat.active = false;
	nat.ppp_iface = NULL;
	nat.wifi_iface = NULL;
	nat.ppp_iface_idx = -1;
	nat.wifi_iface_idx = -1;
}

/**
 * @brief Install the peer route and protocol rules for one interface pair.
 *
 * Caller must hold @ref nat_lock. Replaces existing rules when the pair
 * differs, and leaves no rules installed on failure.
 *
 * @param ppp_iface PPP interface to match on input.
 * @param wifi_iface Wi-Fi interface for forwarding.
 * @return 0 on success, or a negative error code.
 */
static int nat_install_locked(struct net_if *ppp_iface,
							  struct net_if *wifi_iface)
{
	struct net_in_addr peer;
	struct net_in_addr server;
	struct net_in_addr source;
	struct net_in_addr mask = {{{255, 255, 255, 0}}};
	size_t i;
	int ret;

	if (ppp_iface == NULL || wifi_iface == NULL)
	{
		LOG_WRN("NAT needs both PPP and Wi-Fi interfaces");
		return -ENODEV;
	}

	if (nat.active)
	{
		if (nat.ppp_iface == ppp_iface && nat.wifi_iface == wifi_iface)
		{
			return 0;
		}

		rules_remove_locked();
	}

	ret = parse_addr(CONFIG_ESP_PPP_PEER_ADDR, &peer);
	if (ret < 0)
	{
		LOG_ERR("invalid PPP peer address");
		rules_remove_locked();
		return ret;
	}

	/* The pinned tree has no public route lookup or delete. The add is
	 * idempotent: an existing route with the same nexthop is refreshed.
	 * The route persists across PHASE_DEAD; the same peer address is
	 * reused on the next dial.
	 */
	ret = net_if_ipv4_route_add(ppp_iface, &peer, nat_peer_prefix_len(),
								NULL, UINT32_MAX);
	if (ret < 0)
	{
		LOG_ERR("failed to add PPP peer route: %d", ret);
		rules_remove_locked();
		return ret;
	}

	ret = parse_addr(CONFIG_ESP_PPP_SERVER_ADDR, &server);
	if (ret < 0)
	{
		LOG_ERR("invalid PPP server address");
		rules_remove_locked();
		return ret;
	}

	source = server;
	memset(source.s4_addr + (NAT_SRC_PREFIX_LEN / 8U), 0,
		   NET_IPV4_ADDR_SIZE - (NAT_SRC_PREFIX_LEN / 8U));
	nat.ppp_net = source;

	nat.ppp_iface_idx = net_if_get_by_iface(ppp_iface);
	nat.wifi_iface_idx = net_if_get_by_iface(wifi_iface);
	if (nat.ppp_iface_idx < 0 || nat.wifi_iface_idx < 0)
	{
		LOG_ERR("failed to resolve interface indices");
		rules_remove_locked();
		return -ENODEV;
	}

	for (i = 0U; i < nat_rule_count(); i++)
	{
		struct net_iptable_rule_params rule = {0};

		rule.input_iface_idx = nat.ppp_iface_idx;
		rule.output_iface_idx = nat.wifi_iface_idx;
		memcpy(rule.src, source.s4_addr, NET_IPV4_ADDR_SIZE);
		memcpy(rule.src_mask, mask.s4_addr, NET_IPV4_ADDR_SIZE);
		rule.proto = nat_protos[i];
		rule.priority = NAT_RULE_PRIORITY;

		ret = net_ipv4_table_rule_add(&rule);
		if (ret < 0)
		{
			LOG_ERR("failed to add NAT rule for proto %d: %d",
					rule.proto, ret);
			rules_remove_locked();
			return ret;
		}

		nat.rule_idx[i] = ret;
	}

	nat.ppp_iface = ppp_iface;
	nat.wifi_iface = wifi_iface;
	nat.active = true;

	LOG_INF("NAT enabled: PPP -> Wi-Fi, %zu rules", nat_rule_count());

	return 0;
}

/**
 * @brief Apply PPP and interface management events to the NAT state.
 *
 * @param cb Management event callback.
 * @param event Event that occurred.
 * @param iface Interface associated with the event, or NULL.
 */
static void nat_event_handler(struct net_mgmt_event_callback *cb,
							  uint64_t event, struct net_if *iface)
{
	int ret;

	ARG_UNUSED(cb);

	switch (event)
	{
	case NET_EVENT_PPP_PHASE_RUNNING:
		k_mutex_lock(&nat_lock, K_FOREVER);
		nat.wanted = true;
		ret = nat_install_locked(iface != NULL ? iface : net_if_get_first_by_type(&NET_L2_GET_NAME(PPP)),
								 net_if_get_wifi_sta());
		k_mutex_unlock(&nat_lock);
		if (ret < 0)
		{
			LOG_ERR("NAT install on PHASE_RUNNING failed: %d",
					ret);
		}
		break;
	case NET_EVENT_PPP_PHASE_DEAD:
		(void)nat_stop();
		break;
	case NET_EVENT_IF_UP:
		if (!net_if_is_wifi(iface))
		{
			break;
		}

		k_mutex_lock(&nat_lock, K_FOREVER);
		if (nat.wanted)
		{
			/* Re-add after the Wi-Fi interface was recreated. */
			ret = nat_install_locked(net_if_get_first_by_type(
										 &NET_L2_GET_NAME(PPP)),
									 net_if_get_wifi_sta());
		}
		else
		{
			ret = 0;
		}
		k_mutex_unlock(&nat_lock);
		if (ret < 0)
		{
			LOG_ERR("NAT re-install on Wi-Fi up failed: %d",
					ret);
		}
		break;
	case NET_EVENT_IF_DOWN:
		if (!net_if_is_wifi(iface))
		{
			break;
		}

		k_mutex_lock(&nat_lock, K_FOREVER);
		rules_remove_locked();
		k_mutex_unlock(&nat_lock);
		break;
	default:
		break;
	}
}

/* IPv4 send filter: drop a forwarded packet that egresses the PPP interface
 * and was not translated by NAT. The PPP peer must never receive a frame it
 * sent, or a frame forwarded from it, through the same link.
 *
 * NAT translates an origin-direction packet onto the Wi-Fi interface, so a
 * translated forward cannot egress PPP. A translated reply keeps the external
 * source address and rewrites only the destination, so it is kept. The
 * remaining case is an untranslated forward whose source is still in the PPP
 * /24.
 */
#if defined(CONFIG_NET_IPV4_LOG_LEVEL_DBG)
/* Diagnostic only: the device trace needs the post-NAT tuple, which no
 * upstream symbol prints. The NAT hook runs on receive, so a forwarded packet
 * already carries the translated source address and port when it reaches this
 * send filter. A release build leaves this block compiled out.
 */
/**
 * @brief Log the post-NAT tuple of a forwarded packet.
 *
 * @param pkt IPv4 packet to inspect.
 */
static void nat_log_forwarded_flow(struct net_pkt *pkt)
{
	NET_PKT_DATA_ACCESS_CONTIGUOUS_DEFINE(ipv4_access, struct net_ipv4_hdr);
	NET_PKT_DATA_ACCESS_CONTIGUOUS_DEFINE(tcp_access, struct net_tcp_hdr);
	NET_PKT_DATA_ACCESS_CONTIGUOUS_DEFINE(udp_access, struct net_udp_hdr);
	struct net_pkt_cursor backup;
	struct net_ipv4_hdr *hdr;
	uint16_t src_port;
	uint16_t dst_port;
	char src[NET_IPV4_ADDR_LEN];
	char dst[NET_IPV4_ADDR_LEN];
	size_t ip_len;

	if (net_pkt_family(pkt) != NET_PF_INET)
	{
		return;
	}

	net_pkt_cursor_backup(pkt, &backup);
	net_pkt_cursor_init(pkt);
	hdr = (struct net_ipv4_hdr *)net_pkt_get_data(pkt, &ipv4_access);
	if (hdr == NULL)
	{
		goto out;
	}

	ip_len = (size_t)(hdr->vhl & 0x0FU) * 4U;
	if (ip_len < NET_IPV4H_LEN || net_pkt_skip(pkt, ip_len) < 0)
	{
		goto out;
	}

	if (hdr->proto == NET_IPPROTO_TCP)
	{
		struct net_tcp_hdr *tcp =
			(struct net_tcp_hdr *)net_pkt_get_data(pkt, &tcp_access);

		if (tcp == NULL)
		{
			goto out;
		}

		src_port = net_ntohs(tcp->src_port);
		dst_port = net_ntohs(tcp->dst_port);
	}
	else if (hdr->proto == NET_IPPROTO_UDP)
	{
		struct net_udp_hdr *udp =
			(struct net_udp_hdr *)net_pkt_get_data(pkt, &udp_access);

		if (udp == NULL)
		{
			goto out;
		}

		src_port = net_ntohs(udp->src_port);
		dst_port = net_ntohs(udp->dst_port);
	}
	else
	{
		/* Only TCP and UDP carry the ports the trace needs. */
		goto out;
	}

	(void)net_addr_ntop(NET_AF_INET, hdr->src, src, sizeof(src));
	(void)net_addr_ntop(NET_AF_INET, hdr->dst, dst, sizeof(dst));
	LOG_DBG("send-filter %s:%u -> %s:%u", src, src_port, dst, dst_port);

out:
	net_pkt_cursor_restore(pkt, &backup);
}
#endif /* CONFIG_NET_IPV4_LOG_LEVEL_DBG */

/**
 * @brief Test whether a packet is an untranslated PPP egress loop.
 *
 * Armed only while NAT is active, so forwarding-only cases keep exercising
 * route mechanics without NAT.
 *
 * @param test NPF test descriptor (unused).
 * @param pkt Packet to classify.
 * @return True when the packet is a forwarded, untranslated IPv4 packet
 * egressing PPP with a source inside the PPP /24.
 */
static bool nat_untranslated_ppp_egress(struct npf_test *test,
										struct net_pkt *pkt)
{
	NET_PKT_DATA_ACCESS_CONTIGUOUS_DEFINE(ipv4_access, struct net_ipv4_hdr);
	struct net_pkt_cursor backup;
	struct net_ipv4_hdr *hdr;
	bool drop = false;

	ARG_UNUSED(test);

	/* Armed only while NAT is installed. The forwarding-only cases keep
	 * exercising the route mechanics without NAT.
	 */
	if (net_pkt_family(pkt) != NET_PF_INET ||
		!nat.active ||
		!net_pkt_forwarding(pkt))
	{
		return false;
	}

#if defined(CONFIG_NET_IPV4_LOG_LEVEL_DBG)
	/* Only a forwarded packet can carry a translation: the NAT hook runs on
	 * receive, so the source below is the post-SNAT tuple. Device-generated
	 * traffic is not forwarded and stays out of the trace. A translated
	 * forward egresses Wi-Fi, so logging runs before the PPP-only check and
	 * leaves the drop decision unchanged.
	 */
	nat_log_forwarded_flow(pkt);
#endif

	if (net_pkt_iface(pkt) != nat.ppp_iface)
	{
		return false;
	}

	net_pkt_cursor_backup(pkt, &backup);
	net_pkt_cursor_init(pkt);
	hdr = (struct net_ipv4_hdr *)net_pkt_get_data(pkt, &ipv4_access);
	if (hdr != NULL &&
		!net_ipv4_is_my_addr_raw(hdr->dst) &&
		memcmp(hdr->src, nat.ppp_net.s4_addr,
			   NAT_SRC_PREFIX_LEN / 8U) == 0)
	{
		drop = true;
	}
	net_pkt_cursor_restore(pkt, &backup);

	if (drop)
	{
		LOG_DBG("drop untranslated forward back out PPP");
	}

	return drop;
}

/** @brief NPF test descriptor for the untranslated PPP drop rule. */
struct nat_ppp_filter_test
{
	struct npf_test test; /**< NPF test function descriptor. */
};

/** @brief Test instance used by the untranslated PPP drop rule. */
static struct nat_ppp_filter_test nat_untranslated_ppp = {
	.test.fn = nat_untranslated_ppp_egress,
};

static NPF_RULE(nat_untranslated_ppp_drop, NET_DROP, nat_untranslated_ppp);

/**
 * @brief Accept-all rule following the drop rule in the send list.
 *
 * The send rule list has no implicit terminator; without this rule every
 * packet not matched by the drop rule reaches the evaluator's default
 * NET_DROP.
 */
static struct npf_rule nat_send_accept = {
	.result = NET_OK,
};

static bool nat_initialized;

/* Initialize the NAT module and register event callbacks once; callbacks
 * register only when CONFIG_NET_IPV4_NAT is enabled.
 */
int nat_init(void)
{
	size_t i;

	if (nat_initialized)
	{
		return 0;
	}

	for (i = 0U; i < nat_rule_count(); i++)
	{
		nat.rule_idx[i] = -1;
	}

	npf_insert_send_rule(&nat_untranslated_ppp_drop);
	npf_append_send_rule(&nat_send_accept);

	/* Zephyr dispatches callbacks only when the event's layer code equals
	 * the callback mask's layer code, so PPP and interface events need
	 * separate callbacks.
	 */
	net_mgmt_init_event_callback(&nat_cb, nat_event_handler,
								 NET_EVENT_PPP_PHASE_RUNNING |
									 NET_EVENT_PPP_PHASE_DEAD);
	net_mgmt_add_event_callback(&nat_cb);

	net_mgmt_init_event_callback(&nat_if_cb, nat_event_handler,
								 NET_EVENT_IF_UP |
									 NET_EVENT_IF_DOWN);
	net_mgmt_add_event_callback(&nat_if_cb);

	nat_initialized = true;

	return 0;
}

/* Start NAT for a PPP/Wi-Fi interface pair; returns -ENODEV before
 * nat_init().
 */
int nat_start(struct net_if *ppp_iface, struct net_if *wifi_iface)
{
	int ret;

	if (!nat_initialized)
	{
		return -ENODEV;
	}

	k_mutex_lock(&nat_lock, K_FOREVER);
	nat.wanted = true;
	ret = nat_install_locked(ppp_iface, wifi_iface);
	k_mutex_unlock(&nat_lock);

	return ret;
}

/* Stop NAT and remove all installed rules. */
int nat_stop(void)
{
	if (!nat_initialized)
	{
		return 0;
	}

	k_mutex_lock(&nat_lock, K_FOREVER);
	nat.wanted = false;
	rules_remove_locked();
	k_mutex_unlock(&nat_lock);

	return 0;
}

/* Check whether NAT rules are installed. */
bool nat_is_active(void)
{
	bool active;

	if (!nat_initialized)
	{
		return false;
	}

	k_mutex_lock(&nat_lock, K_FOREVER);
	active = nat.active;
	k_mutex_unlock(&nat_lock);

	return active;
}

#ifdef CONFIG_ZTEST
/* Override the NAT initialized flag for testing. */
void nat_test_set_initialized(bool initialized)
{
	k_mutex_lock(&nat_lock, K_FOREVER);
	nat_initialized = initialized;
	k_mutex_unlock(&nat_lock);
}
#endif

#else /* CONFIG_NET_IPV4_NAT */

/* Report NAT unsupported when CONFIG_NET_IPV4_NAT is disabled. */
int nat_init(void)
{
	return -ENOTSUP;
}

/* Report NAT unsupported when CONFIG_NET_IPV4_NAT is disabled. */
int nat_start(struct net_if *ppp_iface, struct net_if *wifi_iface)
{
	ARG_UNUSED(ppp_iface);
	ARG_UNUSED(wifi_iface);

	return -ENOTSUP;
}

/* No-op stop when CONFIG_NET_IPV4_NAT is disabled. */
int nat_stop(void)
{
	return 0;
}

/* Report NAT inactive when CONFIG_NET_IPV4_NAT is disabled. */
bool nat_is_active(void)
{
	return false;
}

#ifdef CONFIG_ZTEST
/* No-op initialization override when NAT is disabled. */
void nat_test_set_initialized(bool initialized)
{
	ARG_UNUSED(initialized);
}
#endif

#endif /* CONFIG_NET_IPV4_NAT */
