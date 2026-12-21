/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Host-side lwIP PPP test peer (VS-LP).
 *
 * Binary PPP bytes enter on stdin and leave on stdout. Logs, diagnostics and
 * test results go to stderr so stdout remains a clean byte stream. The peer
 * uses lwIP's PPPoS client with one raw ICMP echo and optional raw TCP and UDP
 * flows; it exits non-zero on a failed option, flow assertion or timeout.
 * It protects the VS-LP interop contract for fixed IPCP addresses, ping,
 * TCP/UDP flows, link loss and hold behaviour. It never opens a serial
 * device, TAP interface or packet capture; the caller supplies the byte
 * transport.
 */

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "lwip/def.h"
#include "lwip/err.h"
#include "lwip/icmp.h"
#include "lwip/inet_chksum.h"
#include "lwip/init.h"
#include "lwip/ip4_addr.h"
#include "lwip/ip_addr.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/prot/icmp.h"
#include "lwip/prot/ip.h"
#include "lwip/raw.h"
#include "lwip/sys.h"
#include "lwip/tcp.h"
#include "lwip/tcpbase.h"
#include "lwip/timeouts.h"
#include "lwip/udp.h"
#include "netif/ppp/ppp.h"
#include "netif/ppp/pppos.h"

#define PING_ID 0x4c57U
#define PING_PAYLOAD_LEN 8U
#define PING_TIMEOUT_MS 3000ULL
#define UDP_TIMEOUT_MS 3000ULL
#define TCP_TIMEOUT_MS 5000ULL
#define MAX_TCP_FLOWS 8U
#define MAX_TCP_RX 256U
#define MAX_UDP_RX 256U
#define MAX_UDP_SEND 65000U
#define DEFAULT_TCP_SEND "lwip-proof-tcp"
#define DEFAULT_TCP_EXPECT "lwip-proof-reply"

struct peer_options {
	const char *local_ip;
	const char *remote_ip;
	const char *ping_ip;
	const char *udp_target;
	const char *udp_send;
	const char *udp_expect;
	unsigned int udp_src_port;
	unsigned int lcp_echo_interval;
	unsigned int lcp_echo_fails;
	unsigned int hold_s;
	unsigned int wait_link_loss_s;
	bool terminate;
	unsigned int timeout_s;
};

struct tcp_flow {
	const char *target;
	const char *send;
	const char *expect;
	ip_addr_t addr;
	u16_t port;
	struct tcp_pcb *pcb;
	uint8_t rx[MAX_TCP_RX];
	size_t rx_len;
	uint64_t started_ms;
	unsigned int id;
	bool started;
	bool done;
	bool failed;
};

static struct peer_options opt = {
	.local_ip = "192.168.11.2",
	.remote_ip = "192.168.11.1",
	.ping_ip = NULL,
	.udp_target = NULL,
	.udp_send = "lwip-proof-udp",
	.udp_expect = "lwip-proof-udp-reply",
	.udp_src_port = 0,
	.lcp_echo_interval = 0,
	.lcp_echo_fails = 3,
	.hold_s = 0,
	.wait_link_loss_s = 0,
	.terminate = false,
	.timeout_s = 20,
};

static struct tcp_flow tcp_flows[MAX_TCP_FLOWS];
static size_t tcp_flow_count;
static const char *tcp_send_values[MAX_TCP_FLOWS];
static size_t tcp_send_count;
static const char *tcp_expect_values[MAX_TCP_FLOWS];
static size_t tcp_expect_count;
static ip4_addr_t local_addr;
static ip4_addr_t remote_addr;
static ip_addr_t ping_addr;
static ip_addr_t udp_addr;
static u16_t udp_port;
static ppp_pcb *ppp;
static struct raw_pcb *icmp_pcb;
static struct udp_pcb *udp_pcb;
static struct netif ppp_netif;

static bool ipcp_up;
static bool ipcp_error;
static bool ppp_failed;
static bool ping_sent;
static bool ping_replied;
static bool tcp_started;
static bool udp_sent;
static bool udp_done;
static bool udp_failed;
static bool close_sent;
static bool ppp_closed;
static bool link_lost;
static int link_error;
static uint64_t link_lost_ms;
static bool hold_started;
static uint64_t hold_started_ms;
static uint16_t ping_seq = 1;
static uint64_t ping_sent_ms;
static uint64_t udp_sent_ms;
static uint8_t udp_rx[MAX_UDP_RX];
static uint8_t last_phase = 0xffU;

static void peer_log(const char *fmt, ...)
{
	va_list ap;

	fputs("lwip-peer: ", stderr);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	fflush(stderr);
}

void lwip_peer_platform_assert(const char *msg, int line)
{
	peer_log("lwIP assert at line %d: %s", line, msg);
	abort();
}

void lwip_peer_platform_diag(const char *fmt, ...)
{
	va_list ap;

	fputs("lwip-peer: lwIP: ", stderr);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fflush(stderr);
}

