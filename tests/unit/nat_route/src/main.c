/*
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * Regression test for IPv4 forwarding to an off-link destination (VS-UT-07).
 *
 * A datagram from the PPP peer (192.168.11.2) to 203.0.113.7 arrives on the
 * PPP interface and is not for the device. The forwarding path must send it
 * toward the WAN gateway (10.13.37.1). DHCPv4 supplies only the gateway
 * address, so the DHCP bind must install it as a default router for the route
 * lookup to succeed.
 *
 * The interfaces are fake: two devices on the DUMMY L2 layer with a send
 * callback that records the frame. No TAP, no root.
 *
 * The TCP, ICMP and GRE cases cover the translation contract and its
 * regression risks: TCP SYN checksum validation after NAT, translated
 * SYN-ACK delivery back to the peer, and dropping a protocol outside the NAT
 * rule set instead of looping it back out PPP.
 */

#include <stdio.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/logging/log.h>
#include <zephyr/logging/log_backend.h>
#include <zephyr/logging/log_backend_std.h>
#include <zephyr/logging/log_output.h>
#include <zephyr/net_buf.h>
#include <zephyr/net/dummy.h>
#include <zephyr/net/ipv4_nat.h>
#include <zephyr/net/net_core.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/net_l2.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/sys/printk.h>
#include <zephyr/ztest.h>

#include "host_syn_fixture.h"
#include "nat.h"
#include "wifi_sta.h"

/* nat_init() asks for the PPP L2 by name. This test has no PPP L2 and never
 * runs the event callback that would use it, so an empty L2 satisfies the link.
 */
const struct net_l2 _net_l2_PPP = { 0 };

#define DEV_ADDR "192.168.11.1"
#define PEER_ADDR "192.168.11.2"
#define WAN_ADDR "10.13.37.2"
#define WAN_GW "10.13.37.1"
#define OFF_LINK_DST "203.0.113.7"

#define PEER_PORT 40000U
#define TEST_PORT 9000U
#define TEST_TTL 64U
#define TEST_LEASE_S 300U

#define SERVER_ADDR "1.1.1.1"
#define TCP_SRC_PORT 40000U
#define CONTROL_SRC_PORT 49000U
#define REPLY_CTRL_SRC_PORT 44000U
#define FILL_PORT_BASE 50000U
#define POOL_PORT_BASE 52000U
/* Peak concurrent flow count the conntrack pool must support: ten peer flows
 * plus one background flow.
 */
#define OWNER_PEAK_FLOWS 11U
#define SERVER_PORT 443U
#define TCP_FLAG_FIN 0x01U
#define TCP_FLAG_SYN 0x02U
#define TCP_FLAG_RST 0x04U
#define TCP_FLAG_ACK 0x10U
#define ICMP_ID 0x1234U
#define ICMP_SEQ 1U
#define GRE_PROTO 47U
#define FRAME_MAX 128U

static uint8_t dev_data_ppp;
static uint8_t dev_data_wan;

static struct net_if *ppp_iface;
static struct net_if *wan_iface;

K_SEM_DEFINE(sent_sem, 0, UINT_MAX);

static int sent_frames;
static struct net_if *sent_iface;
static uint8_t sent_ttl;
static struct net_in_addr sent_src;
static struct net_in_addr sent_dst;
static uint8_t sent_frame[FRAME_MAX];
static size_t sent_frame_len;

/* TX-stall model for the DUMMY L2 driver. When stall_mode is HOLD the driver
 * takes a reference to the packet and reports it queued (return 0, so
 * dummy_send drops its own reference); the test later completes or drops the
 * held completion. FAIL makes the driver return an immediate error, which
 * makes net_if_tx() release the packet itself.
 */
enum tx_stall_mode {
	TX_STALL_NONE,
	TX_STALL_HOLD,
	TX_STALL_FAIL,
};

#define STALL_MAX 8
static enum tx_stall_mode stall_mode;
static struct net_pkt *stalled_pkts[STALL_MAX];
static size_t stalled_count;

/* Captures the device log text so a case can assert what the send filter
 * prints. The line under test is emitted in the caller context (immediate log
 * mode), and fake_send() gives the semaphore after the filter ran, so the text
 * is complete when wait_sent() returns.
 */
#define LOG_CAPTURE_MAX 4096U

static char log_capture[LOG_CAPTURE_MAX];
static size_t log_capture_len;
static bool log_capture_enabled;

static int log_capture_out(uint8_t *data, size_t length, void *ctx)
{
	ARG_UNUSED(ctx);

	if (log_capture_enabled) {
		for (size_t i = 0U; i < length; i++) {
			if (log_capture_len + 1U < sizeof(log_capture)) {
				log_capture[log_capture_len++] = (char)data[i];
				log_capture[log_capture_len] = '\0';
			}
		}
	}

	return (int)length;
}

static uint8_t log_capture_output_buf[1];

LOG_OUTPUT_DEFINE(log_output_capture, log_capture_out, log_capture_output_buf,
		  sizeof(log_capture_output_buf));

static void log_capture_process(const struct log_backend *const backend,
				union log_msg_generic *msg)
{
	uint32_t flags = log_backend_std_get_flags();

	ARG_UNUSED(backend);

	log_format_func_t_get(LOG_OUTPUT_TEXT)(&log_output_capture, &msg->log,
					       flags);
}

static void log_capture_init(struct log_backend const *const backend)
{
	ARG_UNUSED(backend);
}

static void log_capture_panic(struct log_backend const *const backend)
{
	ARG_UNUSED(backend);
}

static const struct log_backend_api log_capture_api = {
	.process = log_capture_process,
	.init = log_capture_init,
	.panic = log_capture_panic,
};

LOG_BACKEND_DEFINE(log_backend_capture, log_capture_api, true);

static void log_capture_reset(void)
{
	log_capture_len = 0U;
	log_capture[0] = '\0';
	log_capture_enabled = true;
}

static const char *log_capture_stop(void)
{
	log_capture_enabled = false;

	return log_capture;
}

/* Records every IPv4 frame the stack hands to the WAN or PPP driver. */
static int fake_send(const struct device *dev, struct net_pkt *pkt)
{
	NET_PKT_DATA_ACCESS_CONTIGUOUS_DEFINE(ipv4_access, struct net_ipv4_hdr);
	struct net_pkt_cursor backup;
	struct net_ipv4_hdr *hdr;
	bool captured = false;
	size_t len;

	net_pkt_cursor_backup(pkt, &backup);
	net_pkt_cursor_init(pkt);

	/* Keep the whole frame so a case can check the checksums after NAT. */
	len = net_pkt_get_len(pkt);
	if (len > sizeof(sent_frame)) {
		len = sizeof(sent_frame);
	}
	sent_frame_len = net_pkt_read(pkt, sent_frame, len) == 0 ? len : 0U;

	net_pkt_cursor_init(pkt);
	hdr = (struct net_ipv4_hdr *)net_pkt_get_data(pkt, &ipv4_access);
	if (hdr != NULL && (hdr->vhl >> 4) == 4U) {
		captured = true;
		sent_frames++;
		sent_iface = net_if_lookup_by_dev(dev);
		sent_ttl = hdr->ttl;
		net_ipv4_addr_copy_raw(sent_src.s4_addr, hdr->src);
		net_ipv4_addr_copy_raw(sent_dst.s4_addr, hdr->dst);
	}

	net_pkt_cursor_restore(pkt, &backup);

	if (stall_mode == TX_STALL_FAIL) {
		if (captured) {
			k_sem_give(&sent_sem);
		}
		return -EIO;
	}

	if (stall_mode == TX_STALL_HOLD) {
		zassert_true(stalled_count < ARRAY_SIZE(stalled_pkts),
			     "stall queue overflow");
		net_pkt_ref(pkt);
		stalled_pkts[stalled_count++] = pkt;
	}

	if (captured) {
		k_sem_give(&sent_sem);
	}

	return 0;
}

static void release_stalled(void)
{
	for (size_t i = 0U; i < stalled_count; i++) {
		net_pkt_unref(stalled_pkts[i]);
		stalled_pkts[i] = NULL;
	}

	stalled_count = 0U;
}

struct pool_snapshot {
	uint32_t rx_pkts_free;
	uint32_t tx_pkts_free;
	size_t rx_bufs_avail;
	size_t tx_bufs_avail;
};

static void take_pool_snapshot(struct pool_snapshot *snap)
{
	struct k_mem_slab *rx_slab;
	struct k_mem_slab *tx_slab;
	struct net_buf_pool *rx_bufs;
	struct net_buf_pool *tx_bufs;

	net_pkt_get_info(&rx_slab, &tx_slab, &rx_bufs, &tx_bufs);
	snap->rx_pkts_free = k_mem_slab_num_free_get(rx_slab);
	snap->tx_pkts_free = k_mem_slab_num_free_get(tx_slab);
	snap->rx_bufs_avail = net_buf_get_available(rx_bufs);
	snap->tx_bufs_avail = net_buf_get_available(tx_bufs);
}

static bool pool_snapshot_same(const struct pool_snapshot *a,
			       const struct pool_snapshot *b)
{
	return a->rx_pkts_free == b->rx_pkts_free &&
	       a->tx_pkts_free == b->tx_pkts_free &&
	       a->rx_bufs_avail == b->rx_bufs_avail &&
	       a->tx_bufs_avail == b->tx_bufs_avail;
}

static bool wait_pools_restored(const struct pool_snapshot *baseline)
{
	struct pool_snapshot now;

	for (int i = 0; i < 500; i++) {
		take_pool_snapshot(&now);
		if (pool_snapshot_same(baseline, &now)) {
			return true;
		}
		k_sleep(K_MSEC(1));
	}

	return false;
}

static void fake_iface_init(struct net_if *iface)
{
	static uint8_t mac_ppp[6] = { 0x02, 0x00, 0x5e, 0x00, 0x53, 0x01 };
	static uint8_t mac_wan[6] = { 0x02, 0x00, 0x5e, 0x00, 0x53, 0x02 };
	const char *name = net_if_get_device(iface)->name;
	uint8_t *mac = strcmp(name, "nat-route-ppp") == 0 ? mac_ppp : mac_wan;

	net_if_set_link_addr(iface, mac, 6, NET_LINK_DUMMY);
}

static DEVICE_API(dummy, fake_api) = {
	.iface_api.init = fake_iface_init,
	.send = fake_send,
};

NET_DEVICE_INIT_INSTANCE(nat_route_ppp, "nat-route-ppp", ppp, NULL, NULL,
			 &dev_data_ppp, NULL,
			 CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &fake_api,
			 DUMMY_L2, NET_L2_GET_CTX_TYPE(DUMMY_L2), NET_IPV4_MTU);

NET_DEVICE_INIT_INSTANCE(nat_route_wan, "nat-route-wan", wan, NULL, NULL,
			 &dev_data_wan, NULL,
			 CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &fake_api,
			 DUMMY_L2, NET_L2_GET_CTX_TYPE(DUMMY_L2), NET_IPV4_MTU);

static uint16_t ipv4_header_checksum(const struct net_ipv4_hdr *hdr)
{
	const uint8_t *data = (const uint8_t *)hdr;
	uint32_t sum = 0U;

	for (size_t i = 0; i < sizeof(*hdr); i += 2U) {
		sum += ((uint16_t)data[i] << 8) | data[i + 1];
	}

	while ((sum >> 16U) != 0U) {
		sum = (sum & 0xFFFFU) + (sum >> 16U);
	}

	return net_htons((uint16_t)(~sum & 0xFFFFU));
}

/* Ones-complement sum of the bytes, read as 16-bit words in wire order.
 * A valid IPv4, TCP or ICMP checksum gives 0xFFFF.
 */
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

/* The field value for a sum that already covers the zeroed field. */
static uint16_t ones_complement(uint32_t sum)
{
	return net_htons((uint16_t)(~sum & 0xFFFFU));
}

static bool ipv4_checksum_is_valid(const uint8_t *frame, size_t len)
{
	return len >= NET_IPV4H_LEN &&
	       ones_sum(0U, frame, NET_IPV4H_LEN) == 0xFFFFU;
}

/* The pseudo header (source, destination, zero, protocol, TCP length) plus
 * the TCP header. A valid checksum gives 0xFFFF.
 */
static bool tcp_checksum_is_valid(const uint8_t *frame, size_t len)
{
	const struct net_ipv4_hdr *ip = (const struct net_ipv4_hdr *)frame;
	size_t hdr_len;
	size_t total;
	size_t seg_len;
	uint32_t sum;

	if (len < NET_IPV4TCPH_LEN || ip->vhl != 0x45U ||
	    ip->proto != NET_IPPROTO_TCP) {
		return false;
	}

	hdr_len = (ip->vhl & 0x0FU) * 4U;
	total = net_ntohs(ip->len);
	if (total < hdr_len + NET_TCPH_LEN || total > len) {
		return false;
	}

	seg_len = total - hdr_len;
	sum = ones_sum(0U, ip->src, 2U * NET_IPV4_ADDR_SIZE);
	sum += NET_IPPROTO_TCP + (uint32_t)seg_len;
	sum = ones_sum(sum, frame + hdr_len, seg_len);

	return sum == 0xFFFFU;
}

/* The ICMPv4 checksum covers the message only, with no pseudo header. */
static bool icmp_checksum_is_valid(const uint8_t *frame, size_t len)
{
	const struct net_ipv4_hdr *ip = (const struct net_ipv4_hdr *)frame;
	size_t total;

	if (len < NET_IPV4ICMPH_LEN || ip->proto != NET_IPPROTO_ICMP) {
		return false;
	}

	total = net_ntohs(ip->len);
	if (total < NET_IPV4ICMPH_LEN || total > len) {
		return false;
	}

	return ones_sum(0U, frame + NET_IPV4H_LEN,
			total - NET_IPV4H_LEN) == 0xFFFFU;
}

