/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

/**
 * @file modem_control.c
 * @brief Modem command thread and AT command processing.
 *
 * The command thread owns the authoritative modem FSM, line input, Wi-Fi
 * state flags, and action execution. ISR, probe, PPP, and Wi-Fi callbacks only
 * post events to the command thread, which dispatches them in a fixed order:
 * boot join, Wi-Fi results, probe result, then RX bytes.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/net_if.h>

#include "at_parser.h"
#include "cred_store.h"
#include "led.h"
#include "modem_control.h"
#include "modem_fsm.h"
#include "modem_uart.h"
#include "nat.h"
#include "netprobe.h"
#include "ppp_server.h"
#include "wifi_sta.h"

LOG_MODULE_REGISTER(esp_ppp_modem_control, CONFIG_LOG_DEFAULT_LEVEL);

/* start_ppp() holds k_sched_lock() across PPP start, the CONNECT write, and
 * input reset so PPP workqueue/LCP TX cannot preempt earlier. The lock only
 * stops preemption on the current CPU, so the PPP/UART handoff requires a
 * single-CPU (UP) build.
 */
BUILD_ASSERT(!IS_ENABLED(CONFIG_SMP),
			 "PPP/UART handoff requires a single-CPU (UP) build");

#define CONTROL_EVENT_RX BIT(0)
#define CONTROL_EVENT_WIFI_JOINED BIT(1)
#define CONTROL_EVENT_WIFI_EXHAUSTED BIT(2)
#define CONTROL_EVENT_PHASE_DEAD BIT(3)
#define CONTROL_EVENT_BOOT_JOIN BIT(4)
#define CONTROL_EVENT_NETTEST_DONE BIT(5)
#define CONTROL_EVENT_ALL                                      \
	(CONTROL_EVENT_RX | CONTROL_EVENT_WIFI_JOINED |            \
	 CONTROL_EVENT_WIFI_EXHAUSTED | CONTROL_EVENT_PHASE_DEAD | \
	 CONTROL_EVENT_BOOT_JOIN | CONTROL_EVENT_NETTEST_DONE)

#ifdef CONFIG_ZTEST
/* A shorter join deadline under CONFIG_ZTEST keeps ztest cases fast; production
 * uses the driver- and DHCP-bounded Wi-Fi join deadline.
 */
#define JOIN_DEADLINE_MS 200U
#else
#define JOIN_DEADLINE_MS WIFI_STA_JOIN_DEADLINE_MS
#endif

static char line[AT_PARSER_MAX_LINE_LEN];
static size_t line_len;
static bool line_overflow;

static struct modem_fsm fsm;
static struct cred_store cred_store;

static bool wifi_up;
static bool wifi_joining;
static bool ppp_lost;

static struct k_event uart_events;

K_THREAD_STACK_DEFINE(modem_control_stack, CONFIG_ESP_PPP_AT_THREAD_STACK_SIZE);
static struct k_thread modem_control_thread_data;

static void modem_control_rx_notify(void);
static void modem_control_nettest_done(void);
static void run_actions(const struct modem_fsm_output *output);

/**
 * @brief Write one AT response line to the modem UART.
 *
 * Appends CRLF after @p text.
 *
 * @param text NUL-terminated response text.
 */
static void send_response(const char *text)
{
	modem_uart_write(text, strlen(text));
	modem_uart_write("\r\n", 2U);
}

/**
 * @brief Clear RX ring, line parser state, and pending RX notification.
 */
static void reset_input(void)
{
	modem_uart_rx_reset();
	line_len = 0U;
	line_overflow = false;
	k_event_clear(&uart_events, CONTROL_EVENT_RX);
}

/**
 * @brief Map a Wi-Fi failure stage to a modem join reason.
 *
 * @param stage Last Wi-Fi station stage.
 * @return DHCP for a DHCP stall, TIMEOUT for a driver connect timeout, and
 * ASSOC for association or unknown stages.
 */