unsigned int lwip_port_rand(void)
{
	return (unsigned int)rand();
}

static uint64_t monotonic_ms(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
		return 0;
	}
	return (uint64_t)ts.tv_sec * 1000ULL +
	       (uint64_t)ts.tv_nsec / 1000000ULL;
}

u32_t sys_now(void)
{
	return (u32_t)monotonic_ms();
}

u32_t sys_jiffies(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
		return 0;
	}
	return (u32_t)((uint64_t)ts.tv_sec * 1000000000ULL +
		       (uint64_t)ts.tv_nsec);
}

static void print_usage(void)
{
	fputs("Usage: lwip-ppp-peer [options]\n"
	      "  PPP bytes use stdin/stdout; logs use stderr.\n"
	      "  --local-ip ADDR    lwIP IPCP address (default 192.168.11.2)\n"
	      "  --remote-ip ADDR   peer IPCP address (default 192.168.11.1)\n"
	      "  --ping ADDR        ICMP echo target (default: remote IP)\n"
	      "  --tcp HOST:PORT    add a TCP flow; repeat for concurrent flows\n"
	      "                     (maximum 8 flows)\n"
	      "  --tcp-send TEXT    TCP payload; repeat once per flow, or give one\n"
	      "                     value for all flows (default lwip-proof-tcp)\n"
	      "  --tcp-expect TEXT  expected TCP reply; same repeat rule\n"
	      "                     (default lwip-proof-reply)\n"
	      "  --udp HOST:PORT    run one UDP flow\n"
	      "  --udp-send TEXT    UDP payload to send (default lwip-proof-udp)\n"
	      "  --udp-expect TEXT  expected UDP reply (default lwip-proof-udp-reply)\n"
	      "  --udp-src-port N   UDP source port (default: lwIP picks)\n"
	      "  --lcp-echo-interval SECONDS  send LCP Echo-Requests (default 0)\n"
	      "  --lcp-echo-failure COUNT     unanswered echoes before failure\n"
	      "                     (default 3)\n"
	      "  --hold SECONDS     keep the PPP session open after flows complete\n"
	      "  --wait-link-loss SECONDS  keep the session open and pass only when\n"
	      "                     the PPP link drops within SECONDS\n"
	      "  --terminate        close PPP after the requested flows\n"
	      "  --timeout SECONDS  overall timeout (default 20)\n",
	      stderr);
}

static bool parse_ip4(const char *text, ip4_addr_t *out, const char *label)
{
	if (text == NULL || !ip4addr_aton(text, out)) {
		peer_log("invalid %s address: %s", label,
			 text != NULL ? text : "(null)");
		return false;
	}
	return true;
}

static bool parse_ip_addr(const char *text, ip_addr_t *out, const char *label)
{
	ip4_addr_t ip4;

	if (!parse_ip4(text, &ip4, label)) {
		return false;
	}
	ip_addr_copy_from_ip4(*out, ip4);
	return true;
}

static bool parse_host_port(const char *target, ip_addr_t *addr, u16_t *port)
{
	const char *colon = strrchr(target, ':');
	char host[64];
	unsigned long value;
	char *end = NULL;
	size_t host_len;

	if (colon == NULL || colon == target) {
		peer_log("invalid target (expected HOST:PORT): %s", target);
		return false;
	}
	host_len = (size_t)(colon - target);
	if (host_len >= sizeof(host)) {
		peer_log("target host name is too long: %s", target);
		return false;
	}
	memcpy(host, target, host_len);
	host[host_len] = '\0';
	if (colon[1] == '\0') {
		peer_log("missing target port in %s", target);
		return false;
	}
	errno = 0;
	value = strtoul(colon + 1, &end, 10);
	if (errno != 0 || end == NULL || *end != '\0' || value < 1 ||
	    value > 65535UL) {
		peer_log("invalid target port in %s", target);
		return false;
	}
	if (!parse_ip_addr(host, addr, "target host")) {
		return false;
	}
	*port = (u16_t)value;
	return true;
}