/* Injects a TCP segment into the RX path of iface, as a peer would. */
static void recv_tcp(struct net_if *iface, const struct net_in_addr *src,
		     const struct net_in_addr *dst, uint16_t src_port,
		     uint16_t dst_port, uint8_t flags)
{
	struct net_pkt *pkt;
	struct net_ipv4_hdr *ip;
	struct net_tcp_hdr *tcp;
	uint32_t sum;

	pkt = net_pkt_rx_alloc_with_buffer(iface, NET_IPV4TCPH_LEN,
					   NET_AF_UNSPEC, 0, K_NO_WAIT);
	zassert_not_null(pkt, "cannot allocate the TCP frame");

	ip = (struct net_ipv4_hdr *)net_buf_add(pkt->buffer, NET_IPV4H_LEN);
	memset(ip, 0, NET_IPV4H_LEN);
	ip->vhl = 0x45;
	ip->ttl = TEST_TTL;
	ip->proto = NET_IPPROTO_TCP;
	ip->len = net_htons(NET_IPV4TCPH_LEN);
	net_ipv4_addr_copy_raw(ip->src, src->s4_addr);
	net_ipv4_addr_copy_raw(ip->dst, dst->s4_addr);

	tcp = (struct net_tcp_hdr *)net_buf_add(pkt->buffer, NET_TCPH_LEN);
	memset(tcp, 0, NET_TCPH_LEN);
	tcp->src_port = net_htons(src_port);
	tcp->dst_port = net_htons(dst_port);
	tcp->seq[3] = 0x01;
	tcp->offset = 0x50;
	tcp->flags = flags;
	tcp->wnd[0] = 0xFA;
	tcp->wnd[1] = 0xF0;

	sum = ones_sum(0U, ip->src, 2U * NET_IPV4_ADDR_SIZE);
	sum += NET_IPPROTO_TCP + NET_TCPH_LEN;
	sum = ones_sum(sum, tcp, NET_TCPH_LEN);
	tcp->chksum = ones_complement(sum);

	ip->chksum = ipv4_header_checksum(ip);

	zassert_ok(net_recv_data(iface, pkt), "TCP ingress failed");
}

/* Injects exact IPv4 packet bytes, as they arrive on the PPP link, into iface.
 * Fixture bytes are copied unchanged.
 */
static void recv_raw(struct net_if *iface, const uint8_t *frame, size_t len)
{
	struct net_pkt *pkt;

	pkt = net_pkt_rx_alloc_with_buffer(iface, len, NET_AF_UNSPEC, 0,
					   K_NO_WAIT);
	zassert_not_null(pkt, "cannot allocate the %zu-byte frame", len);
	zassert_not_null(net_buf_add_mem(pkt->buffer, frame, len),
			 "cannot copy the %zu-byte frame", len);
	zassert_ok(net_recv_data(iface, pkt), "raw ingress failed");
}

struct icmp_echo_request {
	struct net_icmp_hdr hdr;
	uint16_t id;
	uint16_t seq;
	uint32_t data;
} __packed;

/* Injects an ICMPv4 echo request, with a valid checksum, into iface. */
static void recv_icmp_echo(struct net_if *iface, const struct net_in_addr *src,
			   const struct net_in_addr *dst)
{
	struct net_pkt *pkt;
	struct net_ipv4_hdr *ip;
	struct icmp_echo_request *echo;
	uint32_t sum;

	pkt = net_pkt_rx_alloc_with_buffer(iface,
					   NET_IPV4H_LEN + sizeof(*echo),
					   NET_AF_UNSPEC, 0, K_NO_WAIT);
	zassert_not_null(pkt, "cannot allocate the ICMP frame");

	ip = (struct net_ipv4_hdr *)net_buf_add(pkt->buffer, NET_IPV4H_LEN);
	memset(ip, 0, NET_IPV4H_LEN);
	ip->vhl = 0x45;
	ip->ttl = TEST_TTL;
	ip->proto = NET_IPPROTO_ICMP;
	ip->len = net_htons(NET_IPV4H_LEN + sizeof(*echo));
	net_ipv4_addr_copy_raw(ip->src, src->s4_addr);
	net_ipv4_addr_copy_raw(ip->dst, dst->s4_addr);

	echo = (struct icmp_echo_request *)net_buf_add(pkt->buffer, sizeof(*echo));
	memset(echo, 0, sizeof(*echo));
	echo->hdr.type = 8U; /* NET_ICMPV4_ECHO_REQUEST */
	echo->hdr.code = 0U;
	echo->id = net_htons(ICMP_ID);
	echo->seq = net_htons(ICMP_SEQ);
	memcpy(&echo->data, "nat!", 4);

	sum = ones_sum(0U, echo, sizeof(*echo));
	echo->hdr.chksum = ones_complement(sum);

	ip->chksum = ipv4_header_checksum(ip);

	zassert_ok(net_recv_data(iface, pkt), "ICMP ingress failed");
}

/* Injects a GRE packet (protocol 47) from the PPP peer. NAT handles only
 * TCP, UDP and ICMP, so the forwarder alone decides where it goes.
 */
static void recv_gre(struct net_if *iface, const struct net_in_addr *src,
		     const struct net_in_addr *dst)
{
	struct net_pkt *pkt;
	struct net_ipv4_hdr *ip;
	uint8_t *gre;

	pkt = net_pkt_rx_alloc_with_buffer(iface, NET_IPV4H_LEN + 12U,
					   NET_AF_UNSPEC, 0, K_NO_WAIT);
	zassert_not_null(pkt, "cannot allocate the GRE frame");

	ip = (struct net_ipv4_hdr *)net_buf_add(pkt->buffer, NET_IPV4H_LEN);
	memset(ip, 0, NET_IPV4H_LEN);
	ip->vhl = 0x45;
	ip->ttl = TEST_TTL;
	ip->proto = GRE_PROTO;
	ip->len = net_htons(NET_IPV4H_LEN + 12U);
	net_ipv4_addr_copy_raw(ip->src, src->s4_addr);
	net_ipv4_addr_copy_raw(ip->dst, dst->s4_addr);

	gre = net_buf_add(pkt->buffer, 12U);
	memset(gre, 0, 12U);

	ip->chksum = ipv4_header_checksum(ip);

	zassert_ok(net_recv_data(iface, pkt), "GRE ingress failed");
}

static void reset_sent(void)
{
	while (k_sem_take(&sent_sem, K_NO_WAIT) == 0) {
	}

	sent_frames = 0;
	sent_iface = NULL;
	sent_ttl = 0U;
	sent_frame_len = 0U;
	memset(sent_frame, 0, sizeof(sent_frame));
	memset(&sent_src, 0, sizeof(sent_src));
	memset(&sent_dst, 0, sizeof(sent_dst));
}

/* The traffic class layer may hand the frame to a TX thread. */
static bool wait_sent(void)
{
	return k_sem_take(&sent_sem, K_MSEC(250)) == 0;
}

/* Injects one TCP segment and copies the forwarded frame, if any, so a case
 * can inspect both the ingress and the egress side in one step.
 */
static bool send_tcp_capture(struct net_if *iface,
			     const struct net_in_addr *src,
			     const struct net_in_addr *dst, uint16_t src_port,
			     uint16_t dst_port, uint8_t flags, uint8_t *frame,
			     size_t *len, struct net_if **egress)
{
	bool sent;

	reset_sent();
	recv_tcp(iface, src, dst, src_port, dst_port, flags);
	sent = wait_sent();
	*egress = sent_iface;
	*len = sent_frame_len;
	if (sent && sent_frame_len <= FRAME_MAX) {
		memcpy(frame, sent_frame, sent_frame_len);
	}

	return sent;
}

/* The install is the shipped nat_start() (src/net/nat.c): it adds the peer /32
 * route and the three rules with the addresses from Kconfig, so the test does
 * not copy the rule fields.
 */

/* Injects a UDP datagram with explicit ports into the RX path of iface. */
static void recv_udp_flow(struct net_if *iface, const struct net_in_addr *src,
			  const struct net_in_addr *dst, uint16_t src_port,
			  uint16_t dst_port)
{
	struct net_ipv4_hdr *ip;
	struct net_udp_hdr *udp;
	struct net_pkt *pkt;

	pkt = net_pkt_rx_alloc_with_buffer(iface,
					   sizeof(*ip) + sizeof(*udp),
					   NET_AF_UNSPEC, 0, K_NO_WAIT);
	zassert_not_null(pkt, "cannot allocate the frame");

	ip = (struct net_ipv4_hdr *)net_buf_add(pkt->buffer, sizeof(*ip));
	memset(ip, 0, sizeof(*ip));
	ip->vhl = 0x45;
	ip->ttl = TEST_TTL;
	ip->proto = NET_IPPROTO_UDP;
	ip->len = net_htons(sizeof(*ip) + sizeof(*udp));
	net_ipv4_addr_copy_raw(ip->src, src->s4_addr);
	net_ipv4_addr_copy_raw(ip->dst, dst->s4_addr);
	ip->chksum = ipv4_header_checksum(ip);

	udp = (struct net_udp_hdr *)net_buf_add(pkt->buffer, sizeof(*udp));
	memset(udp, 0, sizeof(*udp));
	udp->src_port = net_htons(src_port);
	udp->dst_port = net_htons(dst_port);
	udp->len = net_htons(sizeof(*udp));

	zassert_ok(net_recv_data(iface, pkt), "ingress failed");
}

/* Injects a UDP datagram into the RX path of iface, as the peer would. */
static void recv_udp(struct net_if *iface, const struct net_in_addr *src,
		     const struct net_in_addr *dst)
{
	recv_udp_flow(iface, src, dst, PEER_PORT, TEST_PORT);
}

static void add_ipv4(struct net_if *iface, const char *addr_str)
{
	struct net_in_addr mask = { { { 255, 255, 255, 0 } } };
	struct net_in_addr addr;

	zassert_ok(net_addr_pton(NET_AF_INET, addr_str, &addr),
		   "invalid address %s", addr_str);
	zassert_not_null(net_if_ipv4_addr_add(iface, &addr, NET_ADDR_MANUAL, 0),
			 "cannot add %s", addr_str);
	zassert_true(net_if_ipv4_set_netmask_by_addr(iface, &addr, &mask),
		     "cannot set the netmask on %s", addr_str);
}

static void *nat_route_setup(void)
{
	int ret;

	ppp_iface = NET_IF_GET(nat_route_ppp, ppp);
	wan_iface = NET_IF_GET(nat_route_wan, wan);

	zassert_ok(nat_init(), "the NAT event callback did not init");

	add_ipv4(ppp_iface, DEV_ADDR);
	add_ipv4(wan_iface, WAN_ADDR);

	ret = net_if_up(ppp_iface);
	zassert_true(ret == 0 || ret == -EALREADY, "PPP iface up: %d", ret);
	ret = net_if_up(wan_iface);
	zassert_true(ret == 0 || ret == -EALREADY, "WAN iface up: %d", ret);

	return NULL;
}

ZTEST(nat_route_forward, test_offlink_datagram_reaches_the_gateway)
{
	struct net_in_addr peer;
	struct net_in_addr dst;
	struct net_in_addr gw;

	zassert_ok(net_addr_pton(NET_AF_INET, PEER_ADDR, &peer), "invalid peer");
	zassert_ok(net_addr_pton(NET_AF_INET, OFF_LINK_DST, &dst), "invalid dst");
	zassert_ok(net_addr_pton(NET_AF_INET, WAN_GW, &gw), "invalid gateway");
	zassert_false(net_if_ipv4_addr_onlink(NULL, &dst),
		      "setup: %s must be off-link", OFF_LINK_DST);

	/* Drive the DHCP bind path with the same call the DHCP_BOUND handler
	 * makes.
	 */
	zassert_ok(wifi_sta_router_install(wan_iface, &gw, TEST_LEASE_S),
		   "the bind function failed");
	zassert_not_null(net_if_ipv4_router_find_default(NULL, &dst),
			 "the bind installed no default router");

	reset_sent();
	recv_udp(ppp_iface, &peer, &dst);

	zassert_true(wait_sent(),
		     "the off-link datagram was not forwarded: the route lookup "
		     "found no route and no default router (ipv4.c:319-320)");
	zassert_equal(sent_frames, 1, "sent %d frames", sent_frames);
	zassert_true(net_ipv4_addr_cmp(&sent_dst, &dst),
		     "the destination address changed");
	zassert_equal(sent_ttl, TEST_TTL - 1U,
		      "the TTL was not decremented");
	/* No NAT rule here, so the egress interface stays the ingress one.
	 * On the device src/net/nat.c selects the Wi-Fi interface first.
	 */
}

/* The Wi-Fi link-down handler removes the router, so the same datagram is
 * dropped again and nothing is left behind.
 */
ZTEST(nat_route_forward, test_link_down_removes_the_router)
{
	struct net_in_addr peer;
	struct net_in_addr dst;
	struct net_in_addr gw;

	zassert_ok(net_addr_pton(NET_AF_INET, PEER_ADDR, &peer), "invalid peer");
	zassert_ok(net_addr_pton(NET_AF_INET, OFF_LINK_DST, &dst), "invalid dst");
	zassert_ok(net_addr_pton(NET_AF_INET, WAN_GW, &gw), "invalid gateway");

	zassert_ok(wifi_sta_router_install(wan_iface, &gw, TEST_LEASE_S),
		   "the bind function failed");
	zassert_not_null(net_if_ipv4_router_find_default(NULL, &dst),
			 "setup: no default router");

	zassert_ok(wifi_sta_router_remove(wan_iface, &gw),
		   "the link-down removal failed");
	zassert_is_null(net_if_ipv4_router_find_default(NULL, &dst),
			"the router survived the link-down");

	reset_sent();
	recv_udp(ppp_iface, &peer, &dst);
	zassert_false(wait_sent(),
		      "the off-link datagram was forwarded without a router");
	zassert_equal(sent_frames, 0, "sent %d frames", sent_frames);
}

ZTEST(nat_route_forward, test_onlink_datagram_reaches_the_wan)
{
	struct net_in_addr peer;
	struct net_in_addr gw;

	zassert_ok(net_addr_pton(NET_AF_INET, PEER_ADDR, &peer), "invalid peer");
	zassert_ok(net_addr_pton(NET_AF_INET, WAN_GW, &gw), "invalid gateway");
	zassert_true(net_if_ipv4_addr_onlink(NULL, &gw),
		     "setup: %s must be on-link", WAN_GW);

	reset_sent();
	recv_udp(ppp_iface, &peer, &gw);

	zassert_true(wait_sent(), "the on-link datagram was not forwarded");
	zassert_equal_ptr(sent_iface, wan_iface,
			  "the on-link datagram left through the wrong interface");
	zassert_equal(sent_ttl, TEST_TTL - 1U, "the TTL was not decremented");
}

/* The DHCP bind installs exactly one default router, with the lease lifetime;
 * a renewal replaces it instead of stacking a second one.
 */
ZTEST(nat_route_forward, test_bind_installs_default_router_with_lease)
{
	struct net_in_addr gw = net_if_ipv4_get_gw(wan_iface);
	struct net_if_router *router;

	zassert_ok(net_addr_pton(NET_AF_INET, WAN_GW, &gw), "invalid gateway");
	zassert_ok(wifi_sta_router_install(wan_iface, &gw, TEST_LEASE_S),
		   "the bind function failed");

	router = net_if_ipv4_router_find_default(NULL, &gw);
	zassert_not_null(router, "no default router after the bind");
	zassert_equal_ptr(router->iface, wan_iface,
			  "the router is on the wrong interface");
	zassert_true(router->is_default, "the router is not default");
	zassert_false(router->is_infinite, "the lease lifetime was not applied");
	zassert_equal(router->lifetime, TEST_LEASE_S,
		      "wrong router lifetime (%u)", router->lifetime);

	/* A renewal binds again and must replace the entry, not stack a new one. */
	zassert_ok(wifi_sta_router_install(wan_iface, &gw, TEST_LEASE_S),
		   "the second bind failed");
	zassert_not_null(net_if_ipv4_router_find_default(NULL, &gw),
			 "the router is gone after the renewal");

	zassert_ok(wifi_sta_router_remove(wan_iface, &gw), "remove failed");
	zassert_is_null(net_if_ipv4_router_find_default(NULL, &gw),
			"the router was left behind");
}

