/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

/**
 * @file netprobe.c
 * @brief Bounded TCP reachability probe and probe-thread request handling.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/socket.h>
#include <zephyr/sys/fdtable.h>

#include "at_parser.h"
#include "netprobe.h"
#include "str_util.h"

LOG_MODULE_REGISTER(esp_ppp_netprobe, CONFIG_LOG_DEFAULT_LEVEL);

/* Worst-case probe-thread stack budget is 1008 B (thread entry 32, probe 64,
 * socket chain 704, logging 208). 2048 B leaves roughly 1 KB of margin.
 */
#define NETPROBE_STACK_SIZE 2048U

K_THREAD_STACK_DEFINE(netprobe_stack, NETPROBE_STACK_SIZE);
static struct k_thread netprobe_thread_data;

static struct k_sem request_sem;
static char request_ip[AT_PARSER_MAX_IP_LEN + 1U];
static uint16_t request_port;

/* One in-flight probe: the AT thread starts it, the probe thread finishes it,
 * and the AT thread takes the result. A probe that is RUNNING or DONE owns
 * the flight, so attempts to start another answer BUSY without waiting.
 */
static K_MUTEX_DEFINE(flight_lock);
static struct netprobe_flight flight;
static netprobe_done_cb_t done_callback;
static bool netprobe_initialized;

/* Map a probe result to wire reason text; never NULL. */
const char *netprobe_reason_str(enum netprobe_reason reason)
{
	switch (reason)
	{
	case NETPROBE_OK:
		return "OK";
	case NETPROBE_NO_IP:
		return "NO_IP";
	case NETPROBE_NO_GATEWAY:
		return "NO_GATEWAY";
	case NETPROBE_CONNECT_TIMEOUT:
		return "CONNECT_TIMEOUT";
	case NETPROBE_CONNECT_REFUSED:
		return "CONNECT_REFUSED";
	case NETPROBE_CONNECT_FAILED:
	default:
		return "CONNECT_FAILED";
	}
}

/* Map a socket errno to a probe result reason; 0 maps to OK. */
enum netprobe_reason netprobe_reason_from_errno(int err)
{
	switch (err)
	{
	case 0:
		return NETPROBE_OK;
	case ECONNREFUSED:
		return NETPROBE_CONNECT_REFUSED;
	case ETIMEDOUT:
		return NETPROBE_CONNECT_TIMEOUT;
	default:
		return NETPROBE_CONNECT_FAILED;
	}
}

/**
 * @brief Check Wi-Fi interface IPv4 and gateway readiness.
 *
 * @return NETPROBE_OK when ready, NETPROBE_NO_IP without an IPv4 address, or
 * NETPROBE_NO_GATEWAY when no default gateway is set.
 */
static enum netprobe_reason check_interface(void)
{
	struct net_if *iface = net_if_get_wifi_sta();
	struct net_in_addr gw;

	if (iface == NULL ||
		net_if_ipv4_get_global_addr(iface, NET_ADDR_PREFERRED) == NULL)
	{
		return NETPROBE_NO_IP;
	}

	/* The interface getter returns the unspecified address when DHCP set
	 * no router.
	 */
	gw = net_if_ipv4_get_gw(iface);
	if (net_ipv4_is_addr_unspecified(&gw))
	{
		return NETPROBE_NO_GATEWAY;
	}

	return NETPROBE_OK;
}

/* Connect to an IPv4 target with a bounded TCP connect. */
enum netprobe_reason netprobe_connect(const char *ip, uint16_t port)
{
	struct net_sockaddr_in addr;
	struct zsock_pollfd fds;
	net_socklen_t err_len;
	enum netprobe_reason reason;
	int flags;
	int fd;
	int err = 0;
	int ret;

	if (ip == NULL)
	{
		return NETPROBE_CONNECT_FAILED;
	}

	reason = check_interface();
	if (reason != NETPROBE_OK)
	{
		return reason;
	}

	memset(&addr, 0, sizeof(addr));
	addr.sin_family = NET_AF_INET;
	addr.sin_port = net_htons(port);
	if (zsock_inet_pton(NET_AF_INET, ip, &addr.sin_addr) != 1)
	{
		return NETPROBE_CONNECT_FAILED;
	}