static bool parse_options(int argc, char **argv)
{
	int i;

	for (i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--help") == 0) {
			print_usage();
			exit(0);
		} else if (strcmp(argv[i], "--local-ip") == 0 && i + 1 < argc) {
			opt.local_ip = argv[++i];
		} else if (strcmp(argv[i], "--remote-ip") == 0 && i + 1 < argc) {
			opt.remote_ip = argv[++i];
		} else if (strcmp(argv[i], "--ping") == 0 && i + 1 < argc) {
			opt.ping_ip = argv[++i];
		} else if (strcmp(argv[i], "--tcp") == 0 && i + 1 < argc) {
			struct tcp_flow *flow;

			if (tcp_flow_count >= MAX_TCP_FLOWS) {
				peer_log("too many --tcp flows (max %u)",
					 (unsigned int)MAX_TCP_FLOWS);
				return false;
			}
			flow = &tcp_flows[tcp_flow_count];
			if (!parse_host_port(argv[++i], &flow->addr, &flow->port)) {
				return false;
			}
			flow->target = argv[i];
			flow->id = (unsigned int)tcp_flow_count + 1U;
			tcp_flow_count++;
		} else if (strcmp(argv[i], "--tcp-send") == 0 && i + 1 < argc) {
			if (tcp_send_count >= MAX_TCP_FLOWS) {
				peer_log("too many --tcp-send values (max %u)",
					 (unsigned int)MAX_TCP_FLOWS);
				return false;
			}
			tcp_send_values[tcp_send_count++] = argv[++i];
		} else if (strcmp(argv[i], "--tcp-expect") == 0 && i + 1 < argc) {
			if (tcp_expect_count >= MAX_TCP_FLOWS) {
				peer_log("too many --tcp-expect values (max %u)",
					 (unsigned int)MAX_TCP_FLOWS);
				return false;
			}
			tcp_expect_values[tcp_expect_count++] = argv[++i];
		} else if (strcmp(argv[i], "--udp") == 0 && i + 1 < argc) {
			opt.udp_target = argv[++i];
		} else if (strcmp(argv[i], "--udp-send") == 0 && i + 1 < argc) {
			opt.udp_send = argv[++i];
		} else if (strcmp(argv[i], "--udp-expect") == 0 && i + 1 < argc) {
			opt.udp_expect = argv[++i];
		} else if (strcmp(argv[i], "--udp-src-port") == 0 && i + 1 < argc) {
			char *end = NULL;
			unsigned long value;

			errno = 0;
			value = strtoul(argv[++i], &end, 10);
			if (errno != 0 || end == NULL || *end != '\0' ||
			    value < 1 || value > 65535UL) {
				peer_log("invalid UDP source port: %s", argv[i]);
				return false;
			}
			opt.udp_src_port = (unsigned int)value;
		} else if (strcmp(argv[i], "--lcp-echo-interval") == 0 &&
			   i + 1 < argc) {
			char *end = NULL;
			unsigned long value;

			errno = 0;
			value = strtoul(argv[++i], &end, 10);
			if (errno != 0 || end == NULL || *end != '\0' ||
			    value > 255UL) {
				peer_log("invalid LCP echo interval: %s", argv[i]);
				return false;
			}
			opt.lcp_echo_interval = (unsigned int)value;
		} else if (strcmp(argv[i], "--lcp-echo-failure") == 0 &&
			   i + 1 < argc) {
			char *end = NULL;
			unsigned long value;

			errno = 0;
			value = strtoul(argv[++i], &end, 10);
			if (errno != 0 || end == NULL || *end != '\0' ||
			    value > 255UL) {
				peer_log("invalid LCP echo failure count: %s", argv[i]);
				return false;
			}
			opt.lcp_echo_fails = (unsigned int)value;
		} else if (strcmp(argv[i], "--hold") == 0 && i + 1 < argc) {
			char *end = NULL;
			unsigned long value;

			errno = 0;
			value = strtoul(argv[++i], &end, 10);
			if (errno != 0 || end == NULL || *end != '\0' ||
			    value < 1 || value > 300UL) {
				peer_log("invalid hold time: %s", argv[i]);
				return false;
			}
			opt.hold_s = (unsigned int)value;
		} else if (strcmp(argv[i], "--wait-link-loss") == 0 &&
			   i + 1 < argc) {
			char *end = NULL;
			unsigned long value;

			errno = 0;
			value = strtoul(argv[++i], &end, 10);
			if (errno != 0 || end == NULL || *end != '\0' ||
			    value < 1 || value > 300UL) {
				peer_log("invalid link-loss wait: %s", argv[i]);
				return false;
			}
			opt.wait_link_loss_s = (unsigned int)value;
		} else if (strcmp(argv[i], "--terminate") == 0) {
			opt.terminate = true;
		} else if (strcmp(argv[i], "--timeout") == 0 && i + 1 < argc) {
			char *end = NULL;
			unsigned long value;

			errno = 0;
			value = strtoul(argv[++i], &end, 10);
			if (errno != 0 || end == NULL || *end != '\0' ||
			    value < 1 || value > 300) {
				peer_log("invalid timeout: %s", argv[i]);
				return false;
			}
			opt.timeout_s = (unsigned int)value;
		} else {
			peer_log("unknown or incomplete option: %s", argv[i]);
			print_usage();
			return false;
		}
	}

	if (opt.ping_ip == NULL) {
		opt.ping_ip = opt.remote_ip;
	}
	if (opt.hold_s > 0 && opt.wait_link_loss_s > 0) {
		peer_log("--hold and --wait-link-loss cannot be combined");
		return false;
	}
	if (opt.terminate && (opt.hold_s > 0 || opt.wait_link_loss_s > 0)) {
		peer_log("--terminate cannot be combined with --hold or "
			 "--wait-link-loss");
		return false;
	}
	if (opt.wait_link_loss_s > 0 &&
	    (opt.lcp_echo_interval == 0 || opt.lcp_echo_fails == 0)) {
		peer_log("--wait-link-loss needs --lcp-echo-interval and "
			 "--lcp-echo-failure greater than 0");
		return false;
	}
	if (opt.wait_link_loss_s > 0 &&
	    opt.timeout_s <= opt.wait_link_loss_s) {
		peer_log("--timeout must be greater than --wait-link-loss");
		return false;
	}
	if (tcp_send_count > 1 && tcp_send_count != tcp_flow_count) {
		peer_log("need one --tcp-send per --tcp flow (or one for all)");
		return false;
	}
	if (tcp_expect_count > 1 && tcp_expect_count != tcp_flow_count) {
		peer_log("need one --tcp-expect per --tcp flow (or one for all)");
		return false;
	}
	for (i = 0; i < (int)tcp_flow_count; i++) {
		struct tcp_flow *flow = &tcp_flows[i];

		if (tcp_send_count == 0) {
			flow->send = DEFAULT_TCP_SEND;
		} else {
			flow->send = tcp_send_values[
				tcp_send_count == 1 ? 0 : (size_t)i];
		}
		if (tcp_expect_count == 0) {
			flow->expect = DEFAULT_TCP_EXPECT;
		} else {
			flow->expect = tcp_expect_values[
				tcp_expect_count == 1 ? 0 : (size_t)i];
		}
		if (strlen(flow->send) > 0xffffU) {
			peer_log("--tcp-send is too long");
			return false;
		}
		if (strlen(flow->expect) >= MAX_TCP_RX) {
			peer_log("--tcp-expect is too long");
			return false;
		}
	}
	if (strlen(opt.udp_expect) >= MAX_UDP_RX) {
		peer_log("--udp-expect is too long");
		return false;
	}
	if (strlen(opt.udp_send) > MAX_UDP_SEND) {
		peer_log("--udp-send is too long");
		return false;
	}
	if (!parse_ip4(opt.local_ip, &local_addr, "local IP") ||
	    !parse_ip4(opt.remote_ip, &remote_addr, "remote IP") ||
	    !parse_ip_addr(opt.ping_ip, &ping_addr, "ping")) {
		return false;
	}
	if (opt.udp_target != NULL &&
	    !parse_host_port(opt.udp_target, &udp_addr, &udp_port)) {
		return false;
	}
	return true;
}

