/*
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * PPP/NAT flow unit suite (VS-UT-09): PPP frame ingress/egress through the
 * real PPP L2 and built-in PPP driver test hooks, with the shipped NAT rules
 * and a DUMMY WAN interface.
 *
 * The peer side is fed as RFC 1662 HDLC frames (address/control 0xff 0x03,
 * protocol 0x0021, payload, FCS) into ppp_driver_feed_data(). Forwarded
 * traffic is captured from the DUMMY WAN driver; replies injected on the WAN
 * are translated back onto the PPP interface and captured by the PPP driver
 * send callback. No UART, PTY, TAP, root, or external network is used.
 */

#include <string.h>

#define NET_LOG_LEVEL CONFIG_NET_PPP_LOG_LEVEL
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(net_test, NET_LOG_LEVEL);

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/net_buf.h>
#include <zephyr/net/dummy.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/ppp.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include "net_private.h"
#include "ppp_internal.h"

#include "nat.h"
#include "ppp_server.h"
#include "wifi_sta.h"

/* Found in the PPP L2 and driver only when CONFIG_NET_TEST is set. */
typedef enum net_verdict (*ppp_l2_callback_t)(struct net_if *iface,
					      struct net_pkt *pkt);
void ppp_l2_register_pkt_cb(ppp_l2_callback_t cb);
void ppp_driver_feed_data(uint8_t *data, int data_len);
void ppp_driver_register_send_cb(void (*cb)(struct net_pkt *pkt));

#define PPP_ADDR "192.168.11.1"
#define PEER_ADDR "192.168.11.2"
#define WAN_ADDR "10.13.37.2"
#define WAN_GW "10.13.37.1"
#define REMOTE_ADDR "1.1.1.1"

#define SERVER_PORT 443U
#define REMOTE_DNS_PORT 53U
#define TEST_TTL 64U
#define TEST_LEASE_S 300U
#define FRAME_MAX 128U

#define TCP_FLAG_SYN 0x02U
#define TCP_FLAG_ACK 0x10U
#define TCP_FLAG_PSH 0x08U

static uint8_t dev_data_wan;
static struct net_if *ppp_iface;
static struct net_if *wan_iface;
static struct ppp_context *ppp_ctx;

/* Captures one forwarded IPv4/TCP or UDP frame from the DUMMY WAN. */
K_SEM_DEFINE(wan_sem, 0, UINT_MAX);
static uint8_t wan_frame[FRAME_MAX];
static size_t wan_frame_len;
static int wan_frames;

/* Captures one IPv4 packet the PPP L2 hands to the PPP driver. */
K_SEM_DEFINE(ppp_sem, 0, UINT_MAX);
static uint8_t ppp_frame[FRAME_MAX];
static size_t ppp_frame_len;
static int ppp_frames;

static uint16_t ipv4_header_checksum(const struct net_ipv4_hdr *hdr)
{
	const uint8_t *data = (const uint8_t *)hdr;
	uint32_t sum = 0U;

	for (size_t i = 0U; i < sizeof(*hdr); i += 2U) {
		sum += ((uint16_t)data[i] << 8) | data[i + 1U];
	}

	while ((sum >> 16U) != 0U) {
		sum = (sum & 0xFFFFU) + (sum >> 16U);
	}

	return net_htons((uint16_t)(~sum & 0xFFFFU));
}

static uint32_t ones_sum(uint32_t sum, const void *data, size_t len)
{
	const uint8_t *bytes = data;
	size_t i;

	for (i = 0U; i + 1U < len; i += 2U) {
		sum += ((uint32_t)bytes[i] << 8) | bytes[i + 1U];
	}

	if ((len & 1U) != 0U) {
		sum += (uint32_t)bytes[len - 1U] << 8;
	}

	while ((sum >> 16U) != 0U) {
		sum = (sum & 0xFFFFU) + (sum >> 16U);
	}

	return sum & 0xFFFFU;
}