static enum modem_join_reason join_reason_from_stage(enum wifi_sta_stage stage)
{
	switch (stage)
	{
	case WIFI_STA_STAGE_DHCP:
		return MODEM_JOIN_REASON_DHCP;
	case WIFI_STA_STAGE_TIMEOUT:
		return MODEM_JOIN_REASON_TIMEOUT;
	case WIFI_STA_STAGE_ASSOC:
	case WIFI_STA_STAGE_NONE:
	default:
		return MODEM_JOIN_REASON_ASSOC;
	}
}

/**
 * @brief Best-effort persistence of a newly joined credential pair.
 *
 * A failed save is logged with the SSID and error code but does not fail the
 * active join. The session uses the joined pair, while the previous stored
 * pair remains for reboot or AT+CWJAP="" until a later save succeeds.
 *
 * @param ssid Joined SSID.
 * @param psk Joined PSK.
 */
static void store_credentials(const char *ssid, const char *psk)
{
	int ret = cred_store_commit(&cred_store, ssid, psk);

	if (ret < 0)
	{
		/* Best-effort persistence: a failed save does not fail the active
		 * join. The previous stored pair remains durable for the next
		 * boot or AT+CWJAP="" until a later save succeeds.
		 */
		LOG_ERR("credentials not persisted for SSID %s: %d; join continues, previous stored pair remains for reboot or AT+CWJAP=\"\"",
				ssid, ret);
	}
}

/**
 * @brief Load persisted credentials, with an optional dev-only fallback.
 *
 * Initializes the credential store with the Settings backend and loads the
 * stored pair. When the store is empty and CONFIG_ESP_PPP_DEV_SSID is set,
 * applies the Kconfig pair in RAM without persisting it.
 */
static void load_credentials(void)
{
	int ret;

	cred_store_init(&cred_store, cred_store_settings_ops());
	ret = cred_store_load(&cred_store);
	if (ret < 0)
	{
		LOG_WRN("no stored credentials: %d", ret);
	}

	if (cred_store_get(&cred_store)->present)
	{
		LOG_INF("stored credentials for SSID %s",
				cred_store_get(&cred_store)->ssid);
	}
	else if (CONFIG_ESP_PPP_DEV_SSID[0] != '\0')
	{
		/* Dev-only fallback: RAM only, never persisted. */
		cred_store_set_volatile(&cred_store, CONFIG_ESP_PPP_DEV_SSID,
								CONFIG_ESP_PPP_DEV_PSK);
		LOG_INF("dev credentials for SSID %s",
				CONFIG_ESP_PPP_DEV_SSID);
	}
}

/**
 * @brief Refresh the status LED from the current modem state.
 */
static void led_refresh(void)
{
	bool ppp_up = modem_fsm_state(&fsm) == MODEM_FSM_DATA;

	led_set_state(led_logic_state(wifi_up, ppp_up, ppp_lost));
}

/**
 * @brief Build the FSM world view from command-thread state.
 *
 * @param world Destination world structure.
 */
static void fill_world(struct modem_fsm_world *world)
{
	memset(world, 0, sizeof(*world));
	world->wifi_up = wifi_up;
	world->wifi_joining = wifi_joining;
	/* RUNNING and an untaken DONE result both own the flight. */
	world->nettest_running = netprobe_is_busy();
	world->stored = *cred_store_get(&cred_store);
}

/**
 * @brief Start or replace a Wi-Fi join.
 *
 * Disconnects any active attempt, clears stale Wi-Fi flags and events,
 * requests the new join, and arms the FSM deadline on success. An immediate
 * driver error completes the FSM join as an association failure.
 *
 * @param ssid SSID to join.
 * @param psk PSK, or empty for an open network.
 */