static void ppp_phase_cb(ppp_pcb *pcb, u8_t phase, void *ctx)
{
	(void)ctx;

	if (phase != last_phase) {
		last_phase = phase;
		peer_log("PPP phase=%u", (unsigned int)phase);
	}
	/* lwIP enters TERMINATE as soon as LCP echo declares the peer dead,
	 * but its link status callback waits for the terminate retries.
	 * --wait-link-loss detects PPPERR_PEERDEAD at TERMINATE so the loss
	 * bound does not wait out those retries.
	 */
	if (opt.wait_link_loss_s > 0 && !close_sent && !link_lost &&
	    phase == PPP_PHASE_TERMINATE &&
	    pcb->err_code == PPPERR_PEERDEAD) {
		ppp_failed = true;
		link_lost = true;
		link_error = pcb->err_code;
		link_lost_ms = monotonic_ms();
	}
}

static void ppp_link_status_cb(ppp_pcb *pcb, int err_code, void *ctx)
{
	struct netif *netif = ppp_netif(pcb);
	char local[16];
	char remote[16];

	(void)ctx;

	if (err_code != PPPERR_NONE) {
		peer_log("PPP link status err=%d", err_code);
		if (close_sent && err_code == PPPERR_USER) {
			ppp_closed = true;
			peer_log("PPP link closed");
			return;
		}
		ppp_failed = true;
		link_lost = true;
		link_error = err_code;
		link_lost_ms = monotonic_ms();
		return;
	}

	ip4addr_ntoa_r(netif_ip4_addr(netif), local, sizeof(local));
	ip4addr_ntoa_r(netif_ip4_gw(netif), remote, sizeof(remote));
	peer_log("IPCP up local=%s remote=%s", local, remote);
	ipcp_up = true;
	if (strcmp(local, opt.local_ip) != 0 ||
	    strcmp(remote, opt.remote_ip) != 0) {
		ipcp_error = true;
		peer_log("FAIL: IPCP address mismatch (expected local=%s remote=%s)",
			 opt.local_ip, opt.remote_ip);
	}
}