/* A lease above 65535 s must clamp to 65535, never wrap to a small value.
 * A lease of UINT32_MAX is the DHCP "never expires" value and maps to the
 * API's lifetime 0 with is_infinite set.
 */
static void check_lease_lifetime(uint32_t lease_s, uint16_t want, bool infinite)
{
	struct net_in_addr gw;
	struct net_if_router *router;

	/* Red if the clamp is missing: the raw cast wraps to another value. */
	zassert_not_equal((uint16_t)lease_s, want,
			  "a %u s lease cannot show a missing clamp", lease_s);

	zassert_ok(net_addr_pton(NET_AF_INET, WAN_GW, &gw), "invalid gateway");
	zassert_ok(wifi_sta_router_install(wan_iface, &gw, lease_s),
		   "the bind failed for a %u s lease", lease_s);

	router = net_if_ipv4_router_find_default(NULL, &gw);
	zassert_not_null(router, "no router for a %u s lease", lease_s);
	zassert_equal(router->lifetime, want,
		      "a %u s lease gave lifetime %u", lease_s,
		      router->lifetime);
	zassert_equal(router->is_infinite, infinite,
		      "a %u s lease gave is_infinite %d", lease_s,
		      router->is_infinite);

	zassert_ok(wifi_sta_router_remove(wan_iface, &gw),
		   "remove failed for a %u s lease", lease_s);
}

ZTEST(nat_route_forward, test_lease_lifetime_is_clamped)
{
	check_lease_lifetime(65536U, UINT16_MAX, false);
	check_lease_lifetime(100000U, UINT16_MAX, false);
	check_lease_lifetime(UINT32_MAX, 0U, true);
}

/* A DHCP renewal binds again. The second bind must replace the entry, not
 * stack a second one: after one removal, no default router may remain. A
 * leftover duplicate would still answer net_if_ipv4_router_find_default().
 */
ZTEST(nat_route_forward, test_renewal_keeps_one_router)
{
	struct net_in_addr gw;
	struct net_if_router *router;

	zassert_ok(net_addr_pton(NET_AF_INET, WAN_GW, &gw), "invalid gateway");

	zassert_ok(wifi_sta_router_install(wan_iface, &gw, TEST_LEASE_S),
		   "the first bind failed");
	zassert_ok(wifi_sta_router_install(wan_iface, &gw, TEST_LEASE_S * 2U),
		   "the renewal failed");

	router = net_if_ipv4_router_find_default(NULL, &gw);
	zassert_not_null(router, "no router after the renewal");
	zassert_equal(router->lifetime, TEST_LEASE_S * 2U,
		      "the renewal did not update the lifetime (%u)",
		      router->lifetime);

	/* The link-down handler removes once. */
	zassert_ok(wifi_sta_router_remove(wan_iface, &gw),
		   "the link-down removal failed");
	zassert_is_null(net_if_ipv4_router_find_default(NULL, &gw),
			"a second router entry survived the renewal");
}

/* A packet to 192.168.11.x must not use the Wi-Fi default router. The peer
 * /32 route (as src/net/nat.c adds it) and the on-link PPP subnet come before
 * the default in net_route_ipv4_get_info(), so the frame stays on the PPP
 * interface even while the default router is installed and in use.
 */
ZTEST(nat_route_forward, test_ppp_lan_route_beats_the_wifi_default)
{
	struct net_in_addr peer;
	struct net_in_addr lan;
	struct net_in_addr off;
	struct net_in_addr gw;

	zassert_ok(net_addr_pton(NET_AF_INET, PEER_ADDR, &peer), "invalid peer");
	zassert_ok(net_addr_pton(NET_AF_INET, "192.168.11.50", &lan),
		   "invalid LAN address");
	zassert_ok(net_addr_pton(NET_AF_INET, OFF_LINK_DST, &off), "invalid dst");
	zassert_ok(net_addr_pton(NET_AF_INET, WAN_GW, &gw), "invalid gateway");

	zassert_ok(net_if_ipv4_route_add(ppp_iface, &peer, 32U, NULL,
					 UINT32_MAX),
		   "cannot add the PPP peer route");
	zassert_ok(wifi_sta_router_install(wan_iface, &gw, TEST_LEASE_S),
		   "the bind function failed");

	/* The peer's /32 route. */
	reset_sent();
	recv_udp(ppp_iface, &peer, &peer);
	zassert_true(wait_sent(), "the peer-route datagram was not forwarded");
	zassert_equal_ptr(sent_iface, ppp_iface,
			  "the peer route used the Wi-Fi interface");
	zassert_equal(sent_ttl, TEST_TTL - 1U, "the TTL was not decremented");

	/* The on-link PPP subnet, with no route entry. */
	reset_sent();
	recv_udp(ppp_iface, &peer, &lan);
	zassert_true(wait_sent(), "the on-link PPP datagram was not forwarded");
	zassert_equal_ptr(sent_iface, ppp_iface,
			  "the PPP LAN used the Wi-Fi interface");

	/* Control: the default router is present and serves off-link traffic. */
	reset_sent();
	recv_udp(ppp_iface, &peer, &off);
	zassert_true(wait_sent(), "the off-link datagram was not forwarded");

	zassert_ok(wifi_sta_router_remove(wan_iface, &gw), "remove failed");
}

/* ICMP control for the checksum harness: the echo request traverses the same
 * NAT rules, default router and capture path, so a broken checksum verifier
 * also fails here.
 */
ZTEST(nat_route_forward, test_icmp_echo_keeps_a_valid_checksum)
{
	struct net_in_addr peer;
	struct net_in_addr server;
	struct net_in_addr wan;
	struct net_in_addr gw;
	uint8_t frame[FRAME_MAX];
	uint8_t broken[FRAME_MAX];
	struct net_if *egress;
	size_t frame_len;
	bool forwarded;

	zassert_ok(net_addr_pton(NET_AF_INET, PEER_ADDR, &peer), "invalid peer");
	zassert_ok(net_addr_pton(NET_AF_INET, SERVER_ADDR, &server),
		   "invalid server");
	zassert_ok(net_addr_pton(NET_AF_INET, WAN_ADDR, &wan), "invalid WAN");
	zassert_ok(net_addr_pton(NET_AF_INET, WAN_GW, &gw), "invalid gateway");

	zassert_ok(nat_start(ppp_iface, wan_iface),
		   "the shipped NAT install failed");
	zassert_ok(wifi_sta_router_install(wan_iface, &gw, TEST_LEASE_S),
		   "the bind function failed");

	reset_sent();
	recv_icmp_echo(ppp_iface, &peer, &server);
	forwarded = wait_sent();
	egress = sent_iface;
	frame_len = sent_frame_len;
	memcpy(frame, sent_frame, sizeof(frame));

	(void)nat_stop();
	(void)wifi_sta_router_remove(wan_iface, &gw);

	zassert_true(forwarded, "the ICMP echo request was not forwarded");
	zassert_equal_ptr(egress, wan_iface,
			  "the ICMP echo request left through the wrong interface");
	zassert_true(frame_len >= NET_IPV4ICMPH_LEN,
		     "the captured ICMP frame is short (%zu bytes)", frame_len);
	zassert_mem_equal(((const struct net_ipv4_hdr *)frame)->src, wan.s4_addr,
			  NET_IPV4_ADDR_SIZE,
			  "NAT did not rewrite the source to %s", WAN_ADDR);
	zassert_true(ipv4_checksum_is_valid(frame, frame_len),
		     "the IPv4 header checksum is invalid after NAT");
	zassert_true(icmp_checksum_is_valid(frame, frame_len),
		     "the ICMP checksum is invalid after NAT");

	/* The verifier must reject a changed frame, or "valid" means nothing. */
	memcpy(broken, frame, sizeof(broken));
	broken[NET_IPV4H_LEN + 2U] ^= 0xFFU; /* ICMP checksum, high byte */
	zassert_false(icmp_checksum_is_valid(broken, frame_len),
		      "the ICMP verifier accepts a broken checksum");
}

/* NAT rewrites the TCP source address and must recompute the TCP checksum;
 * the address delta and the port delta both contribute to the pseudo-header
 * sum. A stale checksum makes the gateway drop the forwarded SYN.
 */
ZTEST(nat_route_forward, test_forwarded_tcp_syn_keeps_a_valid_checksum)
{
	struct net_in_addr peer;
	struct net_in_addr server;
	struct net_in_addr wan;
	struct net_in_addr gw;
	uint8_t frame[FRAME_MAX];
	uint8_t broken[FRAME_MAX];
	struct net_if *egress;
	size_t frame_len;
	bool forwarded;

	zassert_ok(net_addr_pton(NET_AF_INET, PEER_ADDR, &peer), "invalid peer");
	zassert_ok(net_addr_pton(NET_AF_INET, SERVER_ADDR, &server),
		   "invalid server");
	zassert_ok(net_addr_pton(NET_AF_INET, WAN_ADDR, &wan), "invalid WAN");
	zassert_ok(net_addr_pton(NET_AF_INET, WAN_GW, &gw), "invalid gateway");

	zassert_ok(nat_start(ppp_iface, wan_iface),
		   "the shipped NAT install failed");
	zassert_ok(wifi_sta_router_install(wan_iface, &gw, TEST_LEASE_S),
		   "the bind function failed");

	reset_sent();
	recv_tcp(ppp_iface, &peer, &server, TCP_SRC_PORT, SERVER_PORT,
		 TCP_FLAG_SYN);
	forwarded = wait_sent();
	egress = sent_iface;
	frame_len = sent_frame_len;
	memcpy(frame, sent_frame, sizeof(frame));

	(void)nat_stop();
	(void)wifi_sta_router_remove(wan_iface, &gw);

	zassert_true(forwarded,
		     "the TCP SYN was not forwarded to the WAN at all");
	zassert_equal_ptr(egress, wan_iface,
			  "the TCP SYN left through the wrong interface");
	zassert_true(frame_len >= NET_IPV4TCPH_LEN,
		     "the captured TCP frame is short (%zu bytes)", frame_len);
	zassert_equal(((const struct net_ipv4_hdr *)frame)->proto,
		      NET_IPPROTO_TCP, "the forwarded frame is not TCP");
	zassert_mem_equal(((const struct net_ipv4_hdr *)frame)->src, wan.s4_addr,
			  NET_IPV4_ADDR_SIZE,
			  "NAT did not rewrite the source to %s", WAN_ADDR);
	zassert_true(ipv4_checksum_is_valid(frame, frame_len),
		     "the IPv4 header checksum is invalid after NAT");
	zassert_true(tcp_checksum_is_valid(frame, frame_len),
		     "the TCP checksum is invalid after NAT: the gateway drops the "
		     "SYN (H1 in docs/08-test-plan.md, ipv4_nat.c:473-481)");

	/* The verifier must reject a changed frame, or "valid" means nothing. */
	memcpy(broken, frame, sizeof(broken));
	broken[NET_IPV4H_LEN + 16U] ^= 0xFFU; /* TCP checksum, high byte */
	zassert_false(tcp_checksum_is_valid(broken, frame_len),
		      "the TCP verifier accepts a broken checksum");
}

/* The host SYN fixture carries a real 60-byte TCP SYN to 1.1.1.1:443 with
 * TCP options and a valid checksum. The synthetic case above has no options.
 * This case feeds the fixture bytes unchanged through the shipped NAT install
 * function.
 */
ZTEST(nat_route_forward, test_captured_host_syn_is_translated)
{
	struct net_in_addr wan;
	struct net_in_addr gw;
	const struct net_ipv4_hdr *ip;
	const struct net_tcp_hdr *tcp;
	uint8_t frame[FRAME_MAX];
	struct net_if *egress;
	size_t frame_len;
	bool forwarded;

	zassert_true(ipv4_checksum_is_valid(host_syn_tcp443,
					    HOST_SYN_TCP443_LEN),
		     "the fixture's IPv4 checksum is invalid");
	zassert_true(tcp_checksum_is_valid(host_syn_tcp443,
					   HOST_SYN_TCP443_LEN),
		     "the fixture's TCP checksum is invalid");
	ip = (const struct net_ipv4_hdr *)host_syn_tcp443;
	tcp = (const struct net_tcp_hdr *)(host_syn_tcp443 + NET_IPV4H_LEN);
	zassert_equal(ip->proto, NET_IPPROTO_TCP, "the fixture is not TCP");
	zassert_equal(net_ntohs(tcp->dst_port), SERVER_PORT,
		      "the fixture is not for port %u", SERVER_PORT);

	zassert_ok(net_addr_pton(NET_AF_INET, WAN_ADDR, &wan), "invalid WAN");
	zassert_ok(net_addr_pton(NET_AF_INET, WAN_GW, &gw), "invalid gateway");

	zassert_ok(nat_start(ppp_iface, wan_iface),
		   "the shipped NAT install failed");
	zassert_ok(wifi_sta_router_install(wan_iface, &gw, TEST_LEASE_S),
		   "the bind function failed");

	reset_sent();
	recv_raw(ppp_iface, host_syn_tcp443, HOST_SYN_TCP443_LEN);
	forwarded = wait_sent();
	egress = sent_iface;
	frame_len = sent_frame_len;
	memcpy(frame, sent_frame, sizeof(frame));

	(void)nat_stop();
	(void)wifi_sta_router_remove(wan_iface, &gw);

	zassert_true(forwarded, "the captured host SYN was not forwarded");
	zassert_equal_ptr(egress, wan_iface,
			  "the captured SYN left through the wrong interface");
	zassert_true(frame_len >= NET_IPV4TCPH_LEN,
		     "the captured frame is short (%zu bytes)", frame_len);
	ip = (const struct net_ipv4_hdr *)frame;
	zassert_mem_equal(ip->src, wan.s4_addr, NET_IPV4_ADDR_SIZE,
			  "NAT did not rewrite the source to %s", WAN_ADDR);
	zassert_true(ipv4_checksum_is_valid(frame, frame_len),
		     "the IPv4 header checksum is invalid after NAT");
	zassert_true(tcp_checksum_is_valid(frame, frame_len),
		     "the TCP checksum is invalid after NAT: the gateway drops the "
		     "captured SYN");
}

/* NAT must translate the reply back to the PPP peer: a reply sent to the
 * external port the SYN left with, from 1.1.1.1:443, must reach the peer's
 * original port. A missed reply mapping makes the host time out.
 */