static void start_join(const char *ssid, const char *psk)
{
	struct modem_fsm_output output;
	int ret;

	if (wifi_up || wifi_joining)
	{
		(void)wifi_sta_disconnect_iface();
	}

	wifi_up = false;
	wifi_joining = false;
	ppp_lost = false;

	/* A late result from the previous attempt must not resolve this join. */
	k_event_clear(&uart_events,
				  CONTROL_EVENT_WIFI_JOINED |
					  CONTROL_EVENT_WIFI_EXHAUSTED);

	LOG_INF("WiFi join requested for SSID %s", ssid);
	led_refresh();

	ret = wifi_sta_join(ssid, psk);
	if (ret < 0)
	{
		LOG_ERR("WiFi join request failed: %d", ret);
		modem_fsm_join_failed(&fsm, MODEM_JOIN_REASON_ASSOC, &output);
		LOG_ERR("WiFi join failed at stage %s",
				modem_fsm_join_reason_str(&fsm));
		run_actions(&output);
		return;
	}

	wifi_joining = true;

	/* The driver does not bound the wait for DHCP, so the FSM does. */
	modem_fsm_join_deadline_arm(&fsm, k_uptime_get(), JOIN_DEADLINE_MS);
}

/**
 * @brief Start PPP for an ATD request and enter DATA mode.
 *
 * Holds the scheduler lock across ppp_server_start(), the CONNECT write, and
 * input reset so queued PPP transmit work cannot write LCP bytes before
 * CONNECT. A start failure logs the error and sends ERROR without entering
 * DATA mode.
 */
static void start_ppp(void)
{
	struct modem_fsm_output output;
	int ret;

	/* ppp_server_start() switches the UART and queues LCP open work on the
	 * net_mgmt workqueue. The interface is normally down here, so the start
	 * call does not block. Hold the scheduler so the PPP TX work cannot
	 * write LCP bytes before CONNECT reaches the peer. This is safe only on
	 * single-CPU builds (guarded by the BUILD_ASSERT above): k_sched_lock()
	 * does not stop another CPU from preempting or running PPP TX.
	 */
	k_sched_lock();
	ret = ppp_server_start();
	if (ret < 0)
	{
		k_sched_unlock();
		LOG_ERR("failed to start PPP: %d", ret);
		send_response(MODEM_RESPONSE_ERROR);
		return;
	}

	send_response(MODEM_RESPONSE_CONNECT);
	reset_input();
	k_sched_unlock();

	modem_fsm_event(&fsm, MODEM_EVENT_CONNECT_DONE, &output);
	ppp_lost = false;
	led_refresh();
	run_actions(&output);
}

/**
 * @brief Return the UART to command mode after a PPP session.
 *
 * Stops RX, resets parser and ring state, then restarts RX.
 */
static void reclaim_uart(void)
{
	modem_uart_rx_stop();
	reset_input();
	modem_uart_rx_start();
}

/**
 * @brief Hand one reachability probe to the probe thread.
 *
 * Never touches PPP or NAT state. A refused start is guarded with BUSY even
 * though the FSM normally rejects busy requests earlier.
 *
 * @param ip Target IPv4 dotted-quad text.
 * @param port Target TCP port.
 */
static void run_nettest(const char *ip, uint16_t port)
{
	if (!netprobe_start(ip, port))
	{
		/* The FSM answers BUSY before this point; this is a guard. */
		send_response(MODEM_RESPONSE_BUSY);
	}
}

/**
 * @brief Execute FSM output actions in order.
 *
 * @param output Action list from a modem FSM transition.
 */
static void run_actions(const struct modem_fsm_output *output)
{
	size_t i;

	for (i = 0U; i < output->count; i++)
	{
		const struct modem_action *action = &output->actions[i];

		switch (action->type)
		{
		case MODEM_ACTION_SEND:
			send_response(action->text);
			break;
		case MODEM_ACTION_JOIN:
			start_join(action->ssid, action->psk);
			break;
		case MODEM_ACTION_START_PPP:
			start_ppp();
			break;
		case MODEM_ACTION_RECLAIM_UART:
			reclaim_uart();
			break;
		case MODEM_ACTION_STORE_CREDENTIALS:
			store_credentials(action->ssid, action->psk);
			break;
		case MODEM_ACTION_NETTEST:
			run_nettest(action->nettest_ip, action->nettest_port);
			break;
		default:
			break;
		}
	}
}