static u32_t ppp_output_cb(ppp_pcb *pcb, const void *data, u32_t len,
			   void *ctx)
{
	const uint8_t *bytes = data;
	u32_t written = 0;

	(void)pcb;
	(void)ctx;

	while (written < len) {
		ssize_t result = write(STDOUT_FILENO, bytes + written,
				       (size_t)(len - written));

		if (result < 0) {
			if (errno == EINTR) {
				continue;
			}
			peer_log("stdout write failed: %s", strerror(errno));
			return written;
		}
		if (result == 0) {
			peer_log("stdout write returned zero");
			return written;
		}
		written += (u32_t)result;
	}
	return written;
}

static u8_t icmp_recv(void *arg, struct raw_pcb *pcb, struct pbuf *p,
		      const ip_addr_t *addr)
{
	struct icmp_echo_hdr hdr;
	u16_t copied;

	(void)arg;
	(void)pcb;

	if (p->tot_len < IP_HLEN + sizeof(hdr) || addr == NULL ||
	    !ip_addr_eq(addr, &ping_addr)) {
		return 0;
	}
	copied = pbuf_copy_partial(p, &hdr, (u16_t)sizeof(hdr), IP_HLEN);
	if (copied != sizeof(hdr)) {
		return 0;
	}
	if (hdr.type != ICMP_ER || hdr.code != 0 ||
	    hdr.id != lwip_htons((u16_t)PING_ID) ||
	    hdr.seqno != lwip_htons(ping_seq)) {
		return 0;
	}

	ping_replied = true;
	peer_log("ICMP echo reply from %s id=0x%04x seq=%u bytes=%u",
		 opt.ping_ip, (unsigned int)PING_ID,
		 (unsigned int)ping_seq,
		 (unsigned int)(p->tot_len - IP_HLEN));
	pbuf_free(p);
	return 1;
}

static bool start_ping(void)
{
	struct pbuf *p;
	struct icmp_echo_hdr *echo;
	u16_t len = (u16_t)(sizeof(struct icmp_echo_hdr) +
			    PING_PAYLOAD_LEN);
	u8_t *payload;
	u16_t i;
	err_t err;

	p = pbuf_alloc(PBUF_IP, len, PBUF_RAM);
	if (p == NULL || p->len != len || p->next != NULL) {
		if (p != NULL) {
			pbuf_free(p);
		}
		peer_log("FAIL: cannot allocate ICMP echo packet");
		return false;
	}
	echo = (struct icmp_echo_hdr *)p->payload;
	echo->type = ICMP_ECHO;
	echo->code = 0;
	echo->chksum = 0;
	echo->id = lwip_htons((u16_t)PING_ID);
	echo->seqno = lwip_htons(ping_seq);
	payload = (u8_t *)(echo + 1);
	for (i = 0; i < PING_PAYLOAD_LEN; i++) {
		payload[i] = (u8_t)i;
	}
	echo->chksum = inet_chksum(echo, len);

	err = raw_sendto(icmp_pcb, p, &ping_addr);
	pbuf_free(p);
	if (err != ERR_OK) {
		peer_log("FAIL: ICMP raw_sendto failed: %d", err);
		return false;
	}
	ping_sent = true;
	ping_sent_ms = monotonic_ms();
	peer_log("ICMP echo request to %s id=0x%04x seq=%u", opt.ping_ip,
		 (unsigned int)PING_ID, (unsigned int)ping_seq);
	return true;
}

static void note_error(bool *failed, const char *fmt, ...)
{
	va_list ap;
	char message[160];

	*failed = true;
	va_start(ap, fmt);
	vsnprintf(message, sizeof(message), fmt, ap);
	va_end(ap);
	peer_log("FAIL: %s", message);
}

static void tcp_flow_error(struct tcp_flow *flow, const char *fmt, ...)
{
	va_list ap;
	char message[160];

	flow->failed = true;
	va_start(ap, fmt);
	vsnprintf(message, sizeof(message), fmt, ap);
	va_end(ap);
	peer_log("FAIL: TCP flow %u: %s", flow->id, message);
}

#define udp_note_error(...) note_error(&udp_failed, __VA_ARGS__)

static bool tcp_any_failed(void)
{
	size_t i;

	for (i = 0; i < tcp_flow_count; i++) {
		if (tcp_flows[i].failed) {
			return true;
		}
	}
	return false;
}

static bool tcp_all_done(void)
{
	size_t i;

	for (i = 0; i < tcp_flow_count; i++) {
		if (!tcp_flows[i].done) {
			return false;
		}
	}
	return true;
}

static err_t tcp_connected_cb(void *arg, struct tcp_pcb *pcb, err_t err)
{
	struct tcp_flow *flow = arg;
	u16_t len = (u16_t)strlen(flow->send);
	err_t write_err;

	if (err != ERR_OK) {
		flow->pcb = NULL;
		tcp_flow_error(flow, "connect callback error: %d", err);
		return ERR_OK;
	}
	peer_log("TCP flow %u connected to %s; sending %u bytes", flow->id,
		 flow->target, (unsigned int)len);
	write_err = tcp_write(pcb, flow->send, len, TCP_WRITE_FLAG_COPY);
	if (write_err != ERR_OK) {
		tcp_flow_error(flow, "tcp_write failed: %d", write_err);
		return ERR_OK;
	}
	write_err = tcp_output(pcb);
	if (write_err != ERR_OK) {
		tcp_flow_error(flow, "tcp_output failed: %d", write_err);
	}
	return ERR_OK;
}