static uint16_t ones_complement(uint32_t sum)
{
	return net_htons((uint16_t)(~sum & 0xFFFFU));
}

static bool ipv4_checksum_is_valid(const uint8_t *frame, size_t len)
{
	return len >= NET_IPV4H_LEN &&
	       ones_sum(0U, frame, NET_IPV4H_LEN) == 0xFFFFU;
}

static bool l4_checksum_is_valid(const uint8_t *frame, size_t len,
				 uint8_t proto)
{
	const struct net_ipv4_hdr *ip = (const struct net_ipv4_hdr *)frame;
	size_t hdr_len;
	size_t total;
	size_t seg_len;
	uint32_t sum;

	if (len < NET_IPV4H_LEN || ip->vhl != 0x45U || ip->proto != proto) {
		return false;
	}

	hdr_len = (ip->vhl & 0x0FU) * 4U;
	total = net_ntohs(ip->len);
	if (total < hdr_len + NET_UDPH_LEN || total > len) {
		return false;
	}
	if (proto == NET_IPPROTO_TCP && total < hdr_len + NET_TCPH_LEN) {
		return false;
	}

	seg_len = total - hdr_len;
	sum = ones_sum(0U, ip->src, 2U * NET_IPV4_ADDR_SIZE);
	sum += proto + (uint32_t)seg_len;
	sum = ones_sum(sum, frame + hdr_len, seg_len);

	return sum == 0xFFFFU;
}

static void set_l4_checksum(uint8_t *frame, uint8_t proto)
{
	struct net_ipv4_hdr *ip = (struct net_ipv4_hdr *)frame;
	size_t seg_len = net_ntohs(ip->len) - NET_IPV4H_LEN;
	uint32_t sum;

	sum = ones_sum(0U, ip->src, 2U * NET_IPV4_ADDR_SIZE);
	sum += proto + (uint32_t)seg_len;
	sum = ones_sum(sum, frame + NET_IPV4H_LEN, seg_len);

	if (proto == NET_IPPROTO_TCP) {
		struct net_tcp_hdr *tcp =
			(struct net_tcp_hdr *)(frame + NET_IPV4H_LEN);

		tcp->chksum = ones_complement(sum);
	} else {
		struct net_udp_hdr *udp =
			(struct net_udp_hdr *)(frame + NET_IPV4H_LEN);

		/* A zero UDP checksum is legal in IPv4, but a real checksum
		 * exercises the NAT checksum update on UDP churn too.
		 */
		udp->chksum = ones_complement(sum);
		if (udp->chksum == 0U) {
			udp->chksum = 0xFFFFU;
		}
	}
}

static size_t build_tcp_frame(uint8_t *frame, size_t cap,
			      const struct net_in_addr *src,
			      const struct net_in_addr *dst, uint16_t src_port,
			      uint16_t dst_port, uint8_t flags)
{
	struct net_ipv4_hdr *ip = (struct net_ipv4_hdr *)frame;
	struct net_tcp_hdr *tcp =
		(struct net_tcp_hdr *)(frame + NET_IPV4H_LEN);

	zassert_true(NET_IPV4TCPH_LEN <= cap, "TCP frame buffer too small");
	memset(frame, 0, NET_IPV4TCPH_LEN);

	ip->vhl = 0x45;
	ip->ttl = TEST_TTL;
	ip->proto = NET_IPPROTO_TCP;
	ip->len = net_htons(NET_IPV4TCPH_LEN);
	net_ipv4_addr_copy_raw(ip->src, src->s4_addr);
	net_ipv4_addr_copy_raw(ip->dst, dst->s4_addr);

	tcp->src_port = net_htons(src_port);
	tcp->dst_port = net_htons(dst_port);
	tcp->seq[3] = 0x01;
	tcp->offset = 0x50;
	tcp->flags = flags;
	tcp->wnd[0] = 0xFA;
	tcp->wnd[1] = 0xF0;

	set_l4_checksum(frame, NET_IPPROTO_TCP);
	ip->chksum = ipv4_header_checksum(ip);

	return NET_IPV4TCPH_LEN;
}

