#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Unit tests for the hardware acceptance runner (VS-HS-01).

All tests use fake modems and transports, so they run without hardware
attached and never open a real serial device.  They protect target
validation, mode command sequencing, and capture behaviour.
"""

import pathlib
import tempfile
import unittest

from scripts import lwip_peer_hw as hw
from . import lwip_peer


class FakeTransport:
    def __init__(self, chunks=()):
        self.chunks = list(chunks)
        self.written = bytearray()
        self.closed = False

    def read(self, timeout=0.0):
        return self.chunks.pop(0) if self.chunks else b""

    def read_available(self):
        return b""

    def write(self, data):
        self.written.extend(data)

    def close(self):
        self.closed = True


class FakeProc:
    def __init__(self):
        self.killed = False

    def kill(self):
        self.killed = True


class FakeModem:
    def __init__(self, expect_results=None, join_results=None,
                 dial_results=None):
        self.transport = FakeTransport()
        self.history = bytearray()
        self.commands = []
        self.notes = []
        self.last_error = None
        self.expect_results = list(expect_results or [])
        self.join_results = list(join_results or [])
        self.dial_results = list(dial_results or [])

    def join(self, command, timeout):
        self.commands.append(("join", command, timeout))
        result = self.join_results.pop(0) if self.join_results else "OK"
        self.history.extend(
            ("\r\n%s\r\n" % result).encode("latin-1"))
        return result

    def send(self, text):
        self.commands.append(("send", text))
        if text == "AT+CWJAP?":
            self.history.extend(b"\r\n+CWJAP:1,1,10.0.2.2\r\nOK\r\n")

    def expect(self, tokens, timeout):
        self.commands.append(("expect", tuple(tokens), timeout))
        self.last_error = None
        if not self.expect_results:
            return None
        result = self.expect_results.pop(0)
        if isinstance(result, Exception):
            self.last_error = result
            return None
        return result

    def dial_ppp(self, timeout):
        self.commands.append(("dial", timeout))
        if self.dial_results:
            return self.dial_results.pop(0)
        return ("CONNECT", b"")

    def wait_command_mode(self, timeout):
        self.commands.append(("command_mode", timeout))
        return True

    def note(self, text):
        self.notes.append(text)


class ScriptedPeerRunner:
    """Fake lwIP peer relay that logs the expected flow lines."""

    def __init__(self):
        self.calls = []
        self.procs = []

    def __call__(self, transport, pending, args, timeout=25.0,
                 log_path=None, process_hook=None, line_callback=None):
        self.calls.append({
            "args": list(args),
            "pending": pending,
            "timeout": timeout,
            "log_path": pathlib.Path(log_path) if log_path else None,
        })
        proc = FakeProc()
        self.procs.append(proc)
        if process_hook is not None:
            process_hook(proc)
        if "--wait-link-loss" in args:
            lines = [
                "lwip-peer: IPCP up local=192.168.11.2 "
                "remote=192.168.11.1",
                "lwip-peer: ICMP echo reply from 192.168.11.1",
                "lwip-peer: waiting up to 45 s for PPP link loss",
                "lwip-peer: PASS: link lost err=9 after 39.0 s",
                "lwip-peer: PASS: local=192.168.11.2 remote=192.168.11.1 "
                "ping=reply tcp=skipped udp=skipped terminate=no",
            ]
        elif "--hold" in args:
            lines = [
                "lwip-peer: IPCP up local=192.168.11.2 "
                "remote=192.168.11.1",
                "lwip-peer: ICMP echo reply from 192.168.11.1",
                "lwip-peer: holding link open for 60 s",
            ]
        else:
            lines = [
                "lwip-peer: IPCP up local=192.168.11.2 "
                "remote=192.168.11.1",
                "lwip-peer: ICMP echo reply from 192.168.11.1",
            ]
            if "--tcp" in args:
                lines.append("lwip-peer: TCP reply matched flow=1")
            if "--terminate" in args:
                lines += [
                    "lwip-peer: PPP link closed",
                    "lwip-peer: PASS: local=192.168.11.2 "
                    "remote=192.168.11.1 ping=reply tcp=%s udp=skipped "
                    "terminate=closed"
                    % ("reply" if "--tcp" in args else "skipped"),
                ]
            else:
                lines.append("lwip-peer: PASS: local=192.168.11.2 "
                             "remote=192.168.11.1 ping=reply tcp=skipped "
                             "udp=skipped terminate=no")
        for line in lines:
            if line_callback is not None:
                line_callback(line + "\n")
        if "--hold" in args:
            returncode = -9 if proc.killed else 0
        else:
            returncode = 0
        log = "\n".join(lines) + "\n"
        if log_path is not None:
            path = pathlib.Path(log_path)
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(log, encoding="utf-8")
        return lwip_peer.LwipPeerResult(returncode, log, [])


class TargetTests(unittest.TestCase):
    def test_default_targets_per_mode(self):
        self.assertEqual(
            hw.resolve_targets("nat", None, None, "192.168.11.1"),
            ("8.8.8.8", None))
        self.assertEqual(
            hw.resolve_targets("redial", None, None, "192.168.11.1"),
            ("8.8.8.8", None))
        self.assertEqual(
            hw.resolve_targets("smoke", None, None, "192.168.11.1"),
            ("192.168.11.1", None))
        self.assertEqual(
            hw.resolve_targets("link-loss", None, None, "192.168.11.1"),
            ("192.168.11.1", None))

    def test_off_link_tcp_can_replace_the_off_link_ping(self):
        self.assertEqual(
            hw.resolve_targets("nat", "192.168.11.1",
                               "192.0.2.5:9000", "192.168.11.1"),
            ("192.168.11.1", "192.0.2.5:9000"))

    def test_nat_and_redial_reject_only_on_link_targets(self):
        for mode in ("nat", "redial"):
            with self.assertRaises(ValueError) as caught:
                hw.resolve_targets(mode, "192.168.11.1",
                                   "192.168.11.9:80", "192.168.11.1")
            self.assertIn("off-link", str(caught.exception))

    def test_rejects_loopback_multicast_and_bad_tcp_targets(self):
        for mode in ("nat", "smoke"):
            with self.assertRaises(ValueError):
                hw.resolve_targets(mode, "127.0.0.1", None, "192.168.11.1")
        with self.assertRaises(ValueError):
            hw.resolve_targets("nat", "224.0.0.1", None, "192.168.11.1")
        for bad in ("example.com:80", "8.8.8.8", "8.8.8.8:0",
                    "8.8.8.8:65536", "127.0.0.1:80"):
            with self.assertRaises(ValueError):
                hw.resolve_targets("nat", None, bad, "192.168.11.1")


class ResponseTests(unittest.TestCase):
    def test_parse_cwjap_response(self):
        self.assertEqual(
            hw.parse_cwjap_response("\r\n+CWJAP:1,1,10.0.2.2\r\nOK\r\n"),
            (True, True, "10.0.2.2"))
        self.assertEqual(
            hw.parse_cwjap_response(b"+CWJAP:0,0,0.0.0.0\r\nOK\r\n"),
            (False, False, "0.0.0.0"))
        self.assertIsNone(
            hw.parse_cwjap_response("\r\n+CWJAP:FAIL,assoc\r\nERROR\r\n"))


class ValidationTests(unittest.TestCase):
    def parse(self, *argv):
        args = hw.build_parser().parse_args(list(argv))
        return hw.validate_args(args)

    def test_defaults_and_normalization(self):
        args = self.parse("smoke")
        self.assertEqual(args.ping, "192.168.11.1")
        self.assertEqual(args.ssid, "ESP-PPP")
        self.assertEqual(args.psk, "esp32sim")
        args = self.parse("nat")
        self.assertEqual(args.ping, "8.8.8.8")
        self.assertIsNone(args.tcp)
        args = self.parse("nat", "--tcp", "192.0.2.5:9000")
        self.assertEqual(args.tcp, "192.0.2.5:9000")

    def test_on_link_nat_and_redial_targets_rejected(self):
        with self.assertRaises(ValueError):
            self.parse("nat", "--ping", "192.168.11.1")
        with self.assertRaises(ValueError):
            self.parse("redial", "--ping", "192.168.11.1")
        args = self.parse("nat", "--ping", "192.168.11.1",
                          "--tcp", "192.0.2.5:9000")
        self.assertEqual(args.ping, "192.168.11.1")

    def test_wifi_text_validation(self):
        with self.assertRaises(ValueError):
            self.parse("smoke", "--ssid", "")
        with self.assertRaises(ValueError):
            self.parse("smoke", "--ssid", 'bad"ssid')
        with self.assertRaises(ValueError):
            self.parse("smoke", "--psk", "bad\\psk")
        with self.assertRaises(ValueError):
            self.parse("smoke", "--psk", "line\nbreak")
        with self.assertRaises(ValueError):
            self.parse("wrong-psk", "--psk", "same", "--wrong-psk", "same")
        args = self.parse("smoke", "--psk", "")
        self.assertEqual(args.psk, "")

    def test_tcp_payload_options_need_tcp_and_bounds(self):
        with self.assertRaises(ValueError):
            self.parse("nat", "--tcp-send", "hello")
        with self.assertRaises(ValueError):
            self.parse("nat", "--tcp-expect", "hello")
        with self.assertRaises(ValueError):
            self.parse("nat", "--tcp", "192.0.2.5:9000",
                       "--tcp-expect", "x" * 256)
        with self.assertRaises(ValueError):
            self.parse("nat", "--tcp", "192.0.2.5:9000", "--tcp-send", "")

    def test_timeout_and_lcp_bounds(self):
        with self.assertRaises(ValueError):
            self.parse("smoke", "--peer-timeout", "0")
        with self.assertRaises(ValueError):
            self.parse("smoke", "--peer-timeout", "301")
        with self.assertRaises(ValueError):
            self.parse("link-loss", "--lcp-echo-interval", "0")
        with self.assertRaises(ValueError):
            self.parse("link-loss", "--lcp-echo-failure", "0")
        with self.assertRaises(ValueError):
            self.parse("link-loss", "--link-loss-wait", "291")
        args = self.parse("link-loss", "--link-loss-wait", "290")
        self.assertEqual(args.link_loss_wait, 290)

    def test_ppp_addresses_must_differ(self):
        with self.assertRaises(ValueError):
            self.parse("smoke", "--device-ip", "192.168.11.1",
                       "--peer-ip", "192.168.11.1")
        with self.assertRaises(ValueError):
            self.parse("smoke", "--device-ip", "not-an-ip")


class PeerArgumentTests(unittest.TestCase):
    def parse(self, *argv):
        args = hw.build_parser().parse_args(list(argv))
        return hw.validate_args(args)

    def test_smoke_arguments(self):
        args = self.parse("smoke")
        self.assertEqual(
            hw.build_peer_args(args),
            ["--local-ip", "192.168.11.2",
             "--remote-ip", "192.168.11.1",
             "--ping", "192.168.11.1",
             "--timeout", "30"])

    def test_tcp_arguments_and_terminate(self):
        args = self.parse("nat", "--tcp", "192.0.2.5:9000",
                          "--tcp-send", "probe", "--tcp-expect", "reply")
        peer_args = hw.build_peer_args(args, terminate=True)
        self.assertEqual(peer_args[peer_args.index("--ping") + 1], "8.8.8.8")
        self.assertEqual(peer_args[peer_args.index("--tcp") + 1],
                         "192.0.2.5:9000")
        self.assertEqual(peer_args[peer_args.index("--tcp-send") + 1], "probe")
        self.assertEqual(peer_args[peer_args.index("--tcp-expect") + 1],
                         "reply")
        self.assertEqual(peer_args[-1], "--terminate")

    def test_link_loss_arguments(self):
        args = self.parse("link-loss")
        peer_args = hw.build_peer_args(args, wait_link_loss_s=45)
        self.assertEqual(
            peer_args[peer_args.index("--lcp-echo-interval") + 1], "10")
        self.assertEqual(
            peer_args[peer_args.index("--lcp-echo-failure") + 1], "3")
        self.assertEqual(
            peer_args[peer_args.index("--wait-link-loss") + 1], "45")
        self.assertEqual(peer_args[peer_args.index("--timeout") + 1], "55")
        self.assertNotIn("--terminate", peer_args)

    def test_kill_peer_hold_arguments(self):
        args = self.parse("kill-peer")
        peer_args = hw.build_peer_args(args, hold_s=60)
        self.assertEqual(peer_args[peer_args.index("--hold") + 1], "60")
        self.assertEqual(peer_args[peer_args.index("--timeout") + 1], "70")

    def test_invalid_mode_combinations_rejected(self):
        args = self.parse("smoke")
        with self.assertRaises(ValueError):
            hw.build_peer_args(args, hold_s=10, wait_link_loss_s=10)
        with self.assertRaises(ValueError):
            hw.build_peer_args(args, terminate=True, hold_s=10)


class CaptureTransportTests(unittest.TestCase):
    def test_keeps_bytes_read_through_wrapper(self):
        inner = FakeTransport([b"NO CARRIER\r\n"])
        capture = hw.CaptureTransport(inner)
        capture.write(b"tx")
        self.assertEqual(capture.read(0.1), b"NO CARRIER\r\n")
        self.assertEqual(bytes(capture.seen), b"NO CARRIER\r\n")
        capture.close()
        self.assertEqual(bytes(inner.written), b"tx")
        self.assertTrue(inner.closed)


class RunnerModeTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="hw-runner-test-")
        self.addCleanup(self.tmp.cleanup)
        self.run_dir = pathlib.Path(self.tmp.name)

    def run_mode(self, argv, expect_results=None, join_results=None,
                 dial_results=None):
        args = hw.validate_args(
            hw.build_parser().parse_args(list(argv)))
        modem = FakeModem(expect_results, join_results, dial_results)
        peer = ScriptedPeerRunner()
        sleeps = []
        runner = hw.Runner(args, modem, self.run_dir, peer_runner=peer,
                           sleep=sleeps.append)
        detail = runner.run()
        return detail, args, modem, peer, sleeps

    def commands(self, modem, kind):
        return [command for command in modem.commands
                if command[0] == kind]

    def test_smoke_mode_joins_queries_dials_and_closes(self):
        detail, args, modem, peer, sleeps = self.run_mode(
            ["smoke"], expect_results=["OK", "NO CARRIER"])
        self.assertIn("T3/T4 passed", detail)
        self.assertEqual(self.commands(modem, "join")[0][1],
                         'AT+CWJAP="ESP-PPP","esp32sim"')
        self.assertIn(("send", "AT+CWJAP?"), modem.commands)
        self.assertEqual(len(self.commands(modem, "dial")), 1)
        self.assertEqual(len(peer.calls), 1)
        self.assertIn("--terminate", peer.calls[0]["args"])
        self.assertEqual(
            peer.calls[0]["args"][peer.calls[0]["args"].index("--ping") + 1],
            "192.168.11.1")
        self.assertIsInstance(modem.transport, FakeTransport)
        self.assertEqual(sleeps, [])

    def test_wrong_psk_mode_checks_error_no_carrier_and_at(self):
        detail, args, modem, peer, sleeps = self.run_mode(
            ["wrong-psk"], expect_results=["OK"], join_results=["ERROR"],
            dial_results=[("NO CARRIER", b"")])
        self.assertIn("T4b/T9 passed", detail)
        self.assertEqual(self.commands(modem, "join")[0][1],
                         'AT+CWJAP="ESP-PPP","wrong-psk"')
        self.assertEqual(len(self.commands(modem, "dial")), 1)
        self.assertIn(("send", "AT"), modem.commands)
        self.assertEqual(len(peer.calls), 0)

    def test_wrong_psk_mode_fails_when_join_is_accepted(self):
        with self.assertRaises(hw.RunError):
            self.run_mode(["wrong-psk"], join_results=["OK"])

    def test_no_join_mode_dials_without_join(self):
        detail, args, modem, peer, sleeps = self.run_mode(
            ["no-join"], expect_results=["OK"],
            dial_results=[("NO CARRIER", b"")])
        self.assertIn("T10 passed", detail)
        self.assertEqual(self.commands(modem, "join"), [])
        self.assertEqual(len(self.commands(modem, "dial")), 1)
        self.assertIn(("send", "AT"), modem.commands)
        self.assertEqual(len(peer.calls), 0)

    def test_no_join_mode_fails_on_connect(self):
        with self.assertRaises(hw.RunError):
            self.run_mode(["no-join"], expect_results=["OK"])

    def test_nat_mode_uses_off_link_tcp_with_device_ping(self):
        detail, args, modem, peer, sleeps = self.run_mode(
            ["nat", "--ping", "192.168.11.1",
             "--tcp", "192.0.2.5:9000"],
            expect_results=["OK", "NO CARRIER"])
        self.assertIn("T7 passed", detail)
        self.assertIn("ping 192.168.11.1", detail)
        self.assertIn("tcp 192.0.2.5:9000", detail)
        peer_args = peer.calls[0]["args"]
        self.assertIn("--tcp", peer_args)
        self.assertEqual(peer_args[peer_args.index("--tcp") + 1],
                         "192.0.2.5:9000")
        self.assertIn("--terminate", peer_args)

    def test_redial_mode_waits_settles_and_runs_second_session(self):
        detail, args, modem, peer, sleeps = self.run_mode(
            ["redial"],
            expect_results=["OK", "NO CARRIER", "OK", "NO CARRIER"])
        self.assertIn("T7b passed", detail)
        self.assertEqual(len(self.commands(modem, "join")), 2)
        self.assertEqual(len(self.commands(modem, "dial")), 2)
        self.assertEqual(len(peer.calls), 2)
        for call in peer.calls:
            self.assertIn("--terminate", call["args"])
        self.assertEqual(sleeps, [hw.REDIAL_SETTLE_SECONDS])
        command_modes = self.commands(modem, "command_mode")
        self.assertEqual(len(command_modes), 1)
        self.assertEqual(
            command_modes[0][1], hw.COMMAND_MODE_TIMEOUT)
        self.assertIsInstance(modem.transport, FakeTransport)
        peer_waits = self.commands(modem, "expect")
        self.assertIn(("expect", ("NO CARRIER",), hw.NO_CARRIER_TIMEOUT),
                      peer_waits)

    def test_link_loss_mode_passes_lcp_options_and_prompts(self):
        detail, args, modem, peer, sleeps = self.run_mode(
            ["link-loss"], expect_results=["OK"])
        self.assertIn("T11 passed", detail)
        self.assertIn("hold wait", detail)
        peer_args = peer.calls[0]["args"]
        self.assertEqual(
            peer_args[peer_args.index("--lcp-echo-interval") + 1], "10")
        self.assertEqual(
            peer_args[peer_args.index("--lcp-echo-failure") + 1], "3")
        self.assertEqual(
            peer_args[peer_args.index("--wait-link-loss") + 1], "45")
        self.assertEqual(peer_args[peer_args.index("--timeout") + 1], "55")
        self.assertNotIn("--terminate", peer_args)
        self.assertEqual(sleeps, [])

    def test_kill_peer_mode_kills_peer_and_checks_data_mode(self):
        detail, args, modem, peer, sleeps = self.run_mode(
            ["kill-peer"], expect_results=["OK", None])
        self.assertIn("T12 observed", detail)
        self.assertIn("power-cycle", detail)
        peer_args = peer.calls[0]["args"]
        self.assertEqual(peer_args[peer_args.index("--hold") + 1], "60")
        self.assertEqual(peer_args[peer_args.index("--timeout") + 1], "70")
        self.assertTrue(peer.procs[0].killed)
        self.assertEqual(sleeps, [hw.KILL_SETTLE_SECONDS])
        self.assertEqual(modem.commands[-2][:2], ("send", "AT"))
        self.assertEqual(modem.commands[-1][:2],
                         ("expect", ("OK", "ERROR")))

    def test_kill_peer_mode_fails_if_device_answers_at(self):
        with self.assertRaises(hw.RunError):
            self.run_mode(["kill-peer"], expect_results=["OK", "OK"])

    def test_kill_peer_mode_fails_on_serial_error(self):
        with self.assertRaises(hw.RunError) as caught:
            self.run_mode(
                ["kill-peer"],
                expect_results=["OK", OSError("adapter gone")])
        self.assertIn("serial error during T12", str(caught.exception))

    def test_wait_no_carrier_uses_relay_capture_bytes(self):
        args = hw.validate_args(
            hw.build_parser().parse_args(["smoke"]))
        modem = FakeModem()
        inner = FakeTransport([b"NO CARRIER\r\n"])
        capture = hw.CaptureTransport(inner)
        self.assertEqual(capture.read(0.1), b"NO CARRIER\r\n")
        runner = hw.Runner(args, modem, self.run_dir)
        runner._wait_no_carrier(capture, 1.0)
        self.assertEqual(self.commands(modem, "expect"), [])
        self.assertTrue(any("NO CARRIER observed" in note
                            for note in modem.notes))


if __name__ == "__main__":
    unittest.main()