/**
 * @brief Parse and execute one completed AT command line.
 *
 * A line overflow, empty line, or parse error answers ERROR. An AT+CWJAP?
 * query samples association, IPv4 status, and gateway before invoking the FSM.
 */
static void process_line(void)
{
	struct at_command command;
	struct modem_fsm_world world;
	struct modem_fsm_output output;

	if (line_overflow)
	{
		line_overflow = false;
		line_len = 0U;
		send_response(MODEM_RESPONSE_ERROR);
		return;
	}

	if (line_len == 0U)
	{
		send_response(MODEM_RESPONSE_ERROR);
		return;
	}

	if (at_parse_line(line, line_len, &command) != AT_PARSE_OK)
	{
		line_len = 0U;
		send_response(MODEM_RESPONSE_ERROR);
		return;
	}

	line_len = 0U;

	fill_world(&world);

	if (command.type == AT_COMMAND_JOIN_QUERY)
	{
		bool associated = false;
		bool ip_up = false;

		/* A driver that cannot answer leaves both fields false. */
		if (wifi_sta_query(&associated, &ip_up) == 0)
		{
			world.wifi_associated = associated;
			world.wifi_ip_up = ip_up;
		}

		/* Third field (docs/05-interface-specification.md): 0.0.0.0 when there is none. */
		(void)wifi_sta_gateway(world.wifi_gw, sizeof(world.wifi_gw));
	}

	modem_fsm_command(&fsm, &command, &world, &output);
	run_actions(&output);
}

/**
 * @brief Consume one received byte in the AT line assembler.
 *
 * Echoes the byte according to FSM echo state, accumulates line bytes until
 * CR, ignores LF, and invokes process_line() on CR. A line that exceeds the
 * buffer sets an overflow flag that yields ERROR on the next completion.
 *
 * @param byte Received byte.
 */
static void handle_rx_byte(uint8_t byte)
{
	if (modem_fsm_echo_enabled(&fsm))
	{
		if (byte == '\r')
		{
			modem_uart_write("\r\n", 2U);
		}
		else if (byte != '\n')
		{
			char echoed = (char)byte;

			modem_uart_write(&echoed, 1U);
		}
	}

	if (byte == '\r')
	{
		process_line();
		return;
	}

	if (byte == '\n')
	{
		return;
	}

	if (line_len < sizeof(line))
	{
		line[line_len++] = (char)byte;
	}
	else
	{
		line_overflow = true;
	}
}

/**
 * @brief Drain all currently buffered UART bytes into the line parser.
 *
 * A pending RX ring overflow first resets line state and marks the line
 * overflowed. Reads stop when the ring is empty.
 */
static void drain_rx(void)
{
	uint8_t byte;

	if (modem_uart_rx_overflow_take())
	{
		line_len = 0U;
		line_overflow = true;
	}

	while (modem_uart_read(&byte) == 1)
	{
		handle_rx_byte(byte);
	}
}

/**
 * @brief Handle a successful Wi-Fi join event on the command thread.
 */
static void handle_wifi_joined(void)
{
	struct modem_fsm_output output;

	wifi_up = true;
	wifi_joining = false;
	ppp_lost = false;
	LOG_INF("WiFi joined");

	if (modem_fsm_state(&fsm) == MODEM_FSM_JOINING)
	{
		modem_fsm_event(&fsm, MODEM_EVENT_JOIN_OK, &output);
		run_actions(&output);
	}

	led_refresh();
}

/**
 * @brief Handle Wi-Fi join exhaustion on the command thread.
 *
 * Maps the last Wi-Fi stage to the FSM failure reason, emits the join failure
 * reply when in JOINING, and updates the LED.
 */