static size_t build_udp_frame(uint8_t *frame, size_t cap,
			      const struct net_in_addr *src,
			      const struct net_in_addr *dst, uint16_t src_port,
			      uint16_t dst_port)
{
	struct net_ipv4_hdr *ip = (struct net_ipv4_hdr *)frame;
	struct net_udp_hdr *udp =
		(struct net_udp_hdr *)(frame + NET_IPV4H_LEN);

	zassert_true(NET_IPV4UDPH_LEN <= cap, "UDP frame buffer too small");
	memset(frame, 0, NET_IPV4UDPH_LEN);

	ip->vhl = 0x45;
	ip->ttl = TEST_TTL;
	ip->proto = NET_IPPROTO_UDP;
	ip->len = net_htons(NET_IPV4UDPH_LEN);
	net_ipv4_addr_copy_raw(ip->src, src->s4_addr);
	net_ipv4_addr_copy_raw(ip->dst, dst->s4_addr);

	udp->src_port = net_htons(src_port);
	udp->dst_port = net_htons(dst_port);
	udp->len = net_htons(NET_UDPH_LEN);

	set_l4_checksum(frame, NET_IPPROTO_UDP);
	ip->chksum = ipv4_header_checksum(ip);

	return NET_IPV4UDPH_LEN;
}

/* Wrap an IPv4 packet in an uncompressed PPP HDLC frame and feed it to the
 * built-in driver as the UART would have delivered it.
 */
static void feed_ppp_ipv4_fcs(const uint8_t *ip, size_t ip_len, bool corrupt_fcs)
{
	uint8_t body[4U + FRAME_MAX + 2U];
	uint8_t wire[2U * sizeof(body) + 2U];
	size_t body_len = 0U;
	size_t wire_len = 0U;
	uint16_t fcs;

	zassert_true(ip_len <= FRAME_MAX, "PPP payload too large (%zu)",
		     ip_len);

	body[body_len++] = 0xffU;
	body[body_len++] = 0x03U;
	body[body_len++] = 0x00U;
	body[body_len++] = 0x21U;
	memcpy(&body[body_len], ip, ip_len);
	body_len += ip_len;

	fcs = crc16_ccitt(0xffff, body, body_len) ^ 0xffffU;
	if (corrupt_fcs) {
		fcs ^= 0x0001U;
	}
	body[body_len++] = (uint8_t)(fcs & 0xffU);
	body[body_len++] = (uint8_t)(fcs >> 8);

	wire[wire_len++] = 0x7eU;
	for (size_t i = 0U; i < body_len; i++) {
		uint8_t byte = body[i];

		if (byte == 0x7eU || byte == 0x7dU || byte < 0x20U) {
			wire[wire_len++] = 0x7dU;
			wire[wire_len++] = byte ^ 0x20U;
		} else {
			wire[wire_len++] = byte;
		}
	}
	wire[wire_len++] = 0x7eU;

	ppp_driver_feed_data(wire, (int)wire_len);
}

static void feed_ppp_ipv4(const uint8_t *ip, size_t ip_len)
{
	feed_ppp_ipv4_fcs(ip, ip_len, false);
}

static void wan_iface_init(struct net_if *iface)
{
	static uint8_t mac[6] = { 0x02, 0x00, 0x5e, 0x00, 0x53, 0x02 };

	net_if_set_link_addr(iface, mac, sizeof(mac), NET_LINK_DUMMY);
}