ZTEST(nat_route_forward, test_forwarded_tcp_reply_reaches_the_peer)
{
	struct net_in_addr peer;
	struct net_in_addr server;
	struct net_in_addr wan;
	struct net_in_addr gw;
	const struct net_ipv4_hdr *ip;
	const struct net_tcp_hdr *tcp;
	uint8_t frame[FRAME_MAX];
	struct net_if *egress;
	size_t frame_len;
	uint16_t ext_port = 0U;
	bool syn_sent;
	bool reply_sent;

	zassert_ok(net_addr_pton(NET_AF_INET, PEER_ADDR, &peer), "invalid peer");
	zassert_ok(net_addr_pton(NET_AF_INET, SERVER_ADDR, &server),
		   "invalid server");
	zassert_ok(net_addr_pton(NET_AF_INET, WAN_ADDR, &wan), "invalid WAN");
	zassert_ok(net_addr_pton(NET_AF_INET, WAN_GW, &gw), "invalid gateway");

	zassert_ok(nat_start(ppp_iface, wan_iface),
		   "the shipped NAT install failed");
	zassert_ok(wifi_sta_router_install(wan_iface, &gw, TEST_LEASE_S),
		   "the bind function failed");

	reset_sent();
	recv_tcp(ppp_iface, &peer, &server, TCP_SRC_PORT, SERVER_PORT,
		 TCP_FLAG_SYN);
	syn_sent = wait_sent();
	if (syn_sent && sent_frame_len >= NET_IPV4TCPH_LEN) {
		ext_port = ((const struct net_tcp_hdr *)
			     (sent_frame + NET_IPV4H_LEN))->src_port;
	}

	reset_sent();
	if (syn_sent && ext_port != 0U) {
		recv_tcp(wan_iface, &server, &wan, SERVER_PORT,
			 net_ntohs(ext_port), TCP_FLAG_SYN | TCP_FLAG_ACK);
	}
	reply_sent = syn_sent && ext_port != 0U && wait_sent();
	egress = sent_iface;
	frame_len = sent_frame_len;
	memcpy(frame, sent_frame, sizeof(frame));

	(void)nat_stop();
	(void)wifi_sta_router_remove(wan_iface, &gw);

	zassert_true(syn_sent, "the TCP SYN was not forwarded, so no reply exists");
	zassert_true(reply_sent,
		     "the SYN-ACK from %s:%u to the NAT port was not sent back to "
		     "the PPP peer (H2 in docs/08-test-plan.md)",
		     SERVER_ADDR, SERVER_PORT);
	zassert_equal_ptr(egress, ppp_iface,
			  "the SYN-ACK left through the wrong interface");

	ip = (const struct net_ipv4_hdr *)frame;
	tcp = (const struct net_tcp_hdr *)(frame + NET_IPV4H_LEN);
	zassert_true(frame_len >= NET_IPV4TCPH_LEN,
		     "the captured reply frame is short (%zu bytes)", frame_len);
	zassert_mem_equal(ip->dst, peer.s4_addr, NET_IPV4_ADDR_SIZE,
			  "the reply did not reach %s", PEER_ADDR);
	zassert_equal(net_ntohs(tcp->dst_port), TCP_SRC_PORT,
		      "the reply port was not translated back (%u)",
		      net_ntohs(tcp->dst_port));
	zassert_true(tcp_checksum_is_valid(frame, frame_len),
		     "the reply TCP checksum is invalid after DNAT");
}

/* Control for the NAT drop hook. This reply is translated (DNAT) and egresses
 * PPP toward the peer, a host on the peer's own subnet. The hook keeps it:
 * only untranslated PPP-egress packets are dropped.
 */
ZTEST(nat_route_forward, test_nat_hook_keeps_the_translated_reply)
{
	struct net_in_addr peer;
	struct net_in_addr server;
	struct net_in_addr wan;
	struct net_in_addr gw;
	struct net_if *egress;
	uint16_t ext_port = 0U;
	bool syn_sent;
	bool reply_sent;

	zassert_ok(net_addr_pton(NET_AF_INET, PEER_ADDR, &peer), "invalid peer");
	zassert_ok(net_addr_pton(NET_AF_INET, SERVER_ADDR, &server),
		   "invalid server");
	zassert_ok(net_addr_pton(NET_AF_INET, WAN_ADDR, &wan), "invalid WAN");
	zassert_ok(net_addr_pton(NET_AF_INET, WAN_GW, &gw), "invalid gateway");

	zassert_ok(nat_start(ppp_iface, wan_iface),
		   "the shipped NAT install failed");
	zassert_ok(wifi_sta_router_install(wan_iface, &gw, TEST_LEASE_S),
		   "the bind function failed");

	reset_sent();
	recv_tcp(ppp_iface, &peer, &server, REPLY_CTRL_SRC_PORT, SERVER_PORT,
		 TCP_FLAG_SYN);
	syn_sent = wait_sent();
	if (syn_sent && sent_frame_len >= NET_IPV4TCPH_LEN) {
		ext_port = ((const struct net_tcp_hdr *)
			    (sent_frame + NET_IPV4H_LEN))->src_port;
	}

	reset_sent();
	if (syn_sent && ext_port != 0U) {
		recv_tcp(wan_iface, &server, &wan, SERVER_PORT,
			 net_ntohs(ext_port), TCP_FLAG_SYN | TCP_FLAG_ACK);
	}
	reply_sent = syn_sent && ext_port != 0U && wait_sent();
	egress = sent_iface;

	(void)nat_stop();
	(void)wifi_sta_router_remove(wan_iface, &gw);

	zassert_true(syn_sent, "the translated SYN was not forwarded");
	zassert_true(reply_sent,
		     "the translated reply to the peer was dropped: the hook "
		     "must keep DNAT replies that egress PPP");
	zassert_equal_ptr(egress, ppp_iface,
			  "the translated reply left through the wrong interface");
	zassert_mem_equal(sent_dst.s4_addr, peer.s4_addr, NET_IPV4_ADDR_SIZE,
			  "the translated reply did not reach %s", PEER_ADDR);
}

/* A protocol outside the TCP, UDP and ICMP NAT rules must be dropped. The
 * default router match keeps the ingress interface in place, so without the
 * src/net/nat.c send filter the packet would loop back out the PPP side to the
 * peer.
 */
ZTEST(nat_route_forward, test_gre_from_the_peer_does_not_loop_back)
{
	struct net_in_addr peer;
	struct net_in_addr off;
	struct net_in_addr gw;
	struct net_if *egress;
	bool sent;

	zassert_ok(net_addr_pton(NET_AF_INET, PEER_ADDR, &peer), "invalid peer");
	zassert_ok(net_addr_pton(NET_AF_INET, OFF_LINK_DST, &off), "invalid dst");
	zassert_ok(net_addr_pton(NET_AF_INET, WAN_GW, &gw), "invalid gateway");

	zassert_ok(nat_start(ppp_iface, wan_iface),
		   "the shipped NAT install failed");
	zassert_ok(wifi_sta_router_install(wan_iface, &gw, TEST_LEASE_S),
		   "the bind function failed");

	reset_sent();
	recv_gre(ppp_iface, &peer, &off);
	sent = wait_sent();
	egress = sent_iface;

	(void)nat_stop();
	(void)wifi_sta_router_remove(wan_iface, &gw);

	zassert_false(sent && egress == ppp_iface,
		      "the GRE packet from the peer left through the PPP interface "
		      "again (egress %p): the default router keeps the ingress "
		      "interface (ipv4.c:282-284, route_ipv4.c:184-185)",
		      egress);
}

/* The send filter logs the post-NAT tuple so the device trace shows forwarded
 * flows. The NAT hook runs on receive, so a forwarded packet already carries
 * the external source and the translated port when it reaches the send
 * filter. This case captures the log backend text and asserts that tuple
 * line.
 *
 * The forwarding decision does not change: the same frame reaches the WAN
 * with the NAT source and valid checksums, matching the contract of
 * test_forwarded_tcp_syn_keeps_a_valid_checksum above.
 */
ZTEST(nat_route_forward, test_send_filter_logs_the_translated_flow)
{
	struct net_in_addr peer;
	struct net_in_addr server;
	struct net_in_addr wan;
	struct net_in_addr gw;
	const struct net_ipv4_hdr *ip;
	const struct net_tcp_hdr *tcp;
	const char *captured;
	char expected[96];
	size_t frame_len;
	uint16_t ext_port;
	bool sent;

	zassert_ok(net_addr_pton(NET_AF_INET, PEER_ADDR, &peer), "invalid peer");
	zassert_ok(net_addr_pton(NET_AF_INET, SERVER_ADDR, &server),
		   "invalid server");
	zassert_ok(net_addr_pton(NET_AF_INET, WAN_ADDR, &wan), "invalid WAN");
	zassert_ok(net_addr_pton(NET_AF_INET, WAN_GW, &gw), "invalid gateway");

	zassert_ok(nat_start(ppp_iface, wan_iface),
		   "the shipped NAT install failed");
	zassert_ok(wifi_sta_router_install(wan_iface, &gw, TEST_LEASE_S),
		   "the bind function failed");

	reset_sent();
	log_capture_reset();
	recv_tcp(ppp_iface, &peer, &server, TCP_SRC_PORT, SERVER_PORT,
		 TCP_FLAG_SYN);
	sent = wait_sent();
	captured = log_capture_stop();
	frame_len = sent_frame_len;

	(void)nat_stop();
	(void)wifi_sta_router_remove(wan_iface, &gw);

	zassert_true(sent, "the forwarded SYN did not reach the WAN driver");
	zassert_equal_ptr(sent_iface, wan_iface,
			  "the forwarded SYN left through the wrong interface");
	zassert_true(frame_len >= NET_IPV4TCPH_LEN,
		     "the captured TCP frame is short (%zu bytes)", frame_len);
	ip = (const struct net_ipv4_hdr *)sent_frame;
	zassert_mem_equal(ip->src, wan.s4_addr, NET_IPV4_ADDR_SIZE,
			  "NAT did not rewrite the source to %s", WAN_ADDR);
	zassert_true(ipv4_checksum_is_valid(sent_frame, frame_len),
		     "the translated IPv4 checksum is invalid");
	zassert_true(tcp_checksum_is_valid(sent_frame, frame_len),
		     "the translated TCP checksum is invalid");

	tcp = (const struct net_tcp_hdr *)(sent_frame + NET_IPV4H_LEN);
	ext_port = net_ntohs(tcp->src_port);
	zassert_true(ext_port != 0U, "the translated source port is zero");

	zassert_not_null(strstr(captured, "send-filter "),
			 "the send filter printed no post-NAT tuple at all: "
			 "the device log cannot show the translated flow "
			 "(docs/08-test-plan.md, step b); captured "
			 "\"%s\"", captured);

	(void)snprintf(expected, sizeof(expected), "send-filter %s:%u -> %s:%u",
		       WAN_ADDR, ext_port, SERVER_ADDR, SERVER_PORT);
	zassert_not_null(strstr(captured, expected),
			 "the send filter did not log \"%s\" for the forwarded "
			 "SYN (docs/08-test-plan.md, step b); "
			 "captured \"%s\"", expected, captured);
	zassert_true(strstr(captured,
			    "drop untranslated forward back out PPP") == NULL,
		     "the drop line appeared for a translated flow that egresses "
		     "the WAN; it must be ppp-only; captured \"%s\"", captured);
}

/* The send filter decides the drop and prints its drop line only for a packet
 * that egresses the PPP interface. A GRE packet has no matching NAT rule, so
 * it stays untranslated, the default router keeps the PPP ingress, and the
 * send filter drops it. The tuple line is for TCP/UDP only, so this packet
 * produces no tuple line.
 *
 * net_if_try_queue_tx() calls net_pkt_filter_send_ok() on every L2 send: the
 * context path in net_if_try_send_data_err(), the TX queue thread and the GSO
 * segment path. Wi-Fi egress is included, so no Wi-Fi packet is missing from
 * the log. net_if_tx() runs after the filter.
 */
ZTEST(nat_route_forward, test_send_filter_drop_logs_only_on_ppp_egress)
{
	struct net_in_addr peer;
	struct net_in_addr off;
	struct net_in_addr gw;
	const char *captured;
	bool sent;

	zassert_ok(net_addr_pton(NET_AF_INET, PEER_ADDR, &peer), "invalid peer");
	zassert_ok(net_addr_pton(NET_AF_INET, OFF_LINK_DST, &off), "invalid dst");
	zassert_ok(net_addr_pton(NET_AF_INET, WAN_GW, &gw), "invalid gateway");

	zassert_ok(nat_start(ppp_iface, wan_iface),
		   "the shipped NAT install failed");
	zassert_ok(wifi_sta_router_install(wan_iface, &gw, TEST_LEASE_S),
		   "the bind function failed");

	reset_sent();
	log_capture_reset();
	recv_gre(ppp_iface, &peer, &off);
	sent = wait_sent();
	captured = log_capture_stop();

	(void)nat_stop();
	(void)wifi_sta_router_remove(wan_iface, &gw);

	zassert_false(sent,
		      "the untranslated forward left the stack instead of being "
		      "dropped by the send filter");
	zassert_not_null(strstr(captured,
				"drop untranslated forward back out PPP"),
			 "the send filter dropped the packet but printed no drop "
			 "line; captured \"%s\"", captured);
	zassert_true(strstr(captured, "send-filter ") == NULL,
		     "a non-TCP/UDP packet produced the tuple line; captured "
		     "\"%s\"", captured);
}

/* A locally originated DHCP DISCOVER, `send-filter 0.0.0.0:68 ->
 * 255.255.255.255:67`, is not forwarded and therefore not a NAT translation;
 * it must not appear in the send-filter log. The log line covers forwarded
 * flows, not every IPv4 send.
 */
static struct net_pkt *local_udp_pkt(uint16_t src_port, uint16_t dst_port)
{
	struct net_ipv4_hdr *ip;
	struct net_udp_hdr *udp;
	struct net_pkt *pkt;

	pkt = net_pkt_alloc_with_buffer(wan_iface,
					sizeof(*ip) + sizeof(*udp),
					NET_AF_INET, NET_IPPROTO_UDP, K_NO_WAIT);
	zassert_not_null(pkt, "cannot allocate the local frame");

	ip = (struct net_ipv4_hdr *)net_buf_add(pkt->buffer, sizeof(*ip));
	memset(ip, 0, sizeof(*ip));
	ip->vhl = 0x45;
	ip->ttl = TEST_TTL;
	ip->proto = NET_IPPROTO_UDP;
	ip->len = net_htons(sizeof(*ip) + sizeof(*udp));
	memset(ip->src, 0, NET_IPV4_ADDR_SIZE);
	memset(ip->dst, 0xff, NET_IPV4_ADDR_SIZE);
	ip->chksum = ipv4_header_checksum(ip);