static err_t tcp_recv_cb(void *arg, struct tcp_pcb *pcb, struct pbuf *p,
			 err_t err)
{
	struct tcp_flow *flow = arg;
	size_t expected_len = strlen(flow->expect);
	u16_t total;

	if (flow->failed || flow->done) {
		if (p != NULL) {
			pbuf_free(p);
		}
		return ERR_OK;
	}
	if (err != ERR_OK) {
		if (p != NULL) {
			pbuf_free(p);
		}
		flow->pcb = NULL;
		tcp_flow_error(flow, "receive error: %d", err);
		return ERR_OK;
	}
	if (p == NULL) {
		if (flow->rx_len == expected_len &&
		    memcmp(flow->rx, flow->expect, expected_len) == 0) {
			err_t close_err = tcp_close(pcb);

			if (close_err != ERR_OK) {
				flow->pcb = NULL;
				tcp_flow_error(flow, "tcp_close failed: %d",
					       close_err);
				return ERR_OK;
			}
			flow->pcb = NULL;
			flow->done = true;
			peer_log("TCP reply matched flow=%u (%zu bytes); "
				 "host closed connection", flow->id, flow->rx_len);
		} else {
			(void)tcp_close(pcb);
			flow->pcb = NULL;
			tcp_flow_error(flow,
				       "reply mismatch (%zu bytes, expected %zu)",
				       flow->rx_len, expected_len);
		}
		return ERR_OK;
	}

	total = p->tot_len;
	tcp_recved(pcb, total);
	if (flow->rx_len + total > sizeof(flow->rx)) {
		pbuf_free(p);
		tcp_flow_error(flow, "reply is larger than %u bytes",
			       (unsigned int)sizeof(flow->rx));
		return ERR_OK;
	}
	pbuf_copy_partial(p, flow->rx + flow->rx_len, total, 0);
	flow->rx_len += total;
	pbuf_free(p);
	peer_log("TCP flow %u received %u bytes", flow->id,
		 (unsigned int)total);
	return ERR_OK;
}

static void tcp_err_cb(void *arg, err_t err)
{
	struct tcp_flow *flow = arg;

	if (flow->done || flow->failed) {
		return;
	}
	flow->pcb = NULL;
	tcp_flow_error(flow, "error callback: %d", err);
}

static bool start_tcp_flows(void)
{
	size_t i;

	for (i = 0; i < tcp_flow_count; i++) {
		struct tcp_flow *flow = &tcp_flows[i];
		err_t err;

		if (flow->started || flow->done || flow->failed) {
			continue;
		}
		flow->started = true;
		flow->started_ms = monotonic_ms();
		flow->pcb = tcp_new();
		if (flow->pcb == NULL) {
			tcp_flow_error(flow, "tcp_new failed");
			continue;
		}
		tcp_arg(flow->pcb, flow);
		tcp_err(flow->pcb, tcp_err_cb);
		tcp_recv(flow->pcb, tcp_recv_cb);
		err = tcp_connect(flow->pcb, &flow->addr, flow->port,
				  tcp_connected_cb);
		if (err != ERR_OK) {
			struct tcp_pcb *failed_pcb = flow->pcb;

			flow->pcb = NULL;
			tcp_flow_error(flow, "tcp_connect failed: %d", err);
			tcp_abort(failed_pcb);
			continue;
		}
		peer_log("TCP flow %u connecting to %s", flow->id,
			 flow->target);
	}
	return !tcp_any_failed();
}

static void udp_recv_cb(void *arg, struct udp_pcb *pcb, struct pbuf *p,
			const ip_addr_t *addr, u16_t port)
{
	size_t expected_len = strlen(opt.udp_expect);
	u16_t total;

	(void)arg;
	(void)pcb;

	if (p == NULL) {
		return;
	}
	if (udp_failed || udp_done || addr == NULL ||
	    !ip_addr_eq(addr, &udp_addr) || port != udp_port) {
		pbuf_free(p);
		return;
	}
	total = p->tot_len;
	if (total > sizeof(udp_rx)) {
		pbuf_free(p);
		udp_note_error("UDP reply is larger than %u bytes",
			       (unsigned int)sizeof(udp_rx));
		return;
	}
	if (total > 0) {
		pbuf_copy_partial(p, udp_rx, total, 0);
	}
	pbuf_free(p);
	peer_log("UDP received %u bytes", (unsigned int)total);
	if (total == expected_len &&
	    memcmp(udp_rx, opt.udp_expect, expected_len) == 0) {
		udp_done = true;
		peer_log("UDP reply matched (%zu bytes)", (size_t)total);
	} else {
		udp_note_error("UDP reply mismatch (%u bytes, expected %zu)",
			       (unsigned int)total, expected_len);
	}
}