static int wan_send(const struct device *dev, struct net_pkt *pkt)
{
	struct net_pkt_cursor backup;
	uint8_t tmp[FRAME_MAX];
	size_t len;

	net_pkt_cursor_backup(pkt, &backup);
	net_pkt_cursor_init(pkt);
	len = net_pkt_get_len(pkt);
	if (len > sizeof(tmp)) {
		len = sizeof(tmp);
	}
	if (net_pkt_read(pkt, tmp, len) == 0 && len >= NET_IPV4H_LEN &&
	    (tmp[0] >> 4) == 4U) {
		memcpy(wan_frame, tmp, len);
		wan_frame_len = len;
		wan_frames++;
		k_sem_give(&wan_sem);
	}
	net_pkt_cursor_restore(pkt, &backup);

	ARG_UNUSED(dev);
	return 0;
}

static DEVICE_API(dummy, ppp_nat_wan_api) = {
	.iface_api.init = wan_iface_init,
	.send = wan_send,
};

NET_DEVICE_INIT_INSTANCE(ppp_nat_wan, "ppp-nat-wan", wan, NULL, NULL,
			 &dev_data_wan, NULL,
			 CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,
			 &ppp_nat_wan_api, DUMMY_L2,
			 NET_L2_GET_CTX_TYPE(DUMMY_L2), NET_IPV4_MTU);

static void ppp_tx_cb(struct net_pkt *pkt)
{
	struct net_pkt_cursor backup;
	uint8_t tmp[FRAME_MAX];
	size_t len;

	if (net_pkt_is_ppp(pkt)) {
		return;
	}

	net_pkt_cursor_backup(pkt, &backup);
	net_pkt_cursor_init(pkt);
	len = net_pkt_get_len(pkt);
	if (len > sizeof(tmp)) {
		len = sizeof(tmp);
	}
	if (net_pkt_read(pkt, tmp, len) == 0 && len >= NET_IPV4H_LEN &&
	    (tmp[0] >> 4) == 4U) {
		memcpy(ppp_frame, tmp, len);
		ppp_frame_len = len;
		ppp_frames++;
		k_sem_give(&ppp_sem);
	}
	net_pkt_cursor_restore(pkt, &backup);
}

static void reset_wan_capture(void)
{
	while (k_sem_take(&wan_sem, K_NO_WAIT) == 0) {
	}
	wan_frame_len = 0U;
	wan_frames = 0;
	memset(wan_frame, 0, sizeof(wan_frame));
}

static void reset_ppp_capture(void)
{
	while (k_sem_take(&ppp_sem, K_NO_WAIT) == 0) {
	}
	ppp_frame_len = 0U;
	ppp_frames = 0;
	memset(ppp_frame, 0, sizeof(ppp_frame));
}

static bool wait_wan(void)
{
	return k_sem_take(&wan_sem, K_MSEC(250)) == 0;
}

static bool wait_ppp(void)
{
	return k_sem_take(&ppp_sem, K_MSEC(250)) == 0;
}

static void inject_wan(const uint8_t *frame, size_t len)
{
	struct net_pkt *pkt;

	pkt = net_pkt_rx_alloc_with_buffer(wan_iface, len, NET_AF_UNSPEC, 0,
					   K_MSEC(100));
	zassert_not_null(pkt, "cannot allocate the WAN packet");
	zassert_not_null(net_buf_add_mem(pkt->buffer, frame, len),
			 "cannot copy the WAN frame");
	zassert_ok(net_recv_data(wan_iface, pkt), "WAN ingress failed");
}

static void add_ipv4(struct net_if *iface, const char *addr_str, uint8_t mask_len)
{
	struct net_in_addr addr;
	struct net_in_addr mask = { { { 255, 255, 255, 0 } } };

	zassert_ok(net_addr_pton(NET_AF_INET, addr_str, &addr),
		   "invalid address %s", addr_str);
	zassert_not_null(net_if_ipv4_addr_add(iface, &addr, NET_ADDR_MANUAL, 0),
			 "cannot add %s", addr_str);
	if (mask_len == 32U) {
		mask.s4_addr[3] = 255U;
	} else {
		mask.s4_addr[3] = 0U;
	}
	zassert_true(net_if_ipv4_set_netmask_by_addr(iface, &addr, &mask),
		     "cannot set the netmask on %s", addr_str);
}