static void handle_wifi_exhausted(void)
{
	struct modem_fsm_output output;

	wifi_up = false;
	wifi_joining = false;
	ppp_lost = false;

	if (modem_fsm_state(&fsm) == MODEM_FSM_JOINING)
	{
		modem_fsm_join_failed(&fsm,
							  join_reason_from_stage(wifi_sta_last_stage()),
							  &output);
		LOG_ERR("WiFi join failed at stage %s",
				modem_fsm_join_reason_str(&fsm));
		run_actions(&output);
	}

	led_refresh();
}

/**
 * @brief Run the initial stored-credential join if credentials exist.
 */
static void handle_boot_join(void)
{
	struct modem_fsm_world world;
	struct modem_fsm_output output;

	if (!cred_store_get(&cred_store)->present)
	{
		return;
	}

	fill_world(&world);

	modem_fsm_boot_join(&fsm, &world, &output);
	run_actions(&output);
}

/**
 * @brief Handle a PPP PHASE_DEAD event on the command thread.
 *
 * Ignored outside DATA mode. In DATA mode it stops UART RX and drains the
 * hardware FIFO, removes NAT state, brings the PPP interface down, returns the
 * FSM to COMMAND mode, emits NO CARRIER, and reclaims the UART.
 *
 * @return True when the event was handled in DATA mode, false when ignored.
 */
static bool handle_phase_dead(void)
{
	struct modem_fsm_output output;
	int ret;
	bool in_data = modem_fsm_state(&fsm) == MODEM_FSM_DATA;

	if (!in_data)
	{
		LOG_DBG("ignoring stray PHASE_DEAD outside DATA");
		return false;
	}

	/* Stop UART RX and drain the hardware FIFO before teardown. Only DATA
	 * owns the PPP UART, so a stray PHASE_DEAD in COMMAND mode must not
	 * disturb command-mode RX.
	 *
	 * The pinned PPP driver does not reset its static rx_ringbuf in
	 * ppp_start()/ppp_stop(), so partial PPP frames or late bytes already
	 * accepted by the PPP ISR before this stop can remain in that buffer;
	 * no public API can clear it. Never touch the UART from
	 * ppp_event_handler/phase_dead_cb: only the command thread may call
	 * UART APIs, and that callback only posts an event.
	 */
	modem_uart_rx_stop();

	/* Remove NAT state before bringing the PPP interface down and before
	 * reclaiming the UART. nat_stop() is idempotent if the event callback
	 * already ran.
	 */
	(void)nat_stop();

	/* LCP is already dead here, so bringing the interface down does not
	 * wait for a peer that may be silent. Failures other than -ENODEV are
	 * logged but do not block the UART handoff.
	 */
	ret = ppp_server_stop();
	if (ret < 0 && ret != -ENODEV)
	{
		LOG_WRN("failed to stop PPP interface: %d", ret);
	}

	modem_fsm_event(&fsm, MODEM_EVENT_PHASE_DEAD, &output);
	ppp_lost = true;
	led_refresh();
	run_actions(&output);

	return true;
}

/**
 * @brief Handle an expired join deadline on the command thread.
 *
 * Classifies a still-associated station as a DHCP failure and otherwise
 * reports a timeout, emits the join failure reply, then disconnects to drop
 * any driver attempt and refreshes the LED.
 */
static void handle_join_deadline(void)
{
	struct modem_fsm_output output;
	enum modem_join_reason reason = MODEM_JOIN_REASON_TIMEOUT;
	bool associated = false;
	bool ip_up = false;

	if (!modem_fsm_join_deadline_passed(&fsm, k_uptime_get()))
	{
		return;
	}

	/* Sample the link before the disconnect below clears it: an
	 * associated station without an address means the wait was in DHCP.
	 */
	if (wifi_sta_query(&associated, &ip_up) == 0 && associated)
	{
		reason = MODEM_JOIN_REASON_DHCP;
	}

	modem_fsm_join_failed(&fsm, reason, &output);

	LOG_ERR("WiFi join deadline expired, stage %s",
			modem_fsm_join_reason_str(&fsm));

	run_actions(&output);

	/* Drop the attempt: the driver may still be associating or waiting
	 * for DHCP, and neither raises a result on its own.
	 */
	(void)wifi_sta_disconnect_iface();
	wifi_up = false;
	wifi_joining = false;
	ppp_lost = false;
	led_refresh();
}