static bool start_udp(void)
{
	struct pbuf *p;
	u16_t len = (u16_t)strlen(opt.udp_send);
	err_t err;

	if (udp_pcb == NULL) {
		udp_pcb = udp_new();
		if (udp_pcb == NULL) {
			peer_log("FAIL: udp_new failed");
			return false;
		}
		udp_recv(udp_pcb, udp_recv_cb, NULL);
		err = udp_bind(udp_pcb, IP_ADDR_ANY,
			       (u16_t)opt.udp_src_port);
		if (err != ERR_OK) {
			peer_log("FAIL: udp_bind failed: %d", err);
			return false;
		}
	}
	p = pbuf_alloc(PBUF_TRANSPORT, len, PBUF_RAM);
	if (p == NULL) {
		peer_log("FAIL: cannot allocate UDP packet");
		return false;
	}
	err = pbuf_take(p, opt.udp_send, len);
	if (err != ERR_OK) {
		pbuf_free(p);
		peer_log("FAIL: pbuf_take for UDP failed: %d", err);
		return false;
	}
	err = udp_sendto(udp_pcb, p, &udp_addr, udp_port);
	pbuf_free(p);
	if (err != ERR_OK) {
		peer_log("FAIL: udp_sendto failed: %d", err);
		return false;
	}
	udp_sent = true;
	udp_sent_ms = monotonic_ms();
	peer_log("UDP sent to %s (%u bytes)", opt.udp_target,
		 (unsigned int)len);
	return true;
}

static bool create_icmp_pcb(void)
{
	icmp_pcb = raw_new(IP_PROTO_ICMP);
	if (icmp_pcb == NULL) {
		peer_log("FAIL: raw_new(ICMP) failed");
		return false;
	}
	raw_recv(icmp_pcb, icmp_recv, NULL);
	if (raw_bind(icmp_pcb, IP_ADDR_ANY) != ERR_OK) {
		peer_log("FAIL: raw_bind(ICMP) failed");
		return false;
	}
	return true;
}

static bool setup_ppp(void)
{
	err_t err;

	ppp = pppos_create(&ppp_netif, ppp_output_cb, ppp_link_status_cb, NULL);
	if (ppp == NULL) {
		peer_log("FAIL: pppos_create failed");
		return false;
	}
	ppp_set_ipcp_ouraddr(ppp, &local_addr);
	ppp_set_ipcp_hisaddr(ppp, &remote_addr);
	ppp_set_neg_pcomp(ppp, 0);
	ppp_set_neg_accomp(ppp, 0);
	ppp->settings.lcp_echo_interval = (u8_t)opt.lcp_echo_interval;
	ppp->settings.lcp_echo_fails = (u8_t)opt.lcp_echo_fails;
	ppp_set_default(ppp);
	ppp_set_notify_phase_callback(ppp, ppp_phase_cb);
	err = ppp_connect(ppp, 0);
	if (err != ERR_OK) {
		peer_log("FAIL: ppp_connect failed: %d", err);
		return false;
	}
	peer_log("configured local=%s remote=%s", opt.local_ip, opt.remote_ip);
	return true;
}