static void *ppp_nat_flow_setup(void)
{
	struct net_in_addr wan;
	struct net_in_addr gw;
	int ret;

	ppp_iface = net_if_get_first_by_type(&NET_L2_GET_NAME(PPP));
	wan_iface = NET_IF_GET(ppp_nat_wan, wan);
	zassert_not_null(ppp_iface, "PPP interface not found");
	zassert_not_null(wan_iface, "WAN interface not found");

	zassert_ok(nat_init(), "NAT event callback did not init");
	zassert_ok(ppp_server_init(), "PPP server address setup failed");

	zassert_ok(net_addr_pton(NET_AF_INET, WAN_ADDR, &wan),
		   "invalid WAN address");
	zassert_ok(net_addr_pton(NET_AF_INET, WAN_GW, &gw),
		   "invalid gateway address");
	add_ipv4(wan_iface, WAN_ADDR, 24U);
	ret = net_if_up(wan_iface);
	zassert_true(ret == 0 || ret == -EALREADY, "WAN iface up: %d", ret);

	ppp_l2_register_pkt_cb(NULL);
	ppp_driver_register_send_cb(ppp_tx_cb);

	ret = net_if_up(ppp_iface);
	zassert_true(ret == 0 || ret == -EALREADY, "PPP iface up: %d", ret);
	k_sleep(K_MSEC(250));

	ppp_ctx = net_if_l2_data(ppp_iface);
	zassert_not_null(ppp_ctx, "PPP context missing");

	/* No peer completes LCP/IPCP in this test: fake the negotiated link so
	 * the real PPP L2 accepts and sends IPv4 frames.
	 */
	ppp_change_state(&ppp_ctx->lcp.fsm, PPP_OPENED);
	ppp_link_established(ppp_ctx, &ppp_ctx->lcp.fsm);
	k_sleep(K_MSEC(250));

	ppp_change_state(&ppp_ctx->ipcp.fsm, PPP_OPENED);
	ppp_ctx->is_ipcp_up = true;
	ppp_network_up(ppp_ctx, PPP_IP);
	zassert_equal(ppp_ctx->phase, PPP_RUNNING,
		      "PPP phase %d, expected RUNNING", ppp_ctx->phase);

	return NULL;
}

static void ppp_nat_flow_before(void *data)
{
	struct net_in_addr gw;

	ARG_UNUSED(data);

	zassert_ok(net_addr_pton(NET_AF_INET, WAN_GW, &gw),
		   "invalid gateway address");
	zassert_ok(nat_start(ppp_iface, wan_iface),
		   "the shipped NAT install failed");
	zassert_ok(wifi_sta_router_install(wan_iface, &gw, TEST_LEASE_S),
		   "the bind function failed");
	reset_wan_capture();
	reset_ppp_capture();
}

static void ppp_nat_flow_after(void *data)
{
	struct net_in_addr gw;

	ARG_UNUSED(data);

	(void)nat_stop();
	if (net_addr_pton(NET_AF_INET, WAN_GW, &gw) >= 0) {
		(void)wifi_sta_router_remove(wan_iface, &gw);
	}
	reset_wan_capture();
	reset_ppp_capture();
}

/* Send a peer SYN through real HDLC framing and return the external port on
 * the captured WAN frame.
 */