	udp = (struct net_udp_hdr *)net_buf_add(pkt->buffer, sizeof(*udp));
	memset(udp, 0, sizeof(*udp));
	udp->src_port = net_htons(src_port);
	udp->dst_port = net_htons(dst_port);
	udp->len = net_htons(sizeof(*udp));

	return pkt;
}

ZTEST(nat_route_forward, test_send_filter_ignores_local_udp)
{
	struct net_pkt *pkt;
	const char *captured;

	zassert_ok(nat_start(ppp_iface, wan_iface),
		   "the shipped NAT install failed");

	pkt = local_udp_pkt(68U, 67U);
	zassert_false(net_pkt_forwarding(pkt),
		      "setup: a locally originated datagram is not forwarded");

	log_capture_reset();
	zassert_true(net_pkt_filter_send_ok(pkt),
		     "the send filter dropped the device's own DHCP datagram");
	captured = log_capture_stop();
	zassert_true(strstr(captured, "send-filter ") == NULL,
		     "the send filter logged a local DHCP datagram; only "
		     "forwarded packets may be logged; captured \"%s\"",
		     captured);

	/* Control: the same packet, marked forwarded, must print the tuple,
	 * so the absence above is the forwarding gate and not a dead filter.
	 */
	net_pkt_set_forwarding(pkt, true);
	log_capture_reset();
	zassert_true(net_pkt_filter_send_ok(pkt),
		     "the send filter dropped a forwarded datagram on the WAN");
	captured = log_capture_stop();
	zassert_not_null(strstr(captured,
				"send-filter 0.0.0.0:68 -> 255.255.255.255:67"),
			 "the forwarded control packet printed no tuple line; "
			 "captured \"%s\"", captured);

	net_pkt_unref(pkt);
	(void)nat_stop();
}

/* Control for the conntrack-full case: a forwarded SYN that obtains an entry
 * must reach the WAN with the NAT source 10.13.37.2. This case runs before the
 * table-filling case so the table is not full when it runs.
 */
ZTEST(nat_route_forward, test_syn_with_conntrack_slot_reaches_wan)
{
	struct net_in_addr peer;
	struct net_in_addr server;
	struct net_in_addr wan;
	struct net_in_addr gw;
	struct net_if *egress;
	bool sent;

	zassert_ok(net_addr_pton(NET_AF_INET, PEER_ADDR, &peer), "invalid peer");
	zassert_ok(net_addr_pton(NET_AF_INET, SERVER_ADDR, &server),
		   "invalid server");
	zassert_ok(net_addr_pton(NET_AF_INET, WAN_ADDR, &wan), "invalid WAN");
	zassert_ok(net_addr_pton(NET_AF_INET, WAN_GW, &gw), "invalid gateway");

	zassert_ok(nat_start(ppp_iface, wan_iface),
		   "the shipped NAT install failed");
	zassert_ok(wifi_sta_router_install(wan_iface, &gw, TEST_LEASE_S),
		   "the bind function failed");

	reset_sent();
	recv_tcp(ppp_iface, &peer, &server, CONTROL_SRC_PORT, SERVER_PORT,
		 TCP_FLAG_SYN);
	sent = wait_sent();
	egress = sent_iface;

	(void)nat_stop();
	(void)wifi_sta_router_remove(wan_iface, &gw);

	zassert_true(sent, "the forwarded SYN was not sent at all");
	zassert_equal_ptr(egress, wan_iface,
			  "the SYN with a free conntrack slot left through "
			  "the wrong interface");
	zassert_mem_equal(sent_src.s4_addr, wan.s4_addr, NET_IPV4_ADDR_SIZE,
			  "NAT did not rewrite the source to %s", WAN_ADDR);
}

/* The conntrack table holds CONFIG_NET_IPV4_CONN_TRACK_MAX_NUM entries. When
 * it is full, NAT gives up and takes no_match; do_snat() never sets the egress,
 * so the forwarder keeps the PPP ingress. The src/net/nat.c send filter drops
 * that untranslated forward, so the SYN never leaves PPP. A forwarded SYN must
 * never leave the PPP interface untranslated.
 */
ZTEST(nat_route_forward, test_syn_with_full_conntrack_does_not_leave_ppp)
{
	struct net_in_addr peer;
	struct net_in_addr server;
	struct net_in_addr gw;
	struct net_if *egress;
	bool sent;
	unsigned int i;

	zassert_ok(net_addr_pton(NET_AF_INET, PEER_ADDR, &peer), "invalid peer");
	zassert_ok(net_addr_pton(NET_AF_INET, SERVER_ADDR, &server),
		   "invalid server");
	zassert_ok(net_addr_pton(NET_AF_INET, WAN_GW, &gw), "invalid gateway");

	zassert_ok(nat_start(ppp_iface, wan_iface),
		   "the shipped NAT install failed");
	zassert_ok(wifi_sta_router_install(wan_iface, &gw, TEST_LEASE_S),
		   "the bind function failed");

	/* Occupy every slot with a distinct flow. Some may loop if earlier
	 * cases still hold entries; either way each injection sends one frame
	 * and the table is full afterwards.
	 */
	for (i = 0U; i < CONFIG_NET_IPV4_CONN_TRACK_MAX_NUM; i++) {
		recv_tcp(ppp_iface, &peer, &server, FILL_PORT_BASE + i,
			 SERVER_PORT, TCP_FLAG_SYN);
		(void)wait_sent();
	}

	/* One more distinct flow: no slot is free. */
	reset_sent();
	recv_tcp(ppp_iface, &peer, &server, FILL_PORT_BASE + i, SERVER_PORT,
		 TCP_FLAG_SYN);
	sent = wait_sent();
	egress = sent_iface;

	(void)nat_stop();
	(void)wifi_sta_router_remove(wan_iface, &gw);

	zassert_false(sent && egress == ppp_iface,
		      "a forwarded TCP SYN with a full conntrack table left "
		      "through the PPP interface again (egress %p): NAT skipped "
		      "do_snat() and the default router kept the ingress "
		      "interface (docs/08-test-plan.md)",
		      egress);
}

/* The NAT path must support a peak concurrency of 11 flows toward
 * 1.1.1.1:443, more than the upstream default conntrack pool of 10. With ten
 * earlier flows holding every slot, conn_track_create() finds no
 * CONN_TRACK_UNUSED entry and returns NULL; ipv4_nat_process() takes no_match
 * without do_snat(), and the untranslated SYN is dropped by the src/net/nat.c
 * send hook.
 *
 * prj.conf sizes the pool to 32. The eleventh flow must therefore be
 * translated and leave through the WAN with the NAT source 10.13.37.2. This
 * case fails if the pool shrinks back to 10.
 */
ZTEST(nat_route_forward, test_untranslated_syn_past_the_conn_track_pool_is_translated)
{
	struct net_in_addr peer;
	struct net_in_addr server;
	struct net_in_addr wan;
	struct net_in_addr gw;
	struct net_if *egress;
	bool sent;
	unsigned int i;

	zassert_ok(net_addr_pton(NET_AF_INET, PEER_ADDR, &peer), "invalid peer");
	zassert_ok(net_addr_pton(NET_AF_INET, SERVER_ADDR, &server),
		   "invalid server");
	zassert_ok(net_addr_pton(NET_AF_INET, WAN_ADDR, &wan), "invalid WAN");
	zassert_ok(net_addr_pton(NET_AF_INET, WAN_GW, &gw), "invalid gateway");

	zassert_ok(nat_start(ppp_iface, wan_iface),
		   "the shipped NAT install failed");
	zassert_ok(wifi_sta_router_install(wan_iface, &gw, TEST_LEASE_S),
		   "the bind function failed");

	/* nat_stop() removes rules only and does not clear conntrack entries,
	 * and unreplied entries expire on the 5 s timeout; the first packet below
	 * frees expired entries lazily. Wait it out so the ten flows below are the
	 * only entries in the pool.
	 */
	k_sleep(K_MSEC(5500));

	/* The first ten of the eleven concurrent flows. */
	for (i = 0U; i < OWNER_PEAK_FLOWS - 1U; i++) {
		recv_tcp(ppp_iface, &peer, &server, POOL_PORT_BASE + i,
			 SERVER_PORT, TCP_FLAG_SYN);
		zassert_true(wait_sent(), "flow %u of %u was not translated",
			     i + 1U, OWNER_PEAK_FLOWS);
	}

	/* The eleventh flow must find a free slot. */
	reset_sent();
	recv_tcp(ppp_iface, &peer, &server, POOL_PORT_BASE + i, SERVER_PORT,
		 TCP_FLAG_SYN);
	sent = wait_sent();
	egress = sent_iface;

	(void)nat_stop();
	(void)wifi_sta_router_remove(wan_iface, &gw);

	zassert_true(sent,
		     "flow %u (the owner peak) was not translated or was dropped: "
		     "conn_track_create() failed with a %d-entry pool "
		     "(docs/08-test-plan.md)",
		     OWNER_PEAK_FLOWS, CONFIG_NET_IPV4_CONN_TRACK_MAX_NUM);
	zassert_equal_ptr(egress, wan_iface,
			  "flow %u left through the wrong interface (egress %p): "
			  "it was not translated", OWNER_PEAK_FLOWS, egress);
	zassert_mem_equal(sent_src.s4_addr, wan.s4_addr, NET_IPV4_ADDR_SIZE,
			  "flow %u was sent with source %u.%u.%u.%u, not the NAT "
			  "source %s", OWNER_PEAK_FLOWS,
			  sent_src.s4_addr[0], sent_src.s4_addr[1],
			  sent_src.s4_addr[2], sent_src.s4_addr[3], WAN_ADDR);
}

/* A TCP flow to 1.1.1.1:443 must not block a second flow to the same
 * destination: a second peer port must get its own translated external port,
 * and a reply to each translated port must match back to its own peer port.
 * The outbound and reply lookups both include the TCP ports, and a second
 * internal port gets its own free external port. This case feeds two SYNs from
 * distinct peer ports to the same server and a SYN-ACK back to each translated
 * port.
 */
ZTEST(nat_route_forward, test_second_tcp_flow_to_the_same_server)
{
	struct net_in_addr peer;
	struct net_in_addr server;
	struct net_in_addr wan;
	struct net_in_addr gw;
	struct net_if *egress_a;
	struct net_if *egress_b;
	struct net_if *egress_reply_a;
	struct net_if *egress_reply_b;
	const struct net_ipv4_hdr *ip;
	const struct net_tcp_hdr *tcp;
	uint8_t frame_a[FRAME_MAX];
	uint8_t frame_b[FRAME_MAX];
	uint8_t reply_a[FRAME_MAX];
	uint8_t reply_b[FRAME_MAX];
	size_t len_a;
	size_t len_b;
	size_t len_reply_a;
	size_t len_reply_b;
	uint16_t ext_a;
	uint16_t ext_b;
	bool sent_a;
	bool sent_b;
	bool got_reply_a;
	bool got_reply_b;

	zassert_ok(net_addr_pton(NET_AF_INET, PEER_ADDR, &peer), "invalid peer");
	zassert_ok(net_addr_pton(NET_AF_INET, SERVER_ADDR, &server),
		   "invalid server");
	zassert_ok(net_addr_pton(NET_AF_INET, WAN_ADDR, &wan), "invalid WAN");
	zassert_ok(net_addr_pton(NET_AF_INET, WAN_GW, &gw), "invalid gateway");

	zassert_ok(nat_start(ppp_iface, wan_iface),
		   "the shipped NAT install failed");
	zassert_ok(wifi_sta_router_install(wan_iface, &gw, TEST_LEASE_S),
		   "the bind function failed");

	/* First flow: 192.168.11.2:40000 -> 1.1.1.1:443. */
	reset_sent();
	recv_tcp(ppp_iface, &peer, &server, PEER_PORT, SERVER_PORT,
		 TCP_FLAG_SYN);
	sent_a = wait_sent();
	egress_a = sent_iface;
	len_a = sent_frame_len;
	memcpy(frame_a, sent_frame, sizeof(frame_a));
	ext_a = len_a >= NET_IPV4TCPH_LEN ?
		((const struct net_tcp_hdr *)(frame_a + NET_IPV4H_LEN))->src_port :
		0U;

	/* Second flow: 192.168.11.2:40001 -> 1.1.1.1:443. */
	reset_sent();
	recv_tcp(ppp_iface, &peer, &server, PEER_PORT + 1U, SERVER_PORT,
		 TCP_FLAG_SYN);
	sent_b = wait_sent();
	egress_b = sent_iface;
	len_b = sent_frame_len;
	memcpy(frame_b, sent_frame, sizeof(frame_b));
	ext_b = len_b >= NET_IPV4TCPH_LEN ?
		((const struct net_tcp_hdr *)(frame_b + NET_IPV4H_LEN))->src_port :
		0U;

	/* SYN-ACK to the first translated port. */
	reset_sent();
	got_reply_a = false;
	egress_reply_a = NULL;
	len_reply_a = 0U;
	if (sent_a && ext_a != 0U) {
		recv_tcp(wan_iface, &server, &wan, SERVER_PORT,
			 net_ntohs(ext_a), TCP_FLAG_SYN | TCP_FLAG_ACK);
		got_reply_a = wait_sent();
		egress_reply_a = sent_iface;
		len_reply_a = sent_frame_len;
		memcpy(reply_a, sent_frame, sizeof(reply_a));
	}

	/* SYN-ACK to the second translated port. */
	reset_sent();
	got_reply_b = false;
	egress_reply_b = NULL;
	len_reply_b = 0U;
	if (sent_b && ext_b != 0U) {
		recv_tcp(wan_iface, &server, &wan, SERVER_PORT,
			 net_ntohs(ext_b), TCP_FLAG_SYN | TCP_FLAG_ACK);
		got_reply_b = wait_sent();
		egress_reply_b = sent_iface;
		len_reply_b = sent_frame_len;
		memcpy(reply_b, sent_frame, sizeof(reply_b));
	}

	(void)nat_stop();
	(void)wifi_sta_router_remove(wan_iface, &gw);

	/* Both SYNs are translated onto the WAN with the NAT source. */
	zassert_true(sent_a, "the first TCP SYN was not forwarded to the WAN");
	zassert_true(sent_b,
		     "the second TCP SYN to the same server was not forwarded "
		     "with a first conntrack entry present "
		     "(docs/08-test-plan.md)");
	zassert_equal_ptr(egress_a, wan_iface,
			  "the first SYN left through the wrong interface");
	zassert_equal_ptr(egress_b, wan_iface,
			  "the second SYN left through the wrong interface: it "
			  "was not translated (docs/08-test-plan.md)");
	zassert_true(len_a >= NET_IPV4TCPH_LEN,
		     "the first translated frame is short (%zu bytes)", len_a);
	zassert_true(len_b >= NET_IPV4TCPH_LEN,
		     "the second translated frame is short (%zu bytes)", len_b);
	zassert_mem_equal(((const struct net_ipv4_hdr *)frame_a)->src,
			  wan.s4_addr, NET_IPV4_ADDR_SIZE,
			  "NAT did not rewrite the first source to %s", WAN_ADDR);
	zassert_mem_equal(((const struct net_ipv4_hdr *)frame_b)->src,
			  wan.s4_addr, NET_IPV4_ADDR_SIZE,
			  "NAT did not rewrite the second source to %s", WAN_ADDR);
	zassert_true(ipv4_checksum_is_valid(frame_a, len_a),
		     "the first translated IPv4 checksum is invalid");
	zassert_true(ipv4_checksum_is_valid(frame_b, len_b),
		     "the second translated IPv4 checksum is invalid");
	zassert_true(tcp_checksum_is_valid(frame_a, len_a),
		     "the first translated TCP checksum is invalid");
	zassert_true(tcp_checksum_is_valid(frame_b, len_b),
		     "the second translated TCP checksum is invalid");
	zassert_not_equal(ext_a, ext_b,
			  "both flows were translated to the same source port "
			  "(%u): the reply cannot be demultiplexed "
			  "(docs/08-test-plan.md)",
			  net_ntohs(ext_a));

	/* Each reply goes back to the peer on its own original port. */
	zassert_true(got_reply_a,
		     "the SYN-ACK to the first translated port did not reach the "
		     "PPP side");
	zassert_true(got_reply_b,
		     "the SYN-ACK to the second translated port did not reach the "
		     "PPP side: the second reply was not matched "
		     "(docs/08-test-plan.md)");
	zassert_equal_ptr(egress_reply_a, ppp_iface,
			  "the first reply left through the wrong interface");
	zassert_equal_ptr(egress_reply_b, ppp_iface,
			  "the second reply left through the wrong interface");
	zassert_true(len_reply_a >= NET_IPV4TCPH_LEN,
		     "the first reply frame is short (%zu bytes)", len_reply_a);
	zassert_true(len_reply_b >= NET_IPV4TCPH_LEN,
		     "the second reply frame is short (%zu bytes)", len_reply_b);

	ip = (const struct net_ipv4_hdr *)reply_a;
	tcp = (const struct net_tcp_hdr *)(reply_a + NET_IPV4H_LEN);
	zassert_mem_equal(ip->dst, peer.s4_addr, NET_IPV4_ADDR_SIZE,
			  "the first reply did not reach %s", PEER_ADDR);
	zassert_equal(net_ntohs(tcp->dst_port), PEER_PORT,
		      "the first reply port was not translated back (%u)",
		      net_ntohs(tcp->dst_port));
	zassert_true(tcp_checksum_is_valid(reply_a, len_reply_a),
		     "the first reply TCP checksum is invalid after DNAT");

	ip = (const struct net_ipv4_hdr *)reply_b;
	tcp = (const struct net_tcp_hdr *)(reply_b + NET_IPV4H_LEN);
	zassert_mem_equal(ip->dst, peer.s4_addr, NET_IPV4_ADDR_SIZE,
			  "the second reply did not reach %s", PEER_ADDR);
	zassert_equal(net_ntohs(tcp->dst_port), PEER_PORT + 1U,
		      "the second reply went to port %u, not the original %u: "
		      "the translated port was not matched back "
		      "(docs/08-test-plan.md)",
		      net_ntohs(tcp->dst_port), PEER_PORT + 1U);
	zassert_true(tcp_checksum_is_valid(reply_b, len_reply_b),
		     "the second reply TCP checksum is invalid after DNAT");
}