/**
 * @brief Probe-thread callback: notify the command thread of a result.
 *
 * The result itself stays in the probe slot; this callback only posts the
 * CONTROL_EVENT_NETTEST_DONE event.
 */
static void modem_control_nettest_done(void)
{
	k_event_post(&uart_events, CONTROL_EVENT_NETTEST_DONE);
}

/**
 * @brief Take a finished probe result and emit its AT response.
 *
 * Results arriving outside COMMAND mode are dropped with a warning because the
 * FSM BUSY rules prevent a state change while a probe owns the flight.
 */
static void handle_nettest_done(void)
{
	struct modem_fsm_output output;
	enum netprobe_reason reason;

	if (!netprobe_take_result(&reason))
	{
		return;
	}

	/* The BUSY rules prevent ATD and AT+CWJAP while a probe is RUNNING or
	 * its DONE result is pending, and AT+NETTEST is refused in JOINING or
	 * DATA, so AT commands cannot move the state under a probe. This guard
	 * still reports and logs a result if a state change ever races with it.
	 */
	if (modem_fsm_state(&fsm) != MODEM_FSM_COMMAND)
	{
		LOG_WRN("AT+NETTEST result %s dropped: state is not COMMAND",
				netprobe_reason_str(reason));
		return;
	}

	modem_fsm_nettest_done(&fsm, reason == NETPROBE_OK,
						   netprobe_reason_str(reason), &output);
	run_actions(&output);
}

/**
 * @brief UART RX callback: post an RX event to the command thread.
 */
static void modem_control_rx_notify(void)
{
	k_event_post(&uart_events, CONTROL_EVENT_RX);
}

/**
 * @brief Command-thread main loop.
 *
 * Waits for event bits or the join deadline. Within one event batch it handles
 * boot join, Wi-Fi results, and a finished probe result before draining RX, so
 * a probe result reaches the line before a new command changes state.
 *
 * @param arg1 Unused thread argument.
 * @param arg2 Unused thread argument.
 * @param arg3 Unused thread argument.
 */
static void modem_control_thread(void *arg1, void *arg2, void *arg3)
{
	ARG_UNUSED(arg1);
	ARG_UNUSED(arg2);
	ARG_UNUSED(arg3);

	for (;;)
	{
		int32_t left = modem_fsm_join_deadline_left(&fsm,
													k_uptime_get());
		uint32_t events;

		if (left == 0)
		{
			handle_join_deadline();
			continue;
		}

		events = k_event_wait_safe(&uart_events, CONTROL_EVENT_ALL, false,
								   left > 0 ? K_MSEC(left) : K_FOREVER);

		if (events == 0U)
		{
			/* Only a deadline wait returns no events. */
			handle_join_deadline();
			continue;
		}

		if ((events & CONTROL_EVENT_BOOT_JOIN) != 0U)
		{
			handle_boot_join();
		}

		if ((events & CONTROL_EVENT_WIFI_JOINED) != 0U)
		{
			handle_wifi_joined();
		}

		if ((events & CONTROL_EVENT_WIFI_EXHAUSTED) != 0U)
		{
			handle_wifi_exhausted();
		}

		/* A finished probe is answered first so its result reaches the
		 * line before any command in the same batch can change state.
		 * State changes only after the result is written.
		 */
		if ((events & CONTROL_EVENT_NETTEST_DONE) != 0U)
		{
			handle_nettest_done();
		}

		if ((events & CONTROL_EVENT_PHASE_DEAD) != 0U)
		{
			bool reclaimed = handle_phase_dead();

			/* A stray PHASE_DEAD did not consume command-mode RX. */
			if (!reclaimed && (events & CONTROL_EVENT_RX) != 0U)
			{
				drain_rx();
			}
		}
		else if ((events & CONTROL_EVENT_RX) != 0U)
		{
			drain_rx();
		}
	}
}