static uint16_t send_ppp_syn(const struct net_in_addr *peer,
			     const struct net_in_addr *remote,
			     uint16_t peer_port, uint8_t flags)
{
	uint8_t frame[FRAME_MAX];
	const struct net_ipv4_hdr *ip;
	const struct net_tcp_hdr *tcp;
	struct net_in_addr wan;
	size_t len;

	zassert_ok(net_addr_pton(NET_AF_INET, WAN_ADDR, &wan),
		   "invalid WAN address");
	len = build_tcp_frame(frame, sizeof(frame), peer, remote, peer_port,
			      SERVER_PORT, flags);

	reset_wan_capture();
	feed_ppp_ipv4(frame, len);
	zassert_true(wait_wan(), "PPP TCP SYN from port %u was not forwarded",
		     peer_port);
	zassert_equal(wan_frames, 1, "captured %d WAN frames", wan_frames);
	zassert_true(wan_frame_len >= NET_IPV4TCPH_LEN,
		     "forwarded frame is short (%zu)", wan_frame_len);
	ip = (const struct net_ipv4_hdr *)wan_frame;
	tcp = (const struct net_tcp_hdr *)(wan_frame + NET_IPV4H_LEN);
	zassert_mem_equal(ip->src, wan.s4_addr, NET_IPV4_ADDR_SIZE,
			  "PPP SYN was not SNATed to %s", WAN_ADDR);
	zassert_equal(net_ntohs(tcp->dst_port), SERVER_PORT,
		      "PPP SYN went to port %u", net_ntohs(tcp->dst_port));
	zassert_equal(tcp->flags, flags, "PPP SYN flags changed (%#x)",
		      tcp->flags);
	zassert_true(ipv4_checksum_is_valid(wan_frame, wan_frame_len),
		     "forwarded IPv4 checksum invalid");
	zassert_true(l4_checksum_is_valid(wan_frame, wan_frame_len,
					  NET_IPPROTO_TCP),
		     "forwarded TCP checksum invalid");

	return net_ntohs(tcp->src_port);
}

/* Inject a remote server reply on the WAN and check the DNATed frame the PPP
 * driver received.
 */
static void expect_ppp_reply(const struct net_in_addr *remote,
			     const struct net_in_addr *wan,
			     const struct net_in_addr *peer, uint16_t ext_port,
			     uint16_t peer_port, uint8_t flags)
{
	uint8_t frame[FRAME_MAX];
	const struct net_ipv4_hdr *ip;
	const struct net_tcp_hdr *tcp;
	size_t len;

	len = build_tcp_frame(frame, sizeof(frame), remote, wan, SERVER_PORT,
			      ext_port, flags);
	reset_ppp_capture();
	inject_wan(frame, len);
	zassert_true(wait_ppp(), "reply to port %u did not reach PPP",
		     peer_port);
	zassert_equal(ppp_frames, 1, "captured %d PPP packets", ppp_frames);
	zassert_true(ppp_frame_len >= NET_IPV4TCPH_LEN,
		     "PPP reply is short (%zu)", ppp_frame_len);
	ip = (const struct net_ipv4_hdr *)ppp_frame;
	tcp = (const struct net_tcp_hdr *)(ppp_frame + NET_IPV4H_LEN);
	zassert_mem_equal(ip->dst, peer->s4_addr, NET_IPV4_ADDR_SIZE,
			  "PPP reply did not reach %s", PEER_ADDR);
	zassert_equal(net_ntohs(tcp->dst_port), peer_port,
		      "PPP reply went to port %u, not %u",
		      net_ntohs(tcp->dst_port), peer_port);
	zassert_equal(tcp->flags, flags, "PPP reply flags changed (%#x)",
		      tcp->flags);
	zassert_true(ipv4_checksum_is_valid(ppp_frame, ppp_frame_len),
		     "PPP reply IPv4 checksum invalid");
	zassert_true(l4_checksum_is_valid(ppp_frame, ppp_frame_len,
					  NET_IPPROTO_TCP),
		     "PPP reply TCP checksum invalid");
}