/* The first flow completes a TCP handshake, retransmissions keep the
 * mapping, and a later flow to the same server still gets its own external
 * port and its SYN-ACK returns to the peer.
 */
ZTEST(nat_route_forward,
      test_completed_first_flow_then_second_flow_and_retransmits)
{
	struct net_in_addr peer;
	struct net_in_addr server;
	struct net_in_addr wan;
	struct net_in_addr gw;
	uint8_t frame[FRAME_MAX];
	size_t len;
	struct net_if *egress;
	const struct net_ipv4_hdr *ip;
	const struct net_tcp_hdr *tcp;
	const uint16_t first_port = 60000U;
	const uint16_t second_port = 60001U;
	uint16_t ext_first;
	uint16_t ext_second;
	bool sent;

	zassert_ok(net_addr_pton(NET_AF_INET, PEER_ADDR, &peer), "invalid peer");
	zassert_ok(net_addr_pton(NET_AF_INET, SERVER_ADDR, &server),
		   "invalid server");
	zassert_ok(net_addr_pton(NET_AF_INET, WAN_ADDR, &wan), "invalid WAN");
	zassert_ok(net_addr_pton(NET_AF_INET, WAN_GW, &gw), "invalid gateway");

	zassert_ok(nat_start(ppp_iface, wan_iface),
		   "the shipped NAT install failed");
	zassert_ok(wifi_sta_router_install(wan_iface, &gw, TEST_LEASE_S),
		   "the bind function failed");

	/* First flow: SYN, SYN retransmit, SYN-ACK, ACK. */
	sent = send_tcp_capture(ppp_iface, &peer, &server, first_port,
				SERVER_PORT, TCP_FLAG_SYN, frame, &len,
				&egress);
	zassert_true(sent, "the first flow SYN was not forwarded to the WAN");
	zassert_equal_ptr(egress, wan_iface,
			  "the first flow SYN left through the wrong interface");
	zassert_true(len >= NET_IPV4TCPH_LEN,
		     "the first translated frame is short (%zu bytes)", len);
	ip = (const struct net_ipv4_hdr *)frame;
	tcp = (const struct net_tcp_hdr *)(frame + NET_IPV4H_LEN);
	zassert_mem_equal(ip->src, wan.s4_addr, NET_IPV4_ADDR_SIZE,
			  "NAT did not rewrite the first source to %s",
			  WAN_ADDR);
	zassert_equal(tcp->flags, TCP_FLAG_SYN,
		      "the first forwarded segment flags changed (%#x)",
		      tcp->flags);
	zassert_true(ipv4_checksum_is_valid(frame, len),
		     "the first translated IPv4 checksum is invalid");
	zassert_true(tcp_checksum_is_valid(frame, len),
		     "the first translated TCP checksum is invalid");
	ext_first = net_ntohs(tcp->src_port);
	zassert_not_equal(ext_first, 0U, "the first external port is zero");

	sent = send_tcp_capture(ppp_iface, &peer, &server, first_port,
				SERVER_PORT, TCP_FLAG_SYN, frame, &len,
				&egress);
	zassert_true(sent, "the first flow SYN retransmit was not forwarded");
	zassert_true(len >= NET_IPV4TCPH_LEN,
		     "the retransmitted frame is short (%zu bytes)", len);
	tcp = (const struct net_tcp_hdr *)(frame + NET_IPV4H_LEN);
	zassert_equal(net_ntohs(tcp->src_port), ext_first,
		      "the retransmit changed the external port from %u to %u",
		      ext_first, net_ntohs(tcp->src_port));
	zassert_true(tcp_checksum_is_valid(frame, len),
		     "the retransmitted TCP checksum is invalid");

	sent = send_tcp_capture(wan_iface, &server, &wan, SERVER_PORT,
				ext_first, TCP_FLAG_SYN | TCP_FLAG_ACK, frame,
				&len, &egress);
	zassert_true(sent,
		     "the first flow SYN-ACK did not reach the PPP side");
	zassert_equal_ptr(egress, ppp_iface,
			  "the first flow SYN-ACK left through the wrong interface");
	zassert_true(len >= NET_IPV4TCPH_LEN,
		     "the first reply frame is short (%zu bytes)", len);
	ip = (const struct net_ipv4_hdr *)frame;
	tcp = (const struct net_tcp_hdr *)(frame + NET_IPV4H_LEN);
	zassert_mem_equal(ip->dst, peer.s4_addr, NET_IPV4_ADDR_SIZE,
			  "the first SYN-ACK did not reach %s", PEER_ADDR);
	zassert_equal(net_ntohs(tcp->dst_port), first_port,
		      "the first SYN-ACK went to port %u, not %u",
		      net_ntohs(tcp->dst_port), first_port);
	zassert_equal(tcp->flags, TCP_FLAG_SYN | TCP_FLAG_ACK,
		      "the first SYN-ACK flags changed (%#x)", tcp->flags);
	zassert_true(tcp_checksum_is_valid(frame, len),
		     "the first reply TCP checksum is invalid after DNAT");

	sent = send_tcp_capture(ppp_iface, &peer, &server, first_port,
				SERVER_PORT, TCP_FLAG_ACK, frame, &len,
				&egress);
	zassert_true(sent, "the first flow ACK was not forwarded to the WAN");
	zassert_equal_ptr(egress, wan_iface,
			  "the first flow ACK left through the wrong interface");
	zassert_true(len >= NET_IPV4TCPH_LEN,
		     "the first flow ACK frame is short (%zu bytes)", len);
	ip = (const struct net_ipv4_hdr *)frame;
	tcp = (const struct net_tcp_hdr *)(frame + NET_IPV4H_LEN);
	zassert_mem_equal(ip->src, wan.s4_addr, NET_IPV4_ADDR_SIZE,
			  "the first ACK was not SNATed to %s", WAN_ADDR);
	zassert_equal(net_ntohs(tcp->src_port), ext_first,
		      "the first flow ACK used port %u, not %u",
		      net_ntohs(tcp->src_port), ext_first);
	zassert_equal(tcp->flags, TCP_FLAG_ACK,
		      "the first flow ACK flags changed (%#x)", tcp->flags);
	zassert_true(tcp_checksum_is_valid(frame, len),
		     "the first flow ACK checksum is invalid after SNAT");

	/* Later flow to the same server: own external port, retransmit
	 * keeps it, and the reply returns to the later flow's port.
	 */
	sent = send_tcp_capture(ppp_iface, &peer, &server, second_port,
				SERVER_PORT, TCP_FLAG_SYN, frame, &len,
				&egress);
	zassert_true(sent,
		     "the second flow SYN to the same server was not forwarded");
	zassert_equal_ptr(egress, wan_iface,
			  "the second flow SYN left through the wrong interface");
	zassert_true(len >= NET_IPV4TCPH_LEN,
		     "the second translated frame is short (%zu bytes)", len);
	ip = (const struct net_ipv4_hdr *)frame;
	tcp = (const struct net_tcp_hdr *)(frame + NET_IPV4H_LEN);
	zassert_mem_equal(ip->src, wan.s4_addr, NET_IPV4_ADDR_SIZE,
			  "NAT did not rewrite the second source to %s",
			  WAN_ADDR);
	zassert_true(ipv4_checksum_is_valid(frame, len),
		     "the second translated IPv4 checksum is invalid");
	zassert_true(tcp_checksum_is_valid(frame, len),
		     "the second translated TCP checksum is invalid");
	ext_second = net_ntohs(tcp->src_port);
	zassert_not_equal(ext_second, 0U,
			  "the second external port is zero");
	zassert_not_equal(ext_second, ext_first,
			  "both flows were translated to port %u", ext_first);

	sent = send_tcp_capture(ppp_iface, &peer, &server, second_port,
				SERVER_PORT, TCP_FLAG_SYN, frame, &len,
				&egress);
	zassert_true(sent, "the second flow SYN retransmit was not forwarded");
	zassert_equal_ptr(egress, wan_iface,
			  "the second flow retransmit left through the wrong "
			  "interface");
	zassert_true(len >= NET_IPV4TCPH_LEN,
		     "the second retransmitted frame is short (%zu bytes)",
		     len);
	tcp = (const struct net_tcp_hdr *)(frame + NET_IPV4H_LEN);
	zassert_equal(net_ntohs(tcp->src_port), ext_second,
		      "the second flow retransmit used port %u, not %u",
		      net_ntohs(tcp->src_port), ext_second);
	zassert_true(tcp_checksum_is_valid(frame, len),
		     "the second retransmitted TCP checksum is invalid");

	sent = send_tcp_capture(wan_iface, &server, &wan, SERVER_PORT,
				ext_second, TCP_FLAG_SYN | TCP_FLAG_ACK, frame,
				&len, &egress);
	zassert_true(sent,
		     "the second flow SYN-ACK did not reach the PPP side");
	zassert_equal_ptr(egress, ppp_iface,
			  "the second flow SYN-ACK left through the wrong "
			  "interface");
	zassert_true(len >= NET_IPV4TCPH_LEN,
		     "the second reply frame is short (%zu bytes)", len);
	ip = (const struct net_ipv4_hdr *)frame;
	tcp = (const struct net_tcp_hdr *)(frame + NET_IPV4H_LEN);
	zassert_mem_equal(ip->dst, peer.s4_addr, NET_IPV4_ADDR_SIZE,
			  "the second SYN-ACK did not reach %s", PEER_ADDR);
	zassert_equal(net_ntohs(tcp->dst_port), second_port,
		      "the second SYN-ACK went to port %u, not %u",
		      net_ntohs(tcp->dst_port), second_port);
	zassert_true(tcp_checksum_is_valid(frame, len),
		     "the second reply TCP checksum is invalid after DNAT");

	(void)nat_stop();
	(void)wifi_sta_router_remove(wan_iface, &gw);
}

/* Several flows to the same server are open at once alongside background
 * clients. Each SYN must get a distinct external port and each reply must
 * return to its own peer port even when the replies arrive in reverse order.
 */
