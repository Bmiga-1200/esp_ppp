/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Minimal lwIP options for the host-side PPP test peer (VS-LP;
 * tests/lwip-peer/).
 *
 * Enables the NO_SYS raw APIs, IPv4, TCP, UDP and ICMP, and client-side PPPoS
 * with link-phase notification for the VS-LP interop proof. Ethernet, DHCP,
 * IPv6, PPP authentication and compression are disabled for the single
 * stdin/stdout transport.
 */
#ifndef LWIP_LWIPOPTS_H
#define LWIP_LWIPOPTS_H

#define NO_SYS 1
#define SYS_LIGHTWEIGHT_PROT 0
#define LWIP_SOCKET 0
#define LWIP_NETCONN 0
#define LWIP_NETIF_API 0

#define LWIP_IPV4 1
#define LWIP_IPV6 0
#define LWIP_ARP 0
#define LWIP_ETHERNET 0
#define LWIP_DHCP 0
#define LWIP_AUTOIP 0
#define LWIP_IGMP 0
#define LWIP_DNS 0
#define LWIP_UDP 1
#define LWIP_TCP 1
#define LWIP_RAW 1
#define LWIP_ICMP 1
#define LWIP_SNMP 0
#define MIB2_STATS 0
#define LWIP_STATS 0
#define LWIP_STATS_DISPLAY 0
#define IP_FORWARD 0
#define IP_REASSEMBLY 0
#define IP_FRAG 0
#define LWIP_NETIF_STATUS_CALLBACK 0
#define LWIP_NETIF_LINK_CALLBACK 0
#define LWIP_NETIF_HOSTNAME 0
#define LWIP_COMPAT_SOCKETS 0
#define LWIP_HAVE_LOOPIF 0
#define LWIP_NETIF_LOOPBACK 0

#define MEM_ALIGNMENT 4U
#define MEM_SIZE (32 * 1024)
#define MEMP_NUM_PBUF 32
#define MEMP_NUM_RAW_PCB 2
#define MEMP_NUM_UDP_PCB 4
#define MEMP_NUM_TCP_PCB 12
#define MEMP_NUM_TCP_PCB_LISTEN 1
#define MEMP_NUM_TCP_SEG 32
#define PBUF_POOL_SIZE 32
#define PBUF_POOL_BUFSIZE 1600
#define TCP_MSS 1460
#define TCP_WND (4 * TCP_MSS)
#define TCP_SND_BUF (4 * TCP_MSS)
#define TCP_SND_QUEUELEN (4 * (TCP_SND_BUF) / (TCP_MSS))
#define TCP_QUEUE_OOSEQ 0
#define TCP_LISTEN_BACKLOG 1

#define PPP_SUPPORT 1
#define PPPOS_SUPPORT 1
#define PPP_IPV4_SUPPORT 1
#define PPP_IPV6_SUPPORT 0
#define PPPOE_SUPPORT 0
#define PPPOL2TP_SUPPORT 0
#define PPP_SERVER 0
#define PPP_NOTIFY_PHASE 1
#define PPP_FCS_TABLE 1
#define PPP_DEBUG LWIP_DBG_OFF
#define PRINTPKT_SUPPORT 0
#define PAP_SUPPORT 0
#define CHAP_SUPPORT 0
#define MSCHAP_SUPPORT 0
#define EAP_SUPPORT 0
#define CCP_SUPPORT 0
#define ECP_SUPPORT 0
#define MPPE_SUPPORT 0
#define VJ_SUPPORT 0
#define DEMAND_SUPPORT 0
#define LQR_SUPPORT 0
#define CBCP_SUPPORT 0
#define LCP_ECHOINTERVAL 0
#define PPP_MAXIDLEFLAG 100

void lwip_peer_platform_assert(const char *msg, int line);
void lwip_peer_platform_diag(const char *fmt, ...);

#undef LWIP_PLATFORM_ASSERT
#undef LWIP_PLATFORM_DIAG
#define LWIP_PLATFORM_ASSERT(x) lwip_peer_platform_assert((x), __LINE__)
#define LWIP_PLATFORM_DIAG(x) lwip_peer_platform_diag x

#endif /* LWIP_LWIPOPTS_H */