/**
 * @brief Wi-Fi event callback: post command-thread events.
 *
 * Posts JOINED and EXHAUSTED events; JOINING and FAILED are transient and
 * need no command-thread action.
 *
 * @param event Wi-Fi station event.
 */
static void modem_control_wifi_event(enum wifi_sta_event event)
{
	switch (event)
	{
	case WIFI_STA_JOINED:
		k_event_post(&uart_events, CONTROL_EVENT_WIFI_JOINED);
		break;
	case WIFI_STA_EXHAUSTED:
		k_event_post(&uart_events, CONTROL_EVENT_WIFI_EXHAUSTED);
		break;
	case WIFI_STA_JOINING:
	case WIFI_STA_FAILED:
	default:
		break;
	}
}

/**
 * @brief Sample the Wi-Fi station state at boot.
 *
 * Sets wifi_up only when the station reports association and an IPv4 address;
 * an unavailable driver leaves it false.
 */
static void query_boot_wifi_state(void)
{
	struct net_if *wifi_iface = net_if_get_wifi_sta();
	bool associated = false;
	bool ip_up = false;

	wifi_up = false;

	/* Admin-up does not mean joined: require association + IPv4. */
	if (wifi_iface != NULL && wifi_sta_query(&associated, &ip_up) == 0)
	{
		wifi_up = associated && ip_up;
	}
}

/* Initialize the modem command thread and its dependencies. Initializes the
 * UART, FSM, credential store, probe callback, and PPP phase-dead callback;
 * samples boot Wi-Fi state; starts the command thread; and queues the initial
 * stored-credential join if credentials exist.
 */
int modem_control_init(void)
{
	int ret;

	ret = modem_uart_init(modem_control_rx_notify);
	if (ret < 0)
	{
		return ret;
	}

	modem_fsm_init(&fsm);
	load_credentials();

	k_event_init(&uart_events);
	reset_input();
	netprobe_set_done_callback(modem_control_nettest_done);
	netprobe_init();

	ppp_server_set_phase_dead_callback(modem_control_notify_phase_dead);

	query_boot_wifi_state();
	wifi_joining = false;
	ppp_lost = false;
	led_refresh();

	wifi_sta_set_event_callback(modem_control_wifi_event);

	modem_uart_rx_start();

	/* The boot join runs on the command thread before any dial. */
	k_event_post(&uart_events, CONTROL_EVENT_BOOT_JOIN);

	k_thread_create(&modem_control_thread_data, modem_control_stack,
					K_THREAD_STACK_SIZEOF(modem_control_stack),
					modem_control_thread, NULL, NULL, NULL,
					K_PRIO_PREEMPT(CONFIG_ESP_PPP_AT_THREAD_PRIORITY), 0,
					K_NO_WAIT);
	k_thread_name_set(&modem_control_thread_data, "modem_control");

	return 0;
}

/* Notify the command thread that the PPP link reached PHASE_DEAD. May be
 * called from the PPP event context; only posts an event.
 */
void modem_control_notify_phase_dead(void)
{
	k_event_post(&uart_events, CONTROL_EVENT_PHASE_DEAD);
}

#ifdef CONFIG_ZTEST
/* Reset static command-thread state between ztest cases. */
void modem_control_test_reset(void)
{
	modem_fsm_init(&fsm);
	load_credentials();

	k_event_clear(&uart_events, CONTROL_EVENT_ALL);
	reset_input();
	wifi_up = false;
	wifi_joining = false;
	ppp_lost = false;
	led_refresh();
}

/* Post a boot-join event to the command thread. */
void modem_control_test_post_boot_join(void)
{
	k_event_post(&uart_events, CONTROL_EVENT_BOOT_JOIN);
}

/* Run the boot Wi-Fi state query and refresh the LED. */
void modem_control_test_query_boot_wifi(void)
{
	query_boot_wifi_state();
	led_refresh();
}
#endif
