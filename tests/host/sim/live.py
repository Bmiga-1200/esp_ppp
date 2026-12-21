#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Shared setup helpers for live esp32sim test cases (VS-HS-01)."""

import pathlib
import tempfile

from . import harness
from . import lwip_peer
from .config import SimConfig


class LiveSimMixin:
    """Provide simulator startup, modem setup, PPP dial, and lwIP peer helpers."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="esp-ppp-live-")
        self.addCleanup(self.tmp.cleanup)
        self.work_dir = pathlib.Path(self.tmp.name)

    def start_sim(self, max_seconds=None, buslog=False, open_console=True,
                  config=None):
        if config is not None and max_seconds is not None:
            raise ValueError("pass max_seconds inside config, not both")
        if config is None:
            config = SimConfig(
                max_seconds=90.0 if max_seconds is None else max_seconds)
        cfg = config
        buslog_path = (self.work_dir / "bus.log") if buslog else None
        sim = harness.Esp32Sim(
            cfg, work_dir=self.work_dir, open_console=open_console,
            buslog_path=buslog_path)
        self.addCleanup(sim.stop)
        sim.start()
        return sim

    def open_ready_modem(self, sim, log_name="modem.log", timeout=15.0,
                         check_identity=True):
        modem = harness.open_ready_modem(
            sim, self.work_dir / log_name, timeout)
        self.addCleanup(modem.close)
        if check_identity:
            modem.send("ATI")
            self.assertEqual(modem.expect(["OK", "ERROR"], 5.0), "OK")
            self.assertIn("esp_ppp", bytes(modem.history).decode("latin-1"))
        return modem

    def join_and_open_modem(self, sim, timeout=40.0):
        modem = self.open_ready_modem(sim)
        return self.join_modem(sim, modem, timeout=timeout)

    def join_modem(self, sim, modem, timeout=40.0):
        self.assertEqual(modem.join(sim.config.join_command(), timeout), "OK",
                         "Wi-Fi join failed: %r" % modem.history[-400:])
        return modem

    def dial(self, sim, modem):
        before = len(modem.history)
        token, pending = modem.dial_ppp(5.0)
        self.assertEqual(token, "CONNECT")
        received = bytes(modem.history[before:])
        token_at = received.find(b"CONNECT")
        self.assertGreaterEqual(token_at, 0,
                                "CONNECT missing: %r" % received[-200:])
        self.assertEqual(received[:token_at], b"",
                         "PPP bytes preceded CONNECT: %r"
                         % received[:token_at])
        return pending

    def run_lwip_peer_raw(self, transport, pending, args, timeout=20.0,
                          log_name="lwip-peer.log"):
        result = lwip_peer.run_lwip_peer(
            transport, pending, list(args) + ["--timeout", str(int(timeout))],
            timeout=timeout + 5.0, log_path=self.work_dir / log_name)
        self.assertFalse(result.relay_errors,
                         "relay errors: %r" % result.relay_errors)
        return result

    def run_lwip_peer(self, transport, pending, args, timeout=20.0,
                      log_name="lwip-peer.log"):
        result = self.run_lwip_peer_raw(
            transport, pending, args, timeout=timeout, log_name=log_name)
        self.assertEqual(result.returncode, 0,
                         "lwIP peer failed:\n%s" % result.log[-2000:])
        return result

    def nat_host(self, sim):
        host = sim.config.host_ip()
        if host == "127.0.0.1":
            self.fail("esp32sim NAT cannot reach 127.0.0.1; "
                      "set ESP_PPP_SIM_HOST_IP to a host address")
        return host
