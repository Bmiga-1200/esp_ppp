#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Relay tests and live proof for the host-side lwIP PPP peer on UART1
(VS-HS-01).

The relay unit tests use fakes and run by default.  The live proof class
starts esp32sim, joins Wi-Fi over the AT modem interface, dials PPP, hands the
UART1 TCP stream to the lwIP helper, and checks LCP/IPCP, ICMP echo, hold
mode, LCP echo link-loss pass/timeout, and one NAT TCP flow to a host-local
server.  It runs only with ``ESP_PPP_SIM_LIVE=1``; ``make sim-lwip-proof``
builds the helper and sets that variable.
"""

import os
import pathlib
import tempfile
import threading
import time
import unittest

from . import lwip_peer
from .live import LiveSimMixin
from .services import TcpTestServer

LIVE = os.environ.get("ESP_PPP_SIM_LIVE") == "1"


class FakeTransport:
    def __init__(self):
        self.written = bytearray()
        self.closed = False

    def read(self, timeout=0.0):
        time.sleep(min(timeout, 0.01))
        return b""

    def write(self, data):
        self.written.extend(data)

    def close(self):
        self.closed = True


class SilentLinkTransport:
    """Transport tap that can stop delivering modem bytes to the peer.

    Writes still reach the modem, so the peer's LCP Echo-Requests are sent,
    but replies from the device are dropped, like an unplugged PPP link.
    """

    def __init__(self, inner):
        self.inner = inner
        self.silenced = threading.Event()

    def read(self, timeout=0.0):
        if self.silenced.is_set():
            time.sleep(min(timeout, 0.05))
            return b""
        return self.inner.read(timeout)

    def read_available(self):
        if self.silenced.is_set():
            return b""
        return self.inner.read_available()

    def write(self, data):
        return self.inner.write(data)

    def close(self):
        return self.inner.close()


class LwipPeerRelayTests(unittest.TestCase):
    def make_helper(self, tmp_dir, body):
        script = pathlib.Path(tmp_dir) / "fake-helper.py"
        script.write_text("#!/usr/bin/env python3\n" + body,
                          encoding="utf-8")
        script.chmod(0o755)
        return script

    def test_missing_helper_raises(self):
        with tempfile.TemporaryDirectory(prefix="lwip-relay-") as tmp:
            with self.assertRaises(FileNotFoundError):
                lwip_peer.run_lwip_peer(
                    FakeTransport(), b"", [], binary=pathlib.Path(tmp) / "missing")

    def test_relay_keeps_final_stdout_and_stderr_before_exit(self):
        with tempfile.TemporaryDirectory(prefix="lwip-relay-") as tmp:
            script = self.make_helper(
                tmp,
                "import sys\n"
                "data = sys.stdin.buffer.read(5)\n"
                "sys.stdout.buffer.write(b'REPLY:' + data)\n"
                "sys.stdout.buffer.flush()\n"
                "sys.stderr.write('final PASS line\\n')\n"
                "sys.stderr.flush()\n")
            transport = FakeTransport()
            log_path = pathlib.Path(tmp) / "peer.log"
            result = lwip_peer.run_lwip_peer(
                transport, b"hello", [], timeout=5.0,
                log_path=log_path, binary=script)
            self.assertEqual(result.returncode, 0)
            self.assertEqual(bytes(transport.written), b"REPLY:hello")
            self.assertIn("final PASS line", result.log)
            self.assertEqual(log_path.read_text(encoding="utf-8"), result.log)
            self.assertFalse(result.relay_errors)

    def test_timeout_raises_and_keeps_partial_log(self):
        with tempfile.TemporaryDirectory(prefix="lwip-relay-") as tmp:
            script = self.make_helper(
                tmp,
                "import sys, time\n"
                "sys.stderr.write('started\\n')\n"
                "sys.stderr.flush()\n"
                "time.sleep(5)\n")
            with self.assertRaises(TimeoutError) as caught:
                lwip_peer.run_lwip_peer(
                    FakeTransport(), b"", [], timeout=0.2, binary=script)
            self.assertIn("started", str(caught.exception))

    def test_process_hook_and_line_callback_run_while_peer_lives(self):
        with tempfile.TemporaryDirectory(prefix="lwip-relay-") as tmp:
            script = self.make_helper(
                tmp,
                "import sys, time\n"
                "sys.stderr.write('lwip-peer: holding link open\\n')\n"
                "sys.stderr.flush()\n"
                "time.sleep(10)\n")
            holder = {}
            lines = []

            def hook(proc):
                holder["proc"] = proc

            def on_line(line):
                lines.append(line)
                if "holding link open" in line:
                    holder["proc"].terminate()

            started = time.monotonic()
            result = lwip_peer.run_lwip_peer(
                FakeTransport(), b"", [], timeout=5.0, binary=script,
                process_hook=hook, line_callback=on_line)
            elapsed = time.monotonic() - started
            self.assertIn("proc", holder)
            self.assertTrue(any("holding link open" in line for line in lines))
            self.assertNotEqual(result.returncode, 0)
            self.assertLess(elapsed, 3.0)
            self.assertIn("holding link open", result.log)


@unittest.skipUnless(LIVE, "set ESP_PPP_SIM_LIVE=1 to run live esp32sim tests")
class LwipPeerProofTests(LiveSimMixin, unittest.TestCase):
    def _start_ppp(self, max_seconds=45.0):
        sim = self.start_sim(max_seconds=max_seconds, open_console=False)
        modem = self.open_ready_modem(sim, check_identity=False)
        self.join_modem(sim, modem)
        pending = self.dial(sim, modem)
        return sim.config, sim, modem, pending

    def test_wait_link_loss_times_out_while_device_answers_echoes(self):
        cfg, sim, modem, pending = self._start_ppp()
        args = [
            "--local-ip", cfg.ppp_peer_ip,
            "--remote-ip", cfg.ppp_device_ip,
            "--ping", cfg.ppp_device_ip,
            "--lcp-echo-interval", "1",
            "--lcp-echo-failure", "2",
            "--wait-link-loss", "4",
            "--timeout", "10",
        ]
        result = lwip_peer.run_lwip_peer(
            modem.transport, pending, args, timeout=15.0,
            log_path=self.work_dir / "lwip-wait-timeout.log")
        self.assertIn("ICMP echo reply from %s" % cfg.ppp_device_ip,
                      result.log)
        self.assertIn("waiting up to 4 s for PPP link loss", result.log)
        self.assertIn(
            "FAIL: timeout waiting for PPP link loss after 4 s", result.log)
        self.assertNotEqual(result.returncode, 0)
        self.assertNotIn("PASS: link lost", result.log)
        self.assertFalse(result.relay_errors,
                         "relay errors: %r" % result.relay_errors)
        sim.stop()

    def test_wait_link_loss_passes_after_link_goes_silent(self):
        cfg, sim, modem, pending = self._start_ppp()
        transport = SilentLinkTransport(modem.transport)
        waiting = threading.Event()

        def on_line(line):
            if "waiting up to" in line:
                transport.silenced.set()
                waiting.set()

        args = [
            "--local-ip", cfg.ppp_peer_ip,
            "--remote-ip", cfg.ppp_device_ip,
            "--ping", cfg.ppp_device_ip,
            "--lcp-echo-interval", "1",
            "--lcp-echo-failure", "2",
            "--wait-link-loss", "10",
            "--timeout", "20",
        ]
        started = time.monotonic()
        result = lwip_peer.run_lwip_peer(
            transport, pending, args, timeout=25.0,
            log_path=self.work_dir / "lwip-wait-pass.log",
            line_callback=on_line)
        elapsed = time.monotonic() - started
        self.assertTrue(waiting.is_set(), result.log[-2000:])
        self.assertEqual(result.returncode, 0,
                         "lwIP peer failed:\n%s" % result.log[-2000:])
        self.assertIn("ICMP echo reply from %s" % cfg.ppp_device_ip,
                      result.log)
        self.assertIn("waiting up to 10 s for PPP link loss", result.log)
        self.assertIn("PASS: link lost err=9 after", result.log)
        self.assertIn("PASS: local=%s remote=%s"
                      % (cfg.ppp_peer_ip, cfg.ppp_device_ip), result.log)
        self.assertNotIn("FAIL:", result.log)
        self.assertFalse(result.relay_errors,
                         "relay errors: %r" % result.relay_errors)
        self.assertLess(elapsed, 12.0)
        sim.stop()

    def test_lwip_peer_negotiates_pings_and_opens_tcp(self):
        sim = self.start_sim(max_seconds=90.0, open_console=True)
        cfg = sim.config
        host = self.nat_host(sim)
        modem = self.open_ready_modem(sim)
        self.join_modem(sim, modem)
        pending = self.dial(sim, modem)

        send_payload = b"lwip-proof-tcp"
        reply_payload = b"lwip-proof-reply"
        server = TcpTestServer(connections=1, read_len=len(send_payload),
                               reply=reply_payload,
                               timeout=10.0).start()
        self.addCleanup(server.stop)
        args = [
            "--local-ip", cfg.ppp_peer_ip,
            "--remote-ip", cfg.ppp_device_ip,
            "--ping", cfg.ppp_device_ip,
            "--tcp", "%s:%d" % (host, server.port),
            "--tcp-send", send_payload.decode("ascii"),
            "--tcp-expect", reply_payload.decode("ascii"),
            "--lcp-echo-interval", "10",
            "--lcp-echo-failure", "3",
            "--hold", "1",
        ]
        result = self.run_lwip_peer(
            modem.transport, pending, args, timeout=20.0,
            log_name="lwip-peer.log")
        self.assertFalse(server.errors, "TCP server error: %r" % server.errors)
        self.assertEqual(b"".join(server.received), send_payload)
        self.assertIn("IPCP up local=%s remote=%s"
                      % (cfg.ppp_peer_ip, cfg.ppp_device_ip),
                      result.log)
        self.assertIn("ICMP echo reply from %s" % cfg.ppp_device_ip,
                      result.log)
        self.assertIn("TCP reply matched", result.log)
        self.assertIn("holding link open for 1 s", result.log)
        self.assertIn("PASS: hold complete after 1 s", result.log)
        self.assertIn("PASS: local=%s remote=%s"
                      % (cfg.ppp_peer_ip, cfg.ppp_device_ip), result.log)
        self.assertNotIn("FAIL: IPCP address mismatch", result.log)
        sim.stop()


if __name__ == "__main__":
    unittest.main()