int main(int argc, char **argv)
{
	uint64_t deadline;
	int exit_code = 1;

	if (!parse_options(argc, argv)) {
		return 2;
	}
	signal(SIGPIPE, SIG_IGN);
	srand((unsigned int)time(NULL) ^ (unsigned int)getpid());
	lwip_init();

	if (!create_icmp_pcb() || !setup_ppp()) {
		return 2;
	}

	deadline = monotonic_ms() + (uint64_t)opt.timeout_s * 1000ULL;
	for (;;) {
		struct pollfd pfd = {
			.fd = STDIN_FILENO,
			.events = POLLIN,
		};
		int poll_result;

		sys_check_timeouts();

		if (ipcp_error || tcp_any_failed() || udp_failed) {
			break;
		}
		if (ppp_failed) {
			if (opt.wait_link_loss_s > 0 && hold_started &&
			    link_lost && !close_sent) {
				uint64_t elapsed = link_lost_ms - hold_started_ms;
				uint64_t limit =
					(uint64_t)opt.wait_link_loss_s * 1000ULL;

				if (elapsed <= limit) {
					peer_log("PASS: link lost err=%d after %.1f s",
						 link_error,
						 (double)elapsed / 1000.0);
					exit_code = 0;
				} else {
					peer_log("FAIL: link lost after %.1f s "
						 "(limit %u s)",
						 (double)elapsed / 1000.0,
						 opt.wait_link_loss_s);
				}
			}
			break;
		}
		if (ipcp_up && !ping_sent && !start_ping()) {
			break;
		}
		if (ping_sent && !ping_replied &&
		    monotonic_ms() - ping_sent_ms > PING_TIMEOUT_MS) {
			peer_log("FAIL: ICMP echo timeout");
			break;
		}
		if (ping_replied && opt.udp_target != NULL && !udp_sent &&
		    !udp_done && !udp_failed) {
			if (!start_udp()) {
				break;
			}
		}
		if (udp_sent && !udp_done && !udp_failed &&
		    monotonic_ms() - udp_sent_ms > UDP_TIMEOUT_MS) {
			peer_log("FAIL: UDP reply timeout");
			break;
		}
		if (ping_replied && (opt.udp_target == NULL || udp_done) &&
		    tcp_flow_count > 0 && !tcp_started) {
			tcp_started = true;
			if (!start_tcp_flows()) {
				break;
			}
		}
		if (tcp_started) {
			uint64_t now = monotonic_ms();
			size_t i;

			for (i = 0; i < tcp_flow_count; i++) {
				struct tcp_flow *flow = &tcp_flows[i];

				if (!flow->started || flow->done ||
				    flow->failed) {
					continue;
				}
				if (now - flow->started_ms > TCP_TIMEOUT_MS) {
					tcp_flow_error(flow,
						       "timeout waiting for reply");
					break;
				}
			}
			if (tcp_any_failed()) {
				break;
			}
		}
		bool flows_done = ipcp_up && ping_replied &&
			(opt.udp_target == NULL || udp_done) &&
			(tcp_flow_count == 0 || tcp_all_done());
		bool hold_mode = opt.hold_s > 0 || opt.wait_link_loss_s > 0;

		if (flows_done && hold_mode && !hold_started) {
			hold_started = true;
			hold_started_ms = monotonic_ms();
			if (opt.hold_s > 0) {
				peer_log("holding link open for %u s", opt.hold_s);
			} else {
				peer_log("waiting up to %u s for PPP link loss",
					 opt.wait_link_loss_s);
			}
		}
		if (hold_started) {
			uint64_t elapsed = monotonic_ms() - hold_started_ms;

			if (opt.hold_s > 0 &&
			    elapsed >= (uint64_t)opt.hold_s * 1000ULL) {
				peer_log("PASS: hold complete after %u s",
					 opt.hold_s);
				exit_code = 0;
				break;
			}
			if (opt.wait_link_loss_s > 0 &&
			    elapsed >=
			    (uint64_t)opt.wait_link_loss_s * 1000ULL) {
				peer_log("FAIL: timeout waiting for PPP link "
					 "loss after %u s",
					 opt.wait_link_loss_s);
				break;
			}
		}

		if (flows_done && opt.terminate && !close_sent) {
			err_t close_err;

			close_sent = true;
			close_err = ppp_close(ppp, 0);
			if (close_err != ERR_OK) {
				peer_log("FAIL: ppp_close failed: %d", close_err);
				break;
			}
			peer_log("PPP close requested");
		}
		if (flows_done && !hold_mode &&
		    (!opt.terminate || ppp_closed)) {
			exit_code = 0;
			break;
		}
		if (monotonic_ms() >= deadline) {
			peer_log("FAIL: timeout (ipcp_up=%d ping=%d udp_done=%d "
				 "tcp_started=%d tcp_done=%d ppp_closed=%d)",
				 ipcp_up ? 1 : 0, ping_replied ? 1 : 0,
				 udp_done ? 1 : 0, tcp_started ? 1 : 0,
				 tcp_all_done() ? 1 : 0, ppp_closed ? 1 : 0);
			break;
		}

		poll_result = poll(&pfd, 1, 10);
		if (poll_result < 0) {
			if (errno == EINTR) {
				continue;
			}
			peer_log("FAIL: poll failed: %s", strerror(errno));
			break;
		}
		if (poll_result > 0 &&
		    (pfd.revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
			uint8_t buffer[512];
			ssize_t count = read(STDIN_FILENO, buffer,
					     sizeof(buffer));

			if (count < 0) {
				if (errno == EINTR || errno == EAGAIN) {
					continue;
				}
				peer_log("FAIL: stdin read failed: %s",
					 strerror(errno));
				break;
			}
			if (count == 0) {
				peer_log("FAIL: PPP input closed");
				break;
			}
			pppos_input(ppp, buffer, (int)count);
		}
	}

	if (exit_code == 0) {
		peer_log("PASS: local=%s remote=%s ping=reply tcp=%s udp=%s "
			 "terminate=%s", opt.local_ip, opt.remote_ip,
			 tcp_flow_count > 0 ? "reply" : "skipped",
			 opt.udp_target != NULL ? "reply" : "skipped",
			 opt.terminate ? "closed" : "no");
	}
	return exit_code;
}