ZTEST(nat_route_forward, test_concurrent_background_flows_are_demultiplexed)
{
	enum { FLOWS = 6 };
	struct net_in_addr peer;
	struct net_in_addr server;
	struct net_in_addr wan;
	struct net_in_addr gw;
	uint8_t frame[FRAME_MAX];
	size_t len;
	struct net_if *egress;
	const struct net_ipv4_hdr *ip;
	const struct net_tcp_hdr *tcp;
	const uint16_t base_port = 60100U;
	uint16_t ext[FLOWS];
	bool sent;
	int i;
	int j;

	zassert_ok(net_addr_pton(NET_AF_INET, PEER_ADDR, &peer), "invalid peer");
	zassert_ok(net_addr_pton(NET_AF_INET, SERVER_ADDR, &server),
		   "invalid server");
	zassert_ok(net_addr_pton(NET_AF_INET, WAN_ADDR, &wan), "invalid WAN");
	zassert_ok(net_addr_pton(NET_AF_INET, WAN_GW, &gw), "invalid gateway");

	zassert_ok(nat_start(ppp_iface, wan_iface),
		   "the shipped NAT install failed");
	zassert_ok(wifi_sta_router_install(wan_iface, &gw, TEST_LEASE_S),
		   "the bind function failed");

	/* Open all flows before any reply, as concurrent clients do. */
	for (i = 0; i < FLOWS; i++) {
		sent = send_tcp_capture(ppp_iface, &peer, &server,
					base_port + (uint16_t)i, SERVER_PORT,
					TCP_FLAG_SYN, frame, &len, &egress);
		zassert_true(sent, "concurrent flow %d SYN was not forwarded",
			     i);
		zassert_equal_ptr(egress, wan_iface,
				  "concurrent flow %d left through the wrong "
				  "interface", i);
		zassert_true(len >= NET_IPV4TCPH_LEN,
			     "concurrent flow %d frame is short (%zu bytes)",
			     i, len);
		ip = (const struct net_ipv4_hdr *)frame;
		tcp = (const struct net_tcp_hdr *)(frame + NET_IPV4H_LEN);
		zassert_mem_equal(ip->src, wan.s4_addr, NET_IPV4_ADDR_SIZE,
				  "concurrent flow %d was not SNATed to %s", i,
				  WAN_ADDR);
		zassert_true(ipv4_checksum_is_valid(frame, len),
			     "concurrent flow %d IPv4 checksum is invalid", i);
		zassert_true(tcp_checksum_is_valid(frame, len),
			     "concurrent flow %d TCP checksum is invalid", i);
		ext[i] = net_ntohs(tcp->src_port);
		zassert_not_equal(ext[i], 0U,
				  "concurrent flow %d external port is zero", i);
		for (j = 0; j < i; j++) {
			zassert_not_equal(ext[i], ext[j],
					  "concurrent flows %d and %d shared "
					  "external port %u",
					  j, i, ext[i]);
		}
	}

	/* Replies arrive in reverse order and must each reach their own peer
	 * port, not the most recently created flow.
	 */
	for (i = FLOWS - 1; i >= 0; i--) {
		sent = send_tcp_capture(wan_iface, &server, &wan, SERVER_PORT,
					ext[i], TCP_FLAG_SYN | TCP_FLAG_ACK,
					frame, &len, &egress);
		zassert_true(sent,
			     "concurrent flow %d SYN-ACK did not reach PPP", i);
		zassert_equal_ptr(egress, ppp_iface,
				  "concurrent flow %d reply left through the "
				  "wrong interface", i);
		zassert_true(len >= NET_IPV4TCPH_LEN,
			     "concurrent flow %d reply is short (%zu bytes)",
			     i, len);
		ip = (const struct net_ipv4_hdr *)frame;
		tcp = (const struct net_tcp_hdr *)(frame + NET_IPV4H_LEN);
		zassert_mem_equal(ip->dst, peer.s4_addr, NET_IPV4_ADDR_SIZE,
				  "concurrent flow %d reply did not reach %s",
				  i, PEER_ADDR);
		zassert_equal(net_ntohs(tcp->dst_port),
			      base_port + (uint16_t)i,
			      "concurrent flow %d reply went to port %u, not %u",
			      i, net_ntohs(tcp->dst_port),
			      base_port + (uint16_t)i);
		zassert_equal(tcp->flags, TCP_FLAG_SYN | TCP_FLAG_ACK,
			      "concurrent flow %d reply flags changed (%#x)", i,
			      tcp->flags);
		zassert_true(tcp_checksum_is_valid(frame, len),
			     "concurrent flow %d reply checksum is invalid", i);
	}

	/* A background flow's retransmit still uses its own mapping. */
	sent = send_tcp_capture(ppp_iface, &peer, &server, base_port + 2U,
				SERVER_PORT, TCP_FLAG_SYN, frame, &len,
				&egress);
	zassert_true(sent, "background flow retransmit was not forwarded");
	zassert_equal_ptr(egress, wan_iface,
			  "background flow retransmit left through the wrong "
			  "interface");
	tcp = (const struct net_tcp_hdr *)(frame + NET_IPV4H_LEN);
	zassert_equal(net_ntohs(tcp->src_port), ext[2],
		      "background flow retransmit used port %u, not %u",
		      net_ntohs(tcp->src_port), ext[2]);
	zassert_true(tcp_checksum_is_valid(frame, len),
		     "background flow retransmit checksum is invalid");

	(void)nat_stop();
	(void)wifi_sta_router_remove(wan_iface, &gw);
}

/* FIN and RST segments are translated like any other segment on the flow, in
 * both directions, with their flags and checksums intact. A new flow created
 * after the close still gets a fresh port and its reply. FIN/RST do not
 * release the conntrack entry immediately; the timeout case covers the actual
 * slot release.
 */
ZTEST(nat_route_forward, test_fin_and_rst_flows_translate_both_directions)
{
	struct net_in_addr peer;
	struct net_in_addr server;
	struct net_in_addr wan;
	struct net_in_addr gw;
	uint8_t frame[FRAME_MAX];
	size_t len;
	struct net_if *egress;
	const struct net_ipv4_hdr *ip;
	const struct net_tcp_hdr *tcp;
	const uint16_t fin_port = 60200U;
	const uint16_t rst_port = 60201U;
	const uint16_t later_port = 60202U;
	uint16_t fin_ext;
	uint16_t rst_ext;
	uint16_t later_ext;
	bool sent;

	zassert_ok(net_addr_pton(NET_AF_INET, PEER_ADDR, &peer), "invalid peer");
	zassert_ok(net_addr_pton(NET_AF_INET, SERVER_ADDR, &server),
		   "invalid server");
	zassert_ok(net_addr_pton(NET_AF_INET, WAN_ADDR, &wan), "invalid WAN");
	zassert_ok(net_addr_pton(NET_AF_INET, WAN_GW, &gw), "invalid gateway");

	zassert_ok(nat_start(ppp_iface, wan_iface),
		   "the shipped NAT install failed");
	zassert_ok(wifi_sta_router_install(wan_iface, &gw, TEST_LEASE_S),
		   "the bind function failed");

	/* Flow A: establish, then close with FIN in both directions. */
	sent = send_tcp_capture(ppp_iface, &peer, &server, fin_port,
				SERVER_PORT, TCP_FLAG_SYN, frame, &len,
				&egress);
	zassert_true(sent, "the FIN flow SYN was not forwarded");
	tcp = (const struct net_tcp_hdr *)(frame + NET_IPV4H_LEN);
	fin_ext = net_ntohs(tcp->src_port);
	zassert_not_equal(fin_ext, 0U, "the FIN flow external port is zero");

	sent = send_tcp_capture(wan_iface, &server, &wan, SERVER_PORT, fin_ext,
				TCP_FLAG_SYN | TCP_FLAG_ACK, frame, &len,
				&egress);
	zassert_true(sent, "the FIN flow SYN-ACK did not reach PPP");

	sent = send_tcp_capture(ppp_iface, &peer, &server, fin_port,
				SERVER_PORT, TCP_FLAG_FIN | TCP_FLAG_ACK,
				frame, &len, &egress);
	zassert_true(sent, "the peer FIN was not forwarded to the WAN");
	zassert_equal_ptr(egress, wan_iface,
			  "the peer FIN left through the wrong interface");
	zassert_true(len >= NET_IPV4TCPH_LEN,
		     "the peer FIN frame is short (%zu bytes)", len);
	ip = (const struct net_ipv4_hdr *)frame;
	tcp = (const struct net_tcp_hdr *)(frame + NET_IPV4H_LEN);
	zassert_mem_equal(ip->src, wan.s4_addr, NET_IPV4_ADDR_SIZE,
			  "the peer FIN was not SNATed to %s", WAN_ADDR);
	zassert_equal(net_ntohs(tcp->src_port), fin_ext,
		      "the peer FIN used port %u, not %u",
		      net_ntohs(tcp->src_port), fin_ext);
	zassert_equal(tcp->flags, TCP_FLAG_FIN | TCP_FLAG_ACK,
		      "the peer FIN flags changed (%#x)", tcp->flags);
	zassert_true(tcp_checksum_is_valid(frame, len),
		     "the peer FIN TCP checksum is invalid after SNAT");

	sent = send_tcp_capture(wan_iface, &server, &wan, SERVER_PORT, fin_ext,
				TCP_FLAG_FIN | TCP_FLAG_ACK, frame, &len,
				&egress);
	zassert_true(sent, "the server FIN did not reach the PPP side");
	zassert_equal_ptr(egress, ppp_iface,
			  "the server FIN left through the wrong interface");
	zassert_true(len >= NET_IPV4TCPH_LEN,
		     "the server FIN frame is short (%zu bytes)", len);
	ip = (const struct net_ipv4_hdr *)frame;
	tcp = (const struct net_tcp_hdr *)(frame + NET_IPV4H_LEN);
	zassert_mem_equal(ip->dst, peer.s4_addr, NET_IPV4_ADDR_SIZE,
			  "the server FIN did not reach %s", PEER_ADDR);
	zassert_equal(net_ntohs(tcp->dst_port), fin_port,
		      "the server FIN went to port %u, not %u",
		      net_ntohs(tcp->dst_port), fin_port);
	zassert_equal(tcp->flags, TCP_FLAG_FIN | TCP_FLAG_ACK,
		      "the server FIN flags changed (%#x)", tcp->flags);
	zassert_true(tcp_checksum_is_valid(frame, len),
		     "the server FIN TCP checksum is invalid after DNAT");

	/* Flow B: establish, then reset from the peer. */
	sent = send_tcp_capture(ppp_iface, &peer, &server, rst_port,
				SERVER_PORT, TCP_FLAG_SYN, frame, &len,
				&egress);
	zassert_true(sent, "the RST flow SYN was not forwarded");
	tcp = (const struct net_tcp_hdr *)(frame + NET_IPV4H_LEN);
	rst_ext = net_ntohs(tcp->src_port);
	zassert_not_equal(rst_ext, 0U, "the RST flow external port is zero");

	sent = send_tcp_capture(wan_iface, &server, &wan, SERVER_PORT, rst_ext,
				TCP_FLAG_SYN | TCP_FLAG_ACK, frame, &len,
				&egress);
	zassert_true(sent, "the RST flow SYN-ACK did not reach PPP");

	sent = send_tcp_capture(ppp_iface, &peer, &server, rst_port,
				SERVER_PORT, TCP_FLAG_RST | TCP_FLAG_ACK,
				frame, &len, &egress);
	zassert_true(sent, "the peer RST was not forwarded to the WAN");
	zassert_equal_ptr(egress, wan_iface,
			  "the peer RST left through the wrong interface");
	zassert_true(len >= NET_IPV4TCPH_LEN,
		     "the peer RST frame is short (%zu bytes)", len);
	ip = (const struct net_ipv4_hdr *)frame;
	tcp = (const struct net_tcp_hdr *)(frame + NET_IPV4H_LEN);
	zassert_mem_equal(ip->src, wan.s4_addr, NET_IPV4_ADDR_SIZE,
			  "the peer RST was not SNATed to %s", WAN_ADDR);
	zassert_equal(net_ntohs(tcp->src_port), rst_ext,
		      "the peer RST used port %u, not %u",
		      net_ntohs(tcp->src_port), rst_ext);
	zassert_equal(tcp->flags, TCP_FLAG_RST | TCP_FLAG_ACK,
		      "the peer RST flags changed (%#x)", tcp->flags);
	zassert_true(tcp_checksum_is_valid(frame, len),
		     "the peer RST TCP checksum is invalid after SNAT");

	/* A later flow after FIN/RST still works. */
	sent = send_tcp_capture(ppp_iface, &peer, &server, later_port,
				SERVER_PORT, TCP_FLAG_SYN, frame, &len,
				&egress);
	zassert_true(sent, "the flow after FIN/RST was not forwarded");
	zassert_equal_ptr(egress, wan_iface,
			  "the flow after FIN/RST left through the wrong "
			  "interface");
	tcp = (const struct net_tcp_hdr *)(frame + NET_IPV4H_LEN);
	later_ext = net_ntohs(tcp->src_port);
	zassert_not_equal(later_ext, 0U,
			  "the flow after FIN/RST has external port zero");
	zassert_not_equal(later_ext, fin_ext,
			  "the flow after FIN/RST reused the FIN port %u",
			  fin_ext);
	zassert_not_equal(later_ext, rst_ext,
			  "the flow after FIN/RST reused the RST port %u",
			  rst_ext);
	zassert_true(tcp_checksum_is_valid(frame, len),
		     "the flow after FIN/RST TCP checksum is invalid");

	sent = send_tcp_capture(wan_iface, &server, &wan, SERVER_PORT,
				later_ext, TCP_FLAG_SYN | TCP_FLAG_ACK, frame,
				&len, &egress);
	zassert_true(sent, "the flow after FIN/RST SYN-ACK did not reach PPP");
	zassert_equal_ptr(egress, ppp_iface,
			  "the flow after FIN/RST reply left through the wrong "
			  "interface");
	tcp = (const struct net_tcp_hdr *)(frame + NET_IPV4H_LEN);
	zassert_equal(net_ntohs(tcp->dst_port), later_port,
		      "the flow after FIN/RST reply went to port %u, not %u",
		      net_ntohs(tcp->dst_port), later_port);
	zassert_true(tcp_checksum_is_valid(frame, len),
		     "the flow after FIN/RST reply checksum is invalid");

	(void)nat_stop();
	(void)wifi_sta_router_remove(wan_iface, &gw);
}

/* An unreplied mapping expires after the 5 s unreply timeout. A full table
 * must be swept so a fresh flow is translated, and an expired flow's external
 * port must be reusable. The FIN/RST flow entries are unreplied too, so this
 * also proves their slots are reclaimed after the timeout even though FIN/RST
 * itself does not release them early.
 */