	fd = zsock_socket(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	if (fd < 0)
	{
		return netprobe_reason_from_errno(errno);
	}

	/* Non-blocking connect: zsock_poll() below is the 3 s bound. The
	 * blocking connect path would use CONFIG_NET_SOCKETS_CONNECT_TIMEOUT.
	 */
	flags = zsock_fcntl(fd, ZVFS_F_GETFL, 0);
	if (flags < 0 ||
		zsock_fcntl(fd, ZVFS_F_SETFL, flags | ZVFS_O_NONBLOCK) < 0)
	{
		reason = netprobe_reason_from_errno(errno);
		(void)zsock_close(fd);
		return reason;
	}

	ret = zsock_connect(fd, (const struct net_sockaddr *)&addr,
						sizeof(addr));
	if (ret < 0 && errno != EINPROGRESS && errno != EALREADY)
	{
		reason = netprobe_reason_from_errno(errno);
		(void)zsock_close(fd);
		return reason;
	}

	fds.fd = fd;
	fds.events = ZSOCK_POLLOUT;
	fds.revents = 0;

	ret = zsock_poll(&fds, 1, NETPROBE_BOUND_MS);
	if (ret == 0)
	{
		reason = NETPROBE_CONNECT_TIMEOUT;
	}
	else if (ret < 0)
	{
		reason = netprobe_reason_from_errno(errno);
	}
	else
	{
		err_len = sizeof(err);
		ret = zsock_getsockopt(fd, ZSOCK_SOL_SOCKET, ZSOCK_SO_ERROR,
							   &err, &err_len);
		if (ret < 0)
		{
			reason = netprobe_reason_from_errno(errno);
		}
		else
		{
			reason = netprobe_reason_from_errno(err);
		}
	}

	(void)zsock_close(fd);

	return reason;
}

/**
 * @brief Probe-thread main loop.
 *
 * Waits for one target, runs the bounded connect, publishes the result to the
 * flight slot, and invokes the completion callback.
 *
 * @param arg1 Unused thread argument.
 * @param arg2 Unused thread argument.
 * @param arg3 Unused thread argument.
 */
static void netprobe_thread(void *arg1, void *arg2, void *arg3)
{
	enum netprobe_reason reason;

	ARG_UNUSED(arg1);
	ARG_UNUSED(arg2);
	ARG_UNUSED(arg3);

	for (;;)
	{
		(void)k_sem_take(&request_sem, K_FOREVER);

		reason = netprobe_connect(request_ip, request_port);
		LOG_INF("AT+NETTEST %s:%u -> %s", request_ip,
				(unsigned int)request_port,
				netprobe_reason_str(reason));

		k_mutex_lock(&flight_lock, K_FOREVER);
		(void)netprobe_flight_finish(&flight, reason);
		k_mutex_unlock(&flight_lock);

		/* The result is in the slot before the modem side is told. */
		if (done_callback != NULL)
		{
			done_callback();
		}
	}
}

/* Initialize probe synchronization, flight state, and the probe thread;
 * idempotent.
 */
void netprobe_init(void)
{
	if (netprobe_initialized)
	{
		return;
	}

	k_sem_init(&request_sem, 0, 1);
	netprobe_flight_reset(&flight);

	k_thread_create(&netprobe_thread_data, netprobe_stack,
					K_THREAD_STACK_SIZEOF(netprobe_stack),
					netprobe_thread, NULL, NULL, NULL,
					K_PRIO_PREEMPT(CONFIG_ESP_PPP_AT_THREAD_PRIORITY), 0,
					K_NO_WAIT);
	k_thread_name_set(&netprobe_thread_data, "netprobe");

	netprobe_initialized = true;
	return;
}

/* Register the completion callback invoked on the probe thread. */
void netprobe_set_done_callback(netprobe_done_cb_t callback)
{
	done_callback = callback;
}

/* Hand one target to the probe thread and return immediately. Copies ip into
 * the request slot before signaling the probe thread; fails when a probe is
 * RUNNING or its DONE result has not been taken.
 */
bool netprobe_start(const char *ip, uint16_t port)
{
	bool started;

	if (ip == NULL || ip[0] == '\0')
	{
		return false;
	}

	k_mutex_lock(&flight_lock, K_FOREVER);

	started = netprobe_flight_begin(&flight);
	if (started)
	{
		str_util_copy(request_ip, sizeof(request_ip), ip);
		request_port = port;
	}

	k_mutex_unlock(&flight_lock);

	if (started)
	{
		k_sem_give(&request_sem);
	}

	return started;
}

/* Check whether a probe is in flight or has an untaken result. */
bool netprobe_is_busy(void)
{
	bool busy;

	k_mutex_lock(&flight_lock, K_FOREVER);
	busy = flight.state != NETPROBE_IDLE;
	k_mutex_unlock(&flight_lock);

	return busy;
}

/* Take a finished result and return the flight to IDLE. */
bool netprobe_take_result(enum netprobe_reason *reason)
{
	bool taken;

	k_mutex_lock(&flight_lock, K_FOREVER);
	taken = netprobe_flight_take(&flight, reason);
	k_mutex_unlock(&flight_lock);

	return taken;
}
