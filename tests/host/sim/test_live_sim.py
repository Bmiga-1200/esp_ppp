#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Live esp32sim tests (VS-HS-01): separate UARTs, PPP handoff, NAT flows,
LED timing.

These tests start the real simulator and need ``make setup`` plus a built
firmware.  They are skipped unless ``ESP_PPP_SIM_LIVE=1``; ``make sim-test``
sets that variable.  The lwIP peer covers concurrent TCP flows and bounded
failure paths (connect refusal, TCP/UDP reply mismatch and timeout, ICMP ping
timeout).
"""

import os
import socket
import subprocess
import sys
import time
import unittest

from . import gpio_trace
from . import harness
from .config import REPO, SimConfig
from .live import LiveSimMixin
from .services import TcpTestServer, UdpTestServer
from scripts import netprobe_busy_test as nbt

LIVE = os.environ.get("ESP_PPP_SIM_LIVE") == "1"


@unittest.skipUnless(LIVE, "set ESP_PPP_SIM_LIVE=1 to run live esp32sim tests")
class LiveSimTests(LiveSimMixin, unittest.TestCase):
    def query_and_check_wifi(self, sim, modem):
        modem.send("AT+CWJAP?")
        self.assertEqual(modem.expect(["OK", "ERROR"], 5.0), "OK")
        text = bytes(modem.history).decode("latin-1")
        self.assertIn("+CWJAP:1,1,%s" % sim.config.gateway_ip, text)

    def test_smoke_separate_console_and_icmp_peer(self):
        sim = self.start_sim()
        console = sim.console
        modem = self.open_ready_modem(sim)

        # Dialing before Wi-Fi must not enter PPP.
        modem.send("ATD*99#")
        self.assertEqual(modem.expect(["CONNECT", "NO CARRIER", "ERROR"], 5.0),
                         "NO CARRIER")

        self.assertEqual(modem.join(sim.config.join_command(), 40.0), "OK",
                         "join failed: %r" % modem.history[-400:])
        self.query_and_check_wifi(sim, modem)

        # WiFi joined is written to UART0, not UART1.
        self.assertGreaterEqual(console.wait_for("WiFi joined", 10.0), 0,
                                "console: %r" % console.text())
        self.assertNotIn("WiFi joined", bytes(modem.history).decode("latin-1"))
        self.assertIn("WiFi joined", console.text())

        pending = self.dial(sim, modem)
        result = self.run_lwip_peer(
            modem.transport, pending,
            ["--ping", sim.config.ppp_device_ip],
            timeout=15.0, log_name="smoke.log")
        self.assertIn("ICMP echo reply from %s" % sim.config.ppp_device_ip,
                      result.log)
        sim.stop()

    def test_open_network_join_and_dial(self):
        cfg = SimConfig(ssid="ESP-PPP-OPEN", psk="", max_seconds=90.0)
        sim = self.start_sim(config=cfg)
        modem = self.join_and_open_modem(sim)
        self.query_and_check_wifi(sim, modem)

        pending = self.dial(sim, modem)
        result = self.run_lwip_peer(
            modem.transport, pending,
            ["--ping", sim.config.ppp_device_ip],
            timeout=15.0, log_name="open-network.log")
        self.assertIn("ICMP echo reply from %s" % sim.config.ppp_device_ip,
                      result.log)
        sim.stop()

    def test_wrong_psk_rejected_then_dial_no_carrier(self):
        sim = self.start_sim()
        modem = self.open_ready_modem(sim)
        command = 'AT+CWJAP="%s","wrong-psk"' % sim.config.ssid
        token = modem.join(command, 70.0)
        self.assertEqual(token, "ERROR",
                         "wrong PSK should fail: %r" % modem.history[-400:])

        token, _ = modem.dial_ppp(5.0)
        self.assertEqual(token, "NO CARRIER",
                         "dial after wrong PSK: %r" % modem.history[-400:])

        modem.send("AT")
        self.assertEqual(modem.expect(["OK", "ERROR"], 5.0), "OK",
                         "AT after wrong PSK: %r" % modem.history[-400:])
        sim.stop()

    def test_icmp_ping_timeout_reports_failure(self):
        sim = self.start_sim()
        modem = self.join_and_open_modem(sim)
        pending = self.dial(sim, modem)
        # The device's PPP subnet routes the peer /32 back out PPP, and the
        # firmware drops that untranslated loop. The simulator would answer
        # ICMP for any address forwarded to its virtual network instead.
        target = sim.config.ppp_peer_ip
        started = time.monotonic()
        result = self.run_lwip_peer_raw(
            modem.transport, pending, ["--ping", target],
            timeout=12.0, log_name="ping-timeout.log")
        elapsed = time.monotonic() - started
        self.assertNotEqual(result.returncode, 0,
                            "ping timeout should fail:\n%s" % result.log)
        self.assertIn("IPCP up", result.log)
        self.assertIn("ICMP echo request to %s" % target, result.log)
        self.assertIn("FAIL: ICMP echo timeout", result.log)
        self.assertNotIn("ICMP echo reply", result.log)
        self.assertNotIn("PASS:", result.log)
        self.assertLess(elapsed, 10.0,
                        "ping timeout should be bounded")
        sim.stop()

    def test_two_ppp_sessions_after_terminate(self):
        sim = self.start_sim()
        modem = self.join_and_open_modem(sim)
        pending = self.dial(sim, modem)
        tap = harness.CaptureTransport(modem.transport)
        result = self.run_lwip_peer(
            tap, pending,
            ["--ping", sim.config.ppp_device_ip, "--terminate"],
            timeout=20.0, log_name="session1.log")
        self.assertIn("PPP link closed", result.log)
        self.assertIn("terminate=closed", result.log)
        first_dead = sim.console.wait_for("PPP link dead", 10.0)
        self.assertGreaterEqual(first_dead, 0,
                                "console: %r" % sim.console.text())
        no_carrier = b"NO CARRIER" in bytes(tap.seen)
        if not no_carrier:
            no_carrier = modem.expect(["NO CARRIER"], 10.0) == "NO CARRIER"
        self.assertTrue(no_carrier,
                        "modem: %r" % bytes(modem.history[-400:]))
        # Zephyr's LCP STOPPING timer fires about 3 s after the first
        # phase-dead event and moves that FSM to STOPPED.  Wait past it before
        # redialing; otherwise it kills the new session.
        time.sleep(4.5)
        modem.close()

        # Reconnect the modem endpoint after the device returns to command mode
        # and re-dial the peer.
        time.sleep(0.3)
        modem2 = self.open_ready_modem(sim, "modem2.log", timeout=10.0)
        pending = self.dial(sim, modem2)
        result = self.run_lwip_peer(
            modem2.transport, pending,
            ["--ping", sim.config.ppp_device_ip],
            timeout=15.0, log_name="session2.log")
        self.assertIn("ICMP echo reply from %s" % sim.config.ppp_device_ip,
                      result.log)
        sim.stop()

    def test_nat_tcp_to_host_local_service(self):
        sim = self.start_sim()
        modem = self.join_and_open_modem(sim)
        pending = self.dial(sim, modem)
        host = self.nat_host(sim)
        send_payload = b"nat-tcp"
        reply_payload = b"nat-tcp-reply"
        server = TcpTestServer(
            connections=1, read_len=len(send_payload),
            reply=reply_payload).start()
        self.addCleanup(server.stop)
        try:
            result = self.run_lwip_peer(
                modem.transport, pending,
                ["--ping", sim.config.ppp_device_ip,
                 "--tcp", "%s:%d" % (host, server.port),
                 "--tcp-send", send_payload.decode("ascii"),
                 "--tcp-expect", reply_payload.decode("ascii")],
                timeout=15.0, log_name="nat-tcp.log")
            server.stop()
            self.assertFalse(server.errors,
                             "server error: %r" % server.errors)
            self.assertEqual(server.received, [send_payload])
            self.assertIn("TCP reply matched", result.log)
        finally:
            server.stop()
        sim.stop()

    def test_nat_tcp_three_concurrent_flows(self):
        sim = self.start_sim()
        modem = self.join_and_open_modem(sim)
        pending = self.dial(sim, modem)
        host = self.nat_host(sim)
        send_payloads = [b"nat-flow-1", b"nat-flow-2", b"nat-flow-3"]
        reply_payloads = [b"nat-reply-1", b"nat-reply-2", b"nat-reply-3"]
        flows = len(send_payloads)
        server = TcpTestServer(
            connections=flows, read_len=len(send_payloads[0]),
            reply=dict(zip(send_payloads, reply_payloads))).start()
        self.addCleanup(server.stop)
        try:
            args = ["--ping", sim.config.ppp_device_ip]
            for payload in send_payloads:
                args += ["--tcp-send", payload.decode("ascii")]
            for payload in reply_payloads:
                args += ["--tcp-expect", payload.decode("ascii")]
            for _ in range(flows):
                args += ["--tcp", "%s:%d" % (host, server.port)]
            result = self.run_lwip_peer(
                modem.transport, pending, args, timeout=20.0,
                log_name="nat-multi-flow.log")
            server.stop()
            self.assertFalse(server.errors,
                             "server error: %r" % server.errors)
            self.assertEqual(len(server.received), flows)
            self.assertEqual(sorted(server.received), sorted(send_payloads))
            self.assertEqual(result.log.count("TCP reply matched"), flows,
                             result.log[-2000:])
            self.assertIn("PASS:", result.log)
        finally:
            server.stop()
        sim.stop()

    def test_nat_tcp_connection_refused_fails_cleanly(self):
        sim = self.start_sim()
        modem = self.join_and_open_modem(sim)
        pending = self.dial(sim, modem)
        host = self.nat_host(sim)
        # A bound TCP socket with no listen() holds the port and rejects
        # connections with RST.
        closed = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.addCleanup(closed.close)
        closed.bind(("0.0.0.0", 0))
        port = closed.getsockname()[1]

        result = self.run_lwip_peer_raw(
            modem.transport, pending,
            ["--ping", sim.config.ppp_device_ip,
             "--tcp", "%s:%d" % (host, port)],
            timeout=15.0, log_name="nat-refused.log")
        self.assertNotEqual(result.returncode, 0,
                            "connection should fail:\n%s" % result.log)
        self.assertIn("IPCP up", result.log)
        self.assertIn("FAIL: TCP flow 1", result.log)
        self.assertIn("error callback", result.log)
        self.assertNotIn("PASS:", result.log)
        sim.stop()

    def test_nat_tcp_reply_mismatch_reports_failure(self):
        sim = self.start_sim()
        modem = self.join_and_open_modem(sim)
        pending = self.dial(sim, modem)
        host = self.nat_host(sim)
        send_payload = b"nat-mismatch-send"
        server = TcpTestServer(
            connections=1, read_len=len(send_payload),
            reply=b"wrong-reply").start()
        self.addCleanup(server.stop)
        try:
            result = self.run_lwip_peer_raw(
                modem.transport, pending,
                ["--ping", sim.config.ppp_device_ip,
                 "--tcp", "%s:%d" % (host, server.port),
                 "--tcp-send", send_payload.decode("ascii"),
                 "--tcp-expect", "expected-reply"],
                timeout=15.0, log_name="nat-mismatch.log")
            server.stop()
            self.assertFalse(server.errors,
                             "server error: %r" % server.errors)
            self.assertEqual(server.received, [send_payload])
            self.assertNotEqual(result.returncode, 0,
                                "mismatch should fail:\n%s" % result.log)
            self.assertIn("FAIL: TCP flow 1", result.log)
            self.assertIn("reply mismatch", result.log)
            self.assertNotIn("PASS:", result.log)
        finally:
            server.stop()
        sim.stop()

    def test_nat_tcp_reply_timeout_reports_failure(self):
        sim = self.start_sim()
        modem = self.join_and_open_modem(sim)
        pending = self.dial(sim, modem)
        host = self.nat_host(sim)
        send_payload = b"nat-timeout-send"
        server = TcpTestServer(
            connections=1, read_len=len(send_payload),
            keep_open=True).start()
        self.addCleanup(server.stop)
        try:
            started = time.monotonic()
            result = self.run_lwip_peer_raw(
                modem.transport, pending,
                ["--ping", sim.config.ppp_device_ip,
                 "--tcp", "%s:%d" % (host, server.port),
                 "--tcp-send", send_payload.decode("ascii"),
                 "--tcp-expect", "never-replied"],
                timeout=15.0, log_name="nat-timeout.log")
            elapsed = time.monotonic() - started
            server.stop()
            self.assertFalse(server.errors,
                             "server error: %r" % server.errors)
            self.assertEqual(server.received, [send_payload])
            self.assertNotEqual(result.returncode, 0,
                                "timeout should fail:\n%s" % result.log)
            self.assertIn("FAIL: TCP flow 1", result.log)
            self.assertIn("timeout waiting for reply", result.log)
            self.assertNotIn("PASS:", result.log)
            self.assertLess(elapsed, 12.0,
                            "failure path should be bounded")
        finally:
            server.stop()
        sim.stop()

    def test_nat_udp_to_host_local_service(self):
        sim = self.start_sim()
        modem = self.join_and_open_modem(sim)
        pending = self.dial(sim, modem)
        host = self.nat_host(sim)
        send_payload = b"nat-udp"
        reply_payload = b"nat-udp-reply"
        server = UdpTestServer(reply=reply_payload).start()
        self.addCleanup(server.stop)
        try:
            result = self.run_lwip_peer(
                modem.transport, pending,
                ["--ping", sim.config.ppp_device_ip,
                 "--udp", "%s:%d" % (host, server.port),
                 "--udp-src-port", "40001",
                 "--udp-send", send_payload.decode("ascii"),
                 "--udp-expect", reply_payload.decode("ascii")],
                timeout=15.0, log_name="nat-udp.log")
            server.stop()
            self.assertFalse(server.errors,
                             "server error: %r" % server.errors)
            self.assertEqual(server.received, [send_payload])
            self.assertIn("UDP reply matched", result.log)
        finally:
            server.stop()
        sim.stop()

    def test_nat_udp_reply_mismatch_reports_failure(self):
        sim = self.start_sim()
        modem = self.join_and_open_modem(sim)
        pending = self.dial(sim, modem)
        host = self.nat_host(sim)
        send_payload = b"nat-udp-mismatch"
        server = UdpTestServer(reply=b"wrong-udp-reply").start()
        self.addCleanup(server.stop)
        try:
            result = self.run_lwip_peer_raw(
                modem.transport, pending,
                ["--ping", sim.config.ppp_device_ip,
                 "--udp", "%s:%d" % (host, server.port),
                 "--udp-send", send_payload.decode("ascii"),
                 "--udp-expect", "expected-udp-reply"],
                timeout=15.0, log_name="nat-udp-mismatch.log")
            server.stop()
            self.assertFalse(server.errors,
                             "server error: %r" % server.errors)
            self.assertEqual(server.received, [send_payload])
            self.assertNotEqual(result.returncode, 0,
                                "mismatch should fail:\n%s" % result.log)
            self.assertIn("FAIL: UDP reply mismatch", result.log)
            self.assertNotIn("PASS:", result.log)
        finally:
            server.stop()
        sim.stop()

    def test_nat_udp_reply_timeout_reports_failure(self):
        sim = self.start_sim()
        modem = self.join_and_open_modem(sim)
        pending = self.dial(sim, modem)
        host = self.nat_host(sim)
        send_payload = b"nat-udp-timeout"
        server = UdpTestServer(reply=None).start()
        self.addCleanup(server.stop)
        try:
            started = time.monotonic()
            result = self.run_lwip_peer_raw(
                modem.transport, pending,
                ["--ping", sim.config.ppp_device_ip,
                 "--udp", "%s:%d" % (host, server.port),
                 "--udp-send", send_payload.decode("ascii"),
                 "--udp-expect", "never-replied"],
                timeout=15.0, log_name="nat-udp-timeout.log")
            elapsed = time.monotonic() - started
            server.stop()
            self.assertFalse(server.errors,
                             "server error: %r" % server.errors)
            self.assertEqual(server.received, [send_payload])
            self.assertNotEqual(result.returncode, 0,
                                "timeout should fail:\n%s" % result.log)
            self.assertIn("FAIL: UDP reply timeout", result.log)
            self.assertNotIn("PASS:", result.log)
            self.assertLess(elapsed, 10.0,
                            "failure path should be bounded")
        finally:
            server.stop()
        sim.stop()

    def test_netprobe_busy_script_over_raw_tcp(self):
        sim = self.start_sim(max_seconds=90.0)
        # Wait until the AT command thread is ready, then release UART1 for
        # the script's own raw TCP connection.
        preflight = harness.AtModem(
            sim.open_modem(), self.work_dir / "preflight.log")
        deadline = time.monotonic() + 15.0
        ready = False
        try:
            while time.monotonic() < deadline and not ready:
                preflight.send("ATE0")
                ready = preflight.expect(["OK"], 0.5) == "OK"
                if not ready:
                    time.sleep(0.1)
        finally:
            preflight.close()
        self.assertTrue(ready, "modem did not answer ATE0")
        time.sleep(0.2)

        runs = self.work_dir / "runs"
        proc = subprocess.run(
            [sys.executable,
             str(REPO / "scripts" / "netprobe_busy_test.py"),
             "--target", sim.uart_url(1),
             "--ssid", sim.config.ssid,
             "--psk", sim.config.psk,
             "--probe", "192.0.2.1:443",
             "--runs-dir", str(runs)],
            capture_output=True, text=True, timeout=70.0)
        self.assertEqual(proc.returncode, 0,
                         "script failed:\n%s\n%s"
                         % (proc.stdout[-1500:], proc.stderr[-1000:]))
        summaries = list(runs.glob("*/summary.txt"))
        self.assertEqual(len(summaries), 1)
        lines = summaries[0].read_text(encoding="utf-8").splitlines()
        self.assertTrue(lines)
        self.assertTrue(all(line.startswith("PASS\t") for line in lines),
                        "%r" % lines)
        self.assertTrue(any("dial" in line for line in lines))
        overlap_lines = [line for line in lines if "overlap" in line]
        self.assertTrue(overlap_lines)
        self.assertTrue(all(
            "probe result +NETTEST:FAIL,CONNECT_TIMEOUT" in line
            for line in overlap_lines), "%r" % lines)
        transcript = summaries[0].with_name("transcript.txt").read_text(
            encoding="utf-8")
        received = nbt.transcript_rx_text(transcript)
        self.assertEqual(
            received.count("+NETTEST:FAIL,CONNECT_TIMEOUT"),
            len(overlap_lines),
            "every overlap probe must report the exact timeout reason")
        sim.stop()

    def test_nettest_exact_reasons_no_ip_ok_and_refused(self):
        sim = self.start_sim()
        modem = self.open_ready_modem(sim)

        modem.send('AT+NETTEST="192.0.2.1",443')
        self.assertEqual(modem.expect(["+NETTEST:FAIL,NO_IP"], 5.0),
                         "+NETTEST:FAIL,NO_IP",
                         "probe before join: %r"
                         % bytes(modem.history[-300:]))
        self.assertEqual(modem.expect(["ERROR"], 5.0), "ERROR")

        self.assertEqual(modem.join(sim.config.join_command(), 40.0), "OK",
                         "join failed: %r" % modem.history[-400:])
        host = self.nat_host(sim)
        server = TcpTestServer(connections=1).start()
        try:
            modem.send('AT+NETTEST="%s",%d' % (host, server.port))
            self.assertEqual(modem.expect(["+NETTEST:OK",
                                           "+NETTEST:FAIL,CONNECT_FAILED",
                                           "+NETTEST:FAIL,CONNECT_TIMEOUT"],
                                          5.0),
                             "+NETTEST:OK",
                             "probe to host server: %r"
                             % bytes(modem.history[-300:]))
            self.assertEqual(modem.expect(["OK"], 5.0), "OK")
        finally:
            server.stop()

        sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        try:
            sock.bind((host, 0))
            closed_port = sock.getsockname()[1]
        finally:
            sock.close()
        modem.send('AT+NETTEST="%s",%d' % (host, closed_port))
        self.assertEqual(modem.expect(["+NETTEST:FAIL,CONNECT_REFUSED",
                                       "+NETTEST:FAIL,CONNECT_FAILED",
                                       "+NETTEST:FAIL,CONNECT_TIMEOUT"],
                                      5.0),
                         "+NETTEST:FAIL,CONNECT_REFUSED",
                         "probe to closed port: %r"
                         % bytes(modem.history[-300:]))
        self.assertEqual(modem.expect(["ERROR"], 5.0), "ERROR")
        modem.send("AT")
        self.assertEqual(modem.expect(["OK"], 5.0), "OK")
        sim.stop()

    def test_gpio_led_timing_fast_slow_solid(self):
        max_seconds = 20.0
        sim = self.start_sim(max_seconds=max_seconds, buslog=True)
        modem = self.join_and_open_modem(sim)
        # Let the slow blink run for a few half periods after join.
        time.sleep(2.0)
        modem.send("ATD*99#")
        self.assertEqual(modem.expect(["CONNECT", "NO CARRIER", "ERROR"], 5.0),
                         "CONNECT")
        code = sim.wait(timeout=max_seconds + 10.0)
        self.assertEqual(code, 0, "simulator: %r" % sim.stderr_text()[-400:])
        edges = gpio_trace.parse_buslog(self.work_dir / "bus.log", pin=10)
        end_time = sim.emulated_time()
        if end_time is None:
            end_time = max_seconds
        report = gpio_trace.verify_led_timing(
            edges, end_time, min_solid=1.0)
        self.assertGreaterEqual(report.fast_intervals, 4)
        self.assertGreaterEqual(report.slow_intervals, 2)


if __name__ == "__main__":
    unittest.main()