ZTEST(nat_route_forward, test_timeout_reclaims_entries_and_reuses_ports)
{
	struct net_in_addr peer;
	struct net_in_addr server;
	struct net_in_addr wan;
	struct net_in_addr gw;
	uint8_t frame[FRAME_MAX];
	size_t len;
	struct net_if *egress;
	const struct net_ipv4_hdr *ip;
	const struct net_tcp_hdr *tcp;
	const uint16_t fin_port = 60300U;
	const uint16_t rst_port = 60301U;
	const uint16_t fresh_port = 60500U;
	const uint16_t fill_base = 60400U;
	uint16_t fin_ext;
	uint16_t rst_ext;
	uint16_t fresh_ext;
	uint16_t reused_ext;
	unsigned int i;
	bool sent;

	zassert_ok(net_addr_pton(NET_AF_INET, PEER_ADDR, &peer), "invalid peer");
	zassert_ok(net_addr_pton(NET_AF_INET, SERVER_ADDR, &server),
		   "invalid server");
	zassert_ok(net_addr_pton(NET_AF_INET, WAN_ADDR, &wan), "invalid WAN");
	zassert_ok(net_addr_pton(NET_AF_INET, WAN_GW, &gw), "invalid gateway");

	zassert_ok(nat_start(ppp_iface, wan_iface),
		   "the shipped NAT install failed");
	zassert_ok(wifi_sta_router_install(wan_iface, &gw, TEST_LEASE_S),
		   "the bind function failed");

	/* ztest runs cases alphabetically, so the full-table case above can
	 * leave every slot holding an unreplied entry for up to 5 s. Wait it
	 * out so this case starts with known free slots; the first SYN below
	 * sweeps the expired entries lazily.
	 */
	k_sleep(K_MSEC(5700));

	/* An unreplied flow that ends with FIN, and one that ends with RST. */
	sent = send_tcp_capture(ppp_iface, &peer, &server, fin_port,
				SERVER_PORT, TCP_FLAG_SYN, frame, &len,
				&egress);
	zassert_true(sent, "the unreplied FIN flow SYN was not forwarded");
	tcp = (const struct net_tcp_hdr *)(frame + NET_IPV4H_LEN);
	fin_ext = net_ntohs(tcp->src_port);
	zassert_not_equal(fin_ext, 0U,
			  "the unreplied FIN flow external port is zero");

	sent = send_tcp_capture(ppp_iface, &peer, &server, fin_port,
				SERVER_PORT, TCP_FLAG_FIN | TCP_FLAG_ACK,
				frame, &len, &egress);
	zassert_true(sent, "the unreplied FIN was not forwarded");
	zassert_equal_ptr(egress, wan_iface,
			  "the unreplied FIN left through the wrong interface");
	tcp = (const struct net_tcp_hdr *)(frame + NET_IPV4H_LEN);
	zassert_equal(net_ntohs(tcp->src_port), fin_ext,
		      "the unreplied FIN used port %u, not %u",
		      net_ntohs(tcp->src_port), fin_ext);

	sent = send_tcp_capture(ppp_iface, &peer, &server, rst_port,
				SERVER_PORT, TCP_FLAG_SYN, frame, &len,
				&egress);
	zassert_true(sent, "the unreplied RST flow SYN was not forwarded");
	tcp = (const struct net_tcp_hdr *)(frame + NET_IPV4H_LEN);
	rst_ext = net_ntohs(tcp->src_port);
	zassert_not_equal(rst_ext, 0U,
			  "the unreplied RST flow external port is zero");

	sent = send_tcp_capture(ppp_iface, &peer, &server, rst_port,
				SERVER_PORT, TCP_FLAG_RST | TCP_FLAG_ACK,
				frame, &len, &egress);
	zassert_true(sent, "the unreplied RST was not forwarded");
	zassert_equal_ptr(egress, wan_iface,
			  "the unreplied RST left through the wrong interface");
	tcp = (const struct net_tcp_hdr *)(frame + NET_IPV4H_LEN);
	zassert_equal(net_ntohs(tcp->src_port), rst_ext,
		      "the unreplied RST used port %u, not %u",
		      net_ntohs(tcp->src_port), rst_ext);

	/* Fill the remaining conntrack slots with unreplied SYNs. */
	for (i = 0U; i < CONFIG_NET_IPV4_CONN_TRACK_MAX_NUM; i++) {
		reset_sent();
		recv_tcp(ppp_iface, &peer, &server,
			 fill_base + (uint16_t)i, SERVER_PORT, TCP_FLAG_SYN);
		if (!wait_sent()) {
			break;
		}
	}

	/* 5 s unreply timeout plus margin, as in the pool regression. */
	k_sleep(K_MSEC(5700));

	/* A fresh flow must find a slot after the expired entries are swept. */
	sent = send_tcp_capture(ppp_iface, &peer, &server, fresh_port,
				SERVER_PORT, TCP_FLAG_SYN, frame, &len,
				&egress);
	zassert_true(sent, "a fresh flow after timeout was not forwarded");
	zassert_equal_ptr(egress, wan_iface,
			  "a fresh flow after timeout left through the wrong "
			  "interface");
	zassert_true(len >= NET_IPV4TCPH_LEN,
		     "the fresh flow frame is short (%zu bytes)", len);
	ip = (const struct net_ipv4_hdr *)frame;
	tcp = (const struct net_tcp_hdr *)(frame + NET_IPV4H_LEN);
	zassert_mem_equal(ip->src, wan.s4_addr, NET_IPV4_ADDR_SIZE,
			  "the fresh flow was not SNATed to %s", WAN_ADDR);
	zassert_true(ipv4_checksum_is_valid(frame, len),
		     "the fresh flow IPv4 checksum is invalid");
	zassert_true(tcp_checksum_is_valid(frame, len),
		     "the fresh flow TCP checksum is invalid");
	fresh_ext = net_ntohs(tcp->src_port);
	zassert_not_equal(fresh_ext, 0U,
			  "the fresh flow external port is zero");

	/* Both expired ports are reusable by the same internal ports. */
	sent = send_tcp_capture(ppp_iface, &peer, &server, fin_port,
				SERVER_PORT, TCP_FLAG_SYN, frame, &len,
				&egress);
	zassert_true(sent, "the expired FIN flow port was not reusable");
	zassert_equal_ptr(egress, wan_iface,
			  "the reused FIN flow left through the wrong interface");
	tcp = (const struct net_tcp_hdr *)(frame + NET_IPV4H_LEN);
	reused_ext = net_ntohs(tcp->src_port);
	zassert_equal(reused_ext, fin_ext,
		      "the expired FIN flow port was reused as %u, not the "
		      "original %u", reused_ext, fin_ext);
	zassert_true(tcp_checksum_is_valid(frame, len),
		     "the reused FIN flow TCP checksum is invalid");

	sent = send_tcp_capture(ppp_iface, &peer, &server, rst_port,
				SERVER_PORT, TCP_FLAG_SYN, frame, &len,
				&egress);
	zassert_true(sent, "the expired RST flow port was not reusable");
	zassert_equal_ptr(egress, wan_iface,
			  "the reused RST flow left through the wrong interface");
	tcp = (const struct net_tcp_hdr *)(frame + NET_IPV4H_LEN);
	reused_ext = net_ntohs(tcp->src_port);
	zassert_equal(reused_ext, rst_ext,
		      "the expired RST flow port was reused as %u, not the "
		      "original %u", reused_ext, rst_ext);
	zassert_true(tcp_checksum_is_valid(frame, len),
		     "the reused RST flow TCP checksum is invalid");

	(void)nat_stop();
	(void)wifi_sta_router_remove(wan_iface, &gw);
}

/* L2 completions can be delayed or fail after NAT has already accepted the
 * flow. A held completion pins the packet/buffer references the driver took;
 * failed completions must let net_if_tx() release them. In both cases churn
 * over TCP and UDP must return the RX/TX packet and data pools to baseline,
 * and a conntrack table filled by failed TX flows must still be reclaimed by
 * the 5 s unreply timeout so a fresh flow is translated again.
 */
ZTEST(nat_route_forward,
      test_tx_stall_hold_and_fail_reclaim_buffers_and_conntrack)
{
	struct net_in_addr peer;
	struct net_in_addr server;
	struct net_in_addr wan;
	struct net_in_addr gw;
	struct pool_snapshot baseline;
	struct pool_snapshot held;
	uint8_t frame[FRAME_MAX];
	size_t len;
	struct net_if *egress;
	const struct net_ipv4_hdr *ip;
	const struct net_tcp_hdr *tcp;
	const uint16_t hold_tcp_base = 61000U;
	const uint16_t hold_udp_base = 61100U;
	const uint16_t fail_tcp_base = 61200U;
	const uint16_t fail_udp_base = 61300U;
	const uint16_t fill_base = 61400U;
	const uint16_t fresh_port = 61500U;
	unsigned int i;
	bool sent;

	zassert_ok(net_addr_pton(NET_AF_INET, PEER_ADDR, &peer), "invalid peer");
	zassert_ok(net_addr_pton(NET_AF_INET, SERVER_ADDR, &server),
		   "invalid server");
	zassert_ok(net_addr_pton(NET_AF_INET, WAN_ADDR, &wan), "invalid WAN");
	zassert_ok(net_addr_pton(NET_AF_INET, WAN_GW, &gw), "invalid gateway");

	zassert_ok(nat_start(ppp_iface, wan_iface),
		   "the shipped NAT install failed");
	zassert_ok(wifi_sta_router_install(wan_iface, &gw, TEST_LEASE_S),
		   "the bind function failed");

	/* A clean pool baseline makes reclamation measurable: earlier alphabetic
	 * cases leave at most a few conntrack entries, and this wait expires them.
	 */
	k_sleep(K_MSEC(5700));
	take_pool_snapshot(&baseline);
	stall_mode = TX_STALL_HOLD;
	stalled_count = 0U;

	/* Two TCP SYNs and two UDP datagrams are held by the driver. With the
	 * four-entry test pools this pins every RX packet and data buffer.
	 */
	for (i = 0U; i < 2U; i++) {
		reset_sent();
		recv_tcp(ppp_iface, &peer, &server,
			 hold_tcp_base + (uint16_t)i, SERVER_PORT,
			 TCP_FLAG_SYN);
		zassert_true(wait_sent(),
			     "held TCP flow %u was not handed to the driver", i);
		zassert_equal_ptr(sent_iface, wan_iface,
				  "held TCP flow %u left through the wrong "
				  "interface", i);
		zassert_equal(sent_frames, 1,
			      "held TCP flow %u was not captured", i);
	}
	for (i = 0U; i < 2U; i++) {
		reset_sent();
		recv_udp_flow(ppp_iface, &peer, &server,
			      hold_udp_base + (uint16_t)i, TEST_PORT);
		zassert_true(wait_sent(),
			     "held UDP flow %u was not handed to the driver", i);
		zassert_equal_ptr(sent_iface, wan_iface,
				  "held UDP flow %u left through the wrong "
				  "interface", i);
		zassert_equal(sent_frames, 1,
			      "held UDP flow %u was not captured", i);
	}
	zassert_equal(stalled_count, 4U,
		      "the driver held %zu packets, not four", stalled_count);

	take_pool_snapshot(&held);
	zassert_true(held.rx_pkts_free <= baseline.rx_pkts_free - 4U,
		     "held TX completions did not pin RX packets (%u -> %u)",
		     baseline.rx_pkts_free, held.rx_pkts_free);
	zassert_true(held.rx_bufs_avail <= baseline.rx_bufs_avail - 4U,
		     "held TX completions did not pin RX data buffers "
		     "(%zu -> %zu)", baseline.rx_bufs_avail,
		     held.rx_bufs_avail);

	/* Complete the delayed transmissions: every reference is released. */
	release_stalled();
	zassert_true(wait_pools_restored(&baseline),
		     "RX/TX buffers remained pinned after held TX completed");

	/* Every driver send fails after NAT accepts the flow. The stack must
	 * release each packet while the conntrack entries remain.
	 */
	stall_mode = TX_STALL_FAIL;
	for (i = 0U; i < 6U; i++) {
		reset_sent();
		recv_tcp(ppp_iface, &peer, &server,
			 fail_tcp_base + (uint16_t)i, SERVER_PORT,
			 TCP_FLAG_SYN);
		zassert_true(wait_sent(),
			     "failed-TX TCP flow %u was not handed to the "
			     "driver", i);
		zassert_equal_ptr(sent_iface, wan_iface,
				  "failed-TX TCP flow %u left through the wrong "
				  "interface", i);

		reset_sent();
		recv_udp_flow(ppp_iface, &peer, &server,
			      fail_udp_base + (uint16_t)i, TEST_PORT);
		zassert_true(wait_sent(),
			     "failed-TX UDP flow %u was not handed to the "
			     "driver", i);
		zassert_equal_ptr(sent_iface, wan_iface,
				  "failed-TX UDP flow %u left through the wrong "
				  "interface", i);
	}
	zassert_true(wait_pools_restored(&baseline),
		     "RX/TX buffers leaked after failed TX completions");

	/* Fill every conntrack slot through the failed-TX path, then prove an
	 * extra flow is dropped. A short wait avoids paying 250 ms for each
	 * flow the full table turns away.
	 */
	for (i = 0U; i < CONFIG_NET_IPV4_CONN_TRACK_MAX_NUM; i++) {
		reset_sent();
		recv_tcp(ppp_iface, &peer, &server,
			 fill_base + (uint16_t)i, SERVER_PORT, TCP_FLAG_SYN);
		if (k_sem_take(&sent_sem, K_MSEC(30)) == 0) {
			zassert_equal_ptr(sent_iface, wan_iface,
					  "fill flow %u left through PPP", i);
		}
	}

	reset_sent();
	recv_tcp(ppp_iface, &peer, &server,
		 fill_base + (uint16_t)CONFIG_NET_IPV4_CONN_TRACK_MAX_NUM + 1U,
		 SERVER_PORT, TCP_FLAG_SYN);
	sent = k_sem_take(&sent_sem, K_MSEC(50)) == 0;
	zassert_false(sent,
		      "a flow beyond the full conntrack table was forwarded "
		      "while TX completions failed");

	/* The unreplied entries expire after 5 s; the stale mapping slots and
	 * the packet buffers must be reused by a fresh flow.
	 */
	k_sleep(K_MSEC(5700));
	stall_mode = TX_STALL_NONE;

	sent = send_tcp_capture(ppp_iface, &peer, &server, fresh_port,
				SERVER_PORT, TCP_FLAG_SYN, frame, &len,
				&egress);
	zassert_true(sent,
		     "the fresh flow after timeout was not forwarded after "
		     "failed TX churn");
	zassert_equal_ptr(egress, wan_iface,
			  "the fresh flow left through the wrong interface");
	zassert_true(len >= NET_IPV4TCPH_LEN,
		     "the fresh frame is short (%zu bytes)", len);
	ip = (const struct net_ipv4_hdr *)frame;
	tcp = (const struct net_tcp_hdr *)(frame + NET_IPV4H_LEN);
	zassert_mem_equal(ip->src, wan.s4_addr, NET_IPV4_ADDR_SIZE,
			  "the fresh flow was not SNATed to %s", WAN_ADDR);
	zassert_true(ipv4_checksum_is_valid(frame, len),
		     "the fresh flow IPv4 checksum is invalid");
	zassert_true(tcp_checksum_is_valid(frame, len),
		     "the fresh flow TCP checksum is invalid");
	zassert_not_equal(net_ntohs(tcp->src_port), 0U,
			  "the fresh flow external port is zero");
	zassert_true(wait_pools_restored(&baseline),
		     "RX/TX buffers leaked after conntrack reclamation");

	(void)nat_stop();
	(void)wifi_sta_router_remove(wan_iface, &gw);
}

/* A failed case must not leave rules in the three-entry pool
 * (CONFIG_NET_IPV4_IPTABLE_RULE_MAX_NUM) for the next case.
 */
static void nat_route_after(void *data)
{
	ARG_UNUSED(data);
	(void)nat_stop();
}

ZTEST_SUITE(nat_route_forward, NULL, nat_route_setup, NULL, nat_route_after, NULL);