ZTEST(ppp_nat_flow, test_ppp_hdlc_round_trip_and_later_flow)
{
	struct net_in_addr peer;
	struct net_in_addr remote;
	struct net_in_addr wan;
	const uint16_t first_port = 40000U;
	const uint16_t later_port = 40001U;
	uint16_t ext_first;
	uint16_t ext_later;
	uint8_t frame[FRAME_MAX];
	size_t len;

	zassert_ok(net_addr_pton(NET_AF_INET, PEER_ADDR, &peer), "invalid peer");
	zassert_ok(net_addr_pton(NET_AF_INET, REMOTE_ADDR, &remote),
		   "invalid remote");
	zassert_ok(net_addr_pton(NET_AF_INET, WAN_ADDR, &wan), "invalid WAN");

	/* First flow: HDLC SYN -> WAN SNAT, SYN-ACK -> PPP DNAT, ACK -> WAN. */
	ext_first = send_ppp_syn(&peer, &remote, first_port, TCP_FLAG_SYN);
	zassert_not_equal(ext_first, 0U, "first external port is zero");

	expect_ppp_reply(&remote, &wan, &peer, ext_first, first_port,
			 TCP_FLAG_SYN | TCP_FLAG_ACK);

	zassert_equal(send_ppp_syn(&peer, &remote, first_port, TCP_FLAG_ACK),
		      ext_first, "ACK did not reuse the first flow mapping");

	/* A later flow to the same server still gets a distinct port and its
	 * reply reaches its own peer port.
	 */
	ext_later = send_ppp_syn(&peer, &remote, later_port, TCP_FLAG_SYN);
	zassert_not_equal(ext_later, 0U, "later external port is zero");
	zassert_not_equal(ext_later, ext_first,
			  "later flow reused external port %u", ext_first);
	expect_ppp_reply(&remote, &wan, &peer, ext_later, later_port,
			 TCP_FLAG_SYN | TCP_FLAG_ACK);

	/* The earlier flow's retransmit still keeps its mapping. */
	zassert_equal(send_ppp_syn(&peer, &remote, first_port, TCP_FLAG_SYN),
		      ext_first, "first flow retransmit changed external port");

	/* A malformed (bad FCS) HDLC frame must be dropped before NAT. */
	len = build_tcp_frame(frame, sizeof(frame), &peer, &remote, 40002U,
			      SERVER_PORT, TCP_FLAG_SYN);
	reset_wan_capture();
	feed_ppp_ipv4_fcs(frame, len, true);
	zassert_false(wait_wan(), "a bad-FCS frame was forwarded");
	zassert_equal(wan_frames, 0, "bad-FCS frame reached the WAN");
}

ZTEST(ppp_nat_flow,
      test_repeated_syn_timeouts_and_background_churn_after_first_flow)
{
	enum {
		CHURN_TCP_FLOWS = 4,
		CHURN_UDP_FLOWS = 4,
	};
	struct net_in_addr peer;
	struct net_in_addr remote;
	struct net_in_addr wan;
	const uint16_t first_port = 41000U;
	const uint16_t churn_tcp_base = 42000U;
	const uint16_t churn_udp_base = 43000U;
	const uint16_t fresh_port = 44000U;
	uint16_t ext_first;
	uint16_t ext_churn[CHURN_TCP_FLOWS];
	uint16_t old_ext_churn0;
	uint16_t ext_fresh;
	uint8_t frame[FRAME_MAX];
	const struct net_ipv4_hdr *ip;
	const struct net_udp_hdr *udp;
	size_t len;
	unsigned int i;

	zassert_ok(net_addr_pton(NET_AF_INET, PEER_ADDR, &peer), "invalid peer");
	zassert_ok(net_addr_pton(NET_AF_INET, REMOTE_ADDR, &remote),
		   "invalid remote");
	zassert_ok(net_addr_pton(NET_AF_INET, WAN_ADDR, &wan), "invalid WAN");

	/* First flow completes its handshake before the churn starts. */
	ext_first = send_ppp_syn(&peer, &remote, first_port, TCP_FLAG_SYN);
	expect_ppp_reply(&remote, &wan, &peer, ext_first, first_port,
			 TCP_FLAG_SYN | TCP_FLAG_ACK);

	/* Background churn: unreplied TCP SYNs and UDP datagrams from the peer
	 * while the first flow is open. Every one goes through PPP HDLC RX,
	 * NAT, and the DUMMY WAN, and gets its own translation. None receives
	 * a reply, so all expire on the 5 s unreply timeout.
	 */
	for (i = 0U; i < CHURN_TCP_FLOWS; i++) {
		ext_churn[i] = send_ppp_syn(&peer, &remote,
					    churn_tcp_base + (uint16_t)i,
					    TCP_FLAG_SYN);
		zassert_not_equal(ext_churn[i], 0U,
				  "churn TCP flow %u has external port 0", i);
		for (unsigned int j = 0U; j < i; j++) {
			zassert_not_equal(ext_churn[i], ext_churn[j],
					  "churn TCP flows %u and %u shared "
					  "port %u", j, i, ext_churn[i]);
		}
	}
	for (i = 0U; i < CHURN_UDP_FLOWS; i++) {
		len = build_udp_frame(frame, sizeof(frame), &peer, &remote,
				      churn_udp_base + (uint16_t)i,
				      REMOTE_DNS_PORT);
		reset_wan_capture();
		feed_ppp_ipv4(frame, len);
		zassert_true(wait_wan(), "churn UDP flow %u was not forwarded",
			     i);
		ip = (const struct net_ipv4_hdr *)wan_frame;
		udp = (const struct net_udp_hdr *)(wan_frame + NET_IPV4H_LEN);
		zassert_mem_equal(ip->src, wan.s4_addr, NET_IPV4_ADDR_SIZE,
				  "churn UDP flow %u was not SNATed", i);
		zassert_equal(net_ntohs(udp->dst_port), REMOTE_DNS_PORT,
			      "churn UDP flow %u changed destination port", i);
		zassert_true(ipv4_checksum_is_valid(wan_frame, wan_frame_len),
			     "churn UDP flow %u IPv4 checksum invalid", i);
		zassert_true(l4_checksum_is_valid(wan_frame, wan_frame_len,
						  NET_IPPROTO_UDP),
			     "churn UDP flow %u UDP checksum invalid", i);
	}

	/* The established flow still forwards in the peer direction while the
	 * unreplied churn entries wait to time out.
	 */
	zassert_equal(send_ppp_syn(&peer, &remote, first_port, TCP_FLAG_ACK),
		      ext_first, "first flow mapping changed during churn");

	old_ext_churn0 = ext_churn[0];

	/* Wait past the 5 s unreply timeout. The first flow was confirmed by
	 * its SYN-ACK, so its 60 s reply timeout keeps it.
	 */
	k_sleep(K_MSEC(5700));

	/* A fresh flow after the sweep is still translated and answered. */
	ext_fresh = send_ppp_syn(&peer, &remote, fresh_port, TCP_FLAG_SYN);
	zassert_not_equal(ext_fresh, 0U, "fresh external port is zero");
	expect_ppp_reply(&remote, &wan, &peer, ext_fresh, fresh_port,
			 TCP_FLAG_SYN | TCP_FLAG_ACK);

	/* The first flow survived the timeout churn and still receives data. */
	expect_ppp_reply(&remote, &wan, &peer, ext_first, first_port,
			 TCP_FLAG_PSH | TCP_FLAG_ACK);

	/* An expired churn port is reusable by the same internal port. */
	ext_churn[0] = send_ppp_syn(&peer, &remote, churn_tcp_base,
				    TCP_FLAG_SYN);
	zassert_equal(ext_churn[0], old_ext_churn0,
		      "expired churn port was reused as %u, not %u",
		      ext_churn[0], old_ext_churn0);
	expect_ppp_reply(&remote, &wan, &peer, ext_churn[0], churn_tcp_base,
			 TCP_FLAG_SYN | TCP_FLAG_ACK);
}

ZTEST_SUITE(ppp_nat_flow, NULL, ppp_nat_flow_setup, ppp_nat_flow_before,
	    ppp_nat_flow_after, NULL);
