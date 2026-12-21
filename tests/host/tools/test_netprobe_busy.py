#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Unit tests for the AT+NETTEST BUSY test (stdlib only, no pySerial,
VS-HS-03).

The script under test is ``scripts/netprobe_busy_test.py``.  These tests
protect its pure logic, reader, raw TCP port, and send-after-gap timing
without running it against a device.
"""

import argparse
import pathlib
import socket
import tempfile
import threading
import time
import unittest

from scripts import netprobe_busy_test as nbt


class FakePort:
    """Stand-in for an open pySerial port.  It never imports pySerial.

    Queued bytes are handed out in pieces, like a serial port.  An empty queue
    returns ``b""`` at once, which reads as a timeout.
    """

    def __init__(self):
        self.timeout_writes = 0
        self._timeout = None
        self.incoming = bytearray()
        self.sent = bytearray()
        self.closed = False

    @property
    def timeout(self):
        return self._timeout

    @timeout.setter
    def timeout(self, value):
        self.timeout_writes += 1
        self._timeout = value

    @property
    def in_waiting(self):
        return len(self.incoming)

    def queue(self, data):
        self.incoming += data.encode("latin-1") if isinstance(data, str) else data

    def write(self, data):
        self.sent += data

    def read(self, size=1):
        if not self.incoming:
            return b""
        data = bytes(self.incoming[:size])
        del self.incoming[:size]
        return data

    def close(self):
        self.closed = True


class ScriptedPort(FakePort):
    """Fake modem: a probe answers after a delay, a second command gets BUSY.

    ``probe_delay`` is the time between ``AT+NETTEST`` and its result.  While
    that probe runs, ``AT+NETTEST`` and ``ATD`` answer ``BUSY``.  With
    ``drop_result`` the probe result is never sent, so the reply is only BUSY.
    """

    def __init__(self, probe_delay=0.150, busy_delay=0.001, drop_result=False):
        super().__init__()
        self.probe_delay = probe_delay
        self.busy_delay = busy_delay
        self.drop_result = drop_result
        self.probe_end = 0.0
        self.pending = []  # (release time, bytes) pairs

    def later(self, delay, text):
        self.pending.append((time.monotonic() + delay, text.encode("latin-1")))

    def _release(self):
        now = time.monotonic()
        ready = [item for item in self.pending if item[0] <= now]
        self.pending = [item for item in self.pending if item[0] > now]
        for _, data in ready:
            self.incoming += data

    @property
    def in_waiting(self):
        self._release()
        return len(self.incoming)

    def write(self, data):
        super().write(data)
        command = bytes(data).decode("latin-1").rstrip("\r")
        running = time.monotonic() < self.probe_end
        if command.startswith("AT+NETTEST"):
            if running:
                self.later(self.busy_delay, "\r\nBUSY\r\n")
            else:
                self.probe_end = time.monotonic() + (self.probe_delay or 0)
                if not self.drop_result:
                    self.later(self.probe_delay, "\r\n+NETTEST:OK\r\nOK\r\n")
        elif command.startswith("ATD"):
            self.later(self.busy_delay,
                       "\r\nBUSY\r\n" if running else "\r\nCONNECT\r\n")
        elif command.startswith("AT+CWJAP"):
            self.later(self.busy_delay,
                       "\r\nBUSY\r\n" if running else "\r\nOK\r\n")
        elif command.upper() == "ATE0":
            self.later(self.busy_delay, "\r\nOK\r\n")

    def read(self, size=1):
        self._release()
        return super().read(size)


class SessionMixin:
    """Build a Session over a fake port with a transcript in a temp folder."""

    def setUp(self):
        super().setUp()
        self.tmpdir = tempfile.TemporaryDirectory(prefix="netprobe-busy-")
        self.addCleanup(self.tmpdir.cleanup)

    def make_session(self, *chunks, echo=False):
        self.port = FakePort()
        for chunk in chunks:
            self.port.queue(chunk)
        self.session = nbt.Session(
            self.port, pathlib.Path(self.tmpdir.name) / "transcript.txt",
            echo=echo)
        self.addCleanup(self.session.close)
        return self.session

    def make_scripted(self, **kwargs):
        self.port = ScriptedPort(**kwargs)
        self.session = nbt.Session(
            self.port, pathlib.Path(self.tmpdir.name) / "transcript.txt",
            echo=False)
        self.addCleanup(self.session.close)
        return self.session


class RawTcpPortTests(unittest.TestCase):
    def setUp(self):
        self.server = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.server.bind(("127.0.0.1", 0))
        self.server.listen(1)
        self.port = self.server.getsockname()[1]
        self.conns = []
        self.ready = threading.Event()

        def accept():
            conn, _ = self.server.accept()
            self.conns.append(conn)
            self.ready.set()

        self.thread = threading.Thread(target=accept, daemon=True)
        self.thread.start()

    def tearDown(self):
        for conn in self.conns:
            conn.close()
        self.server.close()
        self.thread.join(timeout=1.0)

    def test_parse_tcp_url_accepts_socket_and_tcp(self):
        self.assertEqual(nbt.parse_tcp_url("socket://127.0.0.1:4101"),
                         ("127.0.0.1", 4101))
        self.assertEqual(nbt.parse_tcp_url("tcp://localhost:9"),
                         ("localhost", 9))
        with self.assertRaises(ValueError):
            nbt.parse_tcp_url("rfc2217://localhost:4000")
        with self.assertRaises(ValueError):
            nbt.parse_tcp_url("socket://localhost:0")

    def test_raw_port_reads_in_waiting_and_writes(self):
        port = nbt.RawTcpPort("127.0.0.1", self.port, timeout=0.01)
        try:
            self.ready.wait(2.0)
            conn = self.conns[0]
            port.write(b"ATE0\r")
            self.assertEqual(conn.recv(16), b"ATE0\r")
            self.assertEqual(port.in_waiting, 0)
            self.assertEqual(port.read(4), b"")
            conn.sendall(b"OK\r\n")
            deadline = time.monotonic() + 1.0
            while port.in_waiting == 0 and time.monotonic() < deadline:
                time.sleep(0.01)
            self.assertEqual(port.read(4), b"OK\r\n")
            self.assertEqual(port.read(4), b"")
        finally:
            port.close()

    def test_open_port_returns_raw_tcp(self):
        port = nbt.open_port("socket://127.0.0.1:%d" % self.port)
        self.assertIsInstance(port, nbt.RawTcpPort)
        port.close()
        self.assertIsNone(nbt.open_port("rfc2217://localhost:4000"))


class CommandBuilderTests(unittest.TestCase):
    def test_join_command(self):
        self.assertEqual(nbt.join_command(),
                         'AT+CWJAP="ESP-PPP","esp32sim"')
        self.assertEqual(nbt.join_command("lab", "secret"),
                         'AT+CWJAP="lab","secret"')
        self.assertEqual(nbt.join_command("lab", ""),
                         'AT+CWJAP="lab",""')

    def test_nettest_command(self):
        self.assertEqual(nbt.nettest_command("192.0.2.5:443"),
                         'AT+NETTEST="192.0.2.5",443')
        for bad in ("192.0.2.5", "192.0.2.5:0", "192.0.2.5:70000"):
            with self.assertRaises(ValueError):
                nbt.nettest_command(bad)


class ClassifierTests(unittest.TestCase):
    def test_busy(self):
        reply = nbt.classify("\r\nBUSY\r\n")
        self.assertEqual(reply.kind, "BUSY")
        self.assertTrue(nbt.complete(reply))
        self.assertEqual(reply.size, 4)
        self.assertEqual(reply.escaped, "BUSY")

    def test_ok(self):
        reply = nbt.classify("\r\nOK\r\n")
        self.assertEqual(reply.kind, "OK")
        self.assertEqual(reply.raw, "OK")

    def test_error(self):
        self.assertEqual(nbt.classify("\r\nERROR\r\n").kind, "ERROR")

    def test_connect(self):
        self.assertEqual(nbt.classify("\r\nCONNECT\r\n").kind, "CONNECT")

    def test_no_carrier_is_not_a_connect(self):
        self.assertEqual(nbt.classify("\r\nNO CARRIER\r\n").kind, "NO CARRIER")

    def test_probe_fail_carries_reason_and_final_error(self):
        reply = nbt.classify("\r\n+NETTEST:FAIL,CONNECT_REFUSED\r\nERROR\r\n")
        self.assertEqual(reply.kind, "NETTEST_FAIL")
        self.assertEqual(reply.reason, "CONNECT_REFUSED")
        self.assertEqual(reply.final, "ERROR")
        self.assertTrue(nbt.complete(reply))

    def test_probe_ok_needs_the_final_ok_line(self):
        half = nbt.classify("\r\n+NETTEST:OK\r\n")
        self.assertEqual(half.kind, "NETTEST_OK")
        self.assertEqual(half.final, "")
        self.assertFalse(nbt.complete(half))

        whole = nbt.classify("\r\n+NETTEST:OK\r\nOK\r\n")
        self.assertEqual(whole.final, "OK")
        self.assertTrue(nbt.complete(whole))
        self.assertEqual(whole.raw, "+NETTEST:OK\r\nOK")

    def test_empty_buffer_is_no_reply(self):
        self.assertIsNone(nbt.classify(""))

    def test_partial_word_is_no_reply(self):
        self.assertIsNone(nbt.classify("\r\nBUS"))

    def test_early_reply_wins_over_a_later_one(self):
        reply = nbt.classify("\r\nBUSY\r\nOK\r\n")
        self.assertEqual(reply.kind, "BUSY")


class ReaderTests(SessionMixin, unittest.TestCase):
    def test_timeout_returns_none(self):
        session = self.make_session()
        reply, at_ms = session.wait_reply(("BUSY",), 0.01)
        self.assertIsNone(reply)
        self.assertIsNone(at_ms)

    def test_reads_busy_and_clears_the_buffer(self):
        session = self.make_session("\r\nBUSY\r\n")
        reply, at_ms = session.wait_reply(("BUSY",), 0.5)
        self.assertEqual(reply.kind, "BUSY")
        self.assertIsNotNone(at_ms)
        self.assertNotIn("BUSY", session.buffer)

    def test_waits_for_the_closing_line_of_a_result(self):
        session = self.make_session("\r\n+NETTEST:OK\r\n")
        reply, _ = session.wait_reply(nbt.RESULT_KINDS, 0.01)
        self.assertIsNone(reply)  # no closing OK is present yet
        self.port.queue("OK\r\n")
        reply, _ = session.wait_reply(nbt.RESULT_KINDS, 0.5)
        self.assertEqual(reply.kind, "NETTEST_OK")
        self.assertEqual(reply.final, "OK")

    def test_drain_takes_only_bytes_already_waiting(self):
        session = self.make_session("\r\n+NETTEST:OK\r\nOK\r\n")
        early = session.drain_result()
        self.assertIsNotNone(early)
        reply, _ = early
        self.assertEqual(reply.kind, "NETTEST_OK")
        self.assertNotIn("NETTEST", session.buffer)

    def test_drain_does_not_wait(self):
        session = self.make_session()
        started = time.monotonic()
        self.assertIsNone(session.drain_result())
        self.assertLess(time.monotonic() - started, 0.05)

    def test_the_port_timeout_is_set_once_and_never_changed(self):
        session = self.make_session("\r\nBUSY\r\n")
        self.assertEqual(self.port.timeout, nbt.READ_TIMEOUT)
        self.assertEqual(self.port.timeout_writes, 1)
        session.wait_reply(("BUSY",), 0.5)
        session.collect_after(0.01)
        self.assertEqual(self.port.timeout_writes, 1)

    def test_send_adds_cr_and_writes_the_transcript(self):
        session = self.make_session()
        sent_ms = session.send("ATE0")
        self.assertEqual(bytes(self.port.sent), b"ATE0\r")
        self.assertEqual(session.commands[0], ("ATE0", sent_ms))
        session.close()
        text = (pathlib.Path(self.tmpdir.name) / "transcript.txt").read_text()
        self.assertIn("TX 5 B", text)
        self.assertIn("[t=", text)


class TranscriptTests(SessionMixin, unittest.TestCase):
    def test_rx_chunks_join_across_split_reads(self):
        session = self.make_session("+NETTEST:FA")
        session._read()
        self.port.queue("IL,CONNECT_TIMEOUT\r\nERROR\r\n")
        session._read()
        session.send("AT+NETTEST=\"192.0.2.1\",443")
        session.note("note +NETTEST:FAIL,CONNECT_TIMEOUT")
        session.close()
        transcript = (pathlib.Path(self.tmpdir.name)
                      / "transcript.txt").read_text(encoding="utf-8")
        self.assertEqual(transcript.count(" RX "), 2)
        received = nbt.transcript_rx_text(transcript)
        self.assertEqual(received,
                         "+NETTEST:FAIL,CONNECT_TIMEOUT\r\nERROR\r\n")
        self.assertEqual(
            received.count("+NETTEST:FAIL,CONNECT_TIMEOUT"), 1)


class VerdictTests(unittest.TestCase):
    def test_pass_when_busy_came_after_the_send_and_before_the_result(self):
        status, _ = nbt.overlap_verdict("BUSY", 1000, 1020, 1150)
        self.assertEqual(status, "PASS")

    def test_inconclusive_when_the_result_came_before_the_second_send(self):
        status, reason = nbt.overlap_verdict("BUSY", 1000, 1020, 1010)
        self.assertEqual(status, "INCONCLUSIVE")
        self.assertIn("too long", reason)
        self.assertIn("10 ms probe", reason)
        self.assertIn("20 ms", reason)

    def test_result_at_the_sending_instant_is_inconclusive(self):
        self.assertEqual(nbt.overlap_verdict("BUSY", 1000, 1020, 1020)[0],
                         "INCONCLUSIVE")

    def test_early_result_wins_even_when_the_later_reply_is_busy(self):
        # The probe is over when the second command goes out, so BUSY at that
        # point proves nothing about the overlap.
        self.assertEqual(nbt.overlap_verdict("BUSY", 1000, 1020, 1005)[0],
                         "INCONCLUSIVE")

    def test_second_command_not_busy_is_fail(self):
        self.assertEqual(nbt.overlap_verdict("OK", 1000, 1020, 1150)[0], "FAIL")
        self.assertEqual(nbt.overlap_verdict("CONNECT", 1000, 1020, 1150)[0],
                         "FAIL")

    def test_second_command_answering_a_result_is_fail(self):
        self.assertEqual(
            nbt.overlap_verdict("NETTEST_OK", 1000, 1020, 1150)[0], "FAIL")

    def test_missing_probe_result_is_fail(self):
        status, reason = nbt.overlap_verdict("BUSY", 1000, 1020, None)
        self.assertEqual(status, "FAIL")
        self.assertIn("never arrived", reason)

    def test_no_reply_to_the_second_command_is_fail(self):
        self.assertEqual(nbt.overlap_verdict(None, 1000, 1020, None)[0],
                         "FAIL")


class OverlapTests(SessionMixin, unittest.TestCase):
    def test_second_command_goes_out_after_the_gap_not_after_the_reply(self):
        session = self.make_scripted(probe_delay=0.150)
        status, detail, entered_ppp = nbt.overlap(session, 20, nbt.NETTEST, "A")
        self.assertEqual(status, "PASS")
        self.assertFalse(entered_ppp)
        first_ms = session.commands[0][1]
        second_ms = session.commands[1][1]
        self.assertGreaterEqual(second_ms - first_ms, 18)
        self.assertLess(second_ms - first_ms, 100)  # far from the 150 ms probe reply
        self.assertIn("reply to it BUSY", detail)
        self.assertIn("+NETTEST:OK\\r\\nOK", detail)
        self.assertRegex(detail, r"actual gap \d+ ms")
        self.assertRegex(detail, r"probe duration 1\d\d ms")

    def test_inconclusive_when_the_result_arrives_before_the_second_send(self):
        session = self.make_scripted(probe_delay=0.005)
        status, detail, _ = nbt.overlap(session, 20, nbt.NETTEST, "A")
        self.assertEqual(status, "INCONCLUSIVE")
        self.assertIn("too long", detail)
        self.assertIn("re-run with a shorter gap", detail)
        self.assertRegex(detail, r"probe duration \d+ ms")

    def test_fail_when_the_probe_result_never_arrives(self):
        session = self.make_scripted(probe_delay=0.150, drop_result=True)
        status, detail, _ = nbt.overlap(session, 20, nbt.NETTEST, "A",
                                        timeout=0.2)
        self.assertEqual(status, "FAIL")
        self.assertIn("never arrived", detail)
        self.assertIn("reply to it BUSY", detail)

    def test_dial_answered_connect_is_fail_and_sets_ppp(self):
        session = self.make_scripted(probe_delay=0.001)
        status, detail, entered_ppp = nbt.overlap(session, 20, nbt.DIAL, "B")
        self.assertEqual(status, "INCONCLUSIVE")  # the probe is already over
        self.assertTrue(entered_ppp)
        self.assertIn("CONNECT", detail)

    def test_summary_line_records_probe_duration_and_gap(self):
        session = self.make_scripted(probe_delay=0.050)
        status, detail, _ = nbt.overlap(session, 20, nbt.NETTEST, "A")
        self.assertEqual(status, "PASS")
        path = pathlib.Path(self.tmpdir.name) / "summary.txt"
        self.assertTrue(nbt.write_summary(
            path, [nbt.Check(status, nbt.step_name(20, "A"), detail)]))
        line = path.read_text().splitlines()[0]
        self.assertIn("probe duration", line)
        self.assertRegex(line, r"actual gap \d+ ms")
        self.assertIn("\t", line)


class RunTests(SessionMixin, unittest.TestCase):
    def test_dial_runs_once_and_last(self):
        session = self.make_scripted(probe_delay=0.080)
        checks = []
        ok = nbt.run(argparse.Namespace(gaps=[20, 50]), session, checks)
        self.assertTrue(ok)
        dials = [command for command, _ in session.commands
                 if command == nbt.DIAL]
        # Overlap B runs at both gaps, then the single dial comes last.
        self.assertEqual(len(dials), 3)
        self.assertEqual(session.commands[-1][0], nbt.DIAL)
        self.assertEqual(checks[-1].name, "dial")
        self.assertEqual(checks[-1].status, "PASS")
        self.assertIn("Device is now in PPP", checks[-1].detail)
        names = [check.name for check in checks]
        self.assertIn(nbt.step_name(50, "B"), names)

    def test_custom_join_and_probe_are_used(self):
        session = self.make_scripted(probe_delay=0.080)
        args = argparse.Namespace(
            gaps=[20], join='AT+CWJAP="lab","secret"',
            nettest='AT+NETTEST="192.0.2.5",443')
        checks = []
        self.assertTrue(nbt.run(args, session, checks))
        commands = [command for command, _ in session.commands]
        self.assertIn('AT+CWJAP="lab","secret"', commands)
        self.assertIn('AT+NETTEST="192.0.2.5",443', commands)

    def test_no_final_dial_when_overlap_b_dials(self):
        session = self.make_scripted(probe_delay=0.001)  # the probe is over at once
        checks = []
        ok = nbt.run(argparse.Namespace(gaps=[20]), session, checks)
        self.assertFalse(ok)
        dials = [command for command, _ in session.commands
                 if command == nbt.DIAL]
        self.assertEqual(len(dials), 1)  # overlap B's ATD is the only dial
        self.assertEqual(checks[-1].name, "dial")
        self.assertEqual(checks[-1].status, "FAIL")
        self.assertIn("not run", checks[-1].detail)


class PlanTests(unittest.TestCase):
    def test_first_gap_gets_a_b_c_and_later_gaps_get_a_b(self):
        plan = nbt.plan_overlaps([20, 50])
        self.assertEqual([(gap, letter) for gap, letter, _ in plan],
                         [(20, "A"), (20, "B"), (20, "C"),
                          (50, "A"), (50, "B")])

    def test_plan_commands_match_letters(self):
        plan = nbt.plan_overlaps([20, 50])
        by_letter = {letter: command for _, letter, command in plan}
        self.assertEqual(by_letter["A"], nbt.NETTEST)
        self.assertEqual(by_letter["B"], nbt.DIAL)
        self.assertEqual(by_letter["C"], nbt.JOIN)
        custom = nbt.plan_overlaps([20], join='AT+CWJAP="lab",""')
        self.assertEqual(custom[2][2], 'AT+CWJAP="lab",""')

    def test_default_gaps_are_shorter_than_the_probe(self):
        self.assertEqual(nbt.GAPS_MS, (20, 50))
        self.assertLess(max(nbt.GAPS_MS), 150)

    def test_step_names(self):
        self.assertEqual(nbt.step_name(20, "A"),
                         "overlap A gap 20 ms: second AT+NETTEST")
        self.assertEqual(nbt.step_name(50, "B"), "overlap B gap 50 ms: ATD")


class SummaryTests(unittest.TestCase):
    def setUp(self):
        self.tmpdir = tempfile.TemporaryDirectory(prefix="netprobe-busy-")
        self.addCleanup(self.tmpdir.cleanup)
        self.path = pathlib.Path(self.tmpdir.name) / "summary.txt"

    def test_one_line_per_check_with_status_bytes_and_timing(self):
        checks = [nbt.Check("PASS", "overlap A gap 20 ms: second AT+NETTEST",
                            'BUSY (4 B) at t=1200 ms; probe duration 150 ms'),
                  nbt.Check("FAIL", "dial", "no reply (timeout)")]
        ok = nbt.write_summary(self.path, checks)
        self.assertFalse(ok)
        lines = self.path.read_text().splitlines()
        self.assertEqual(len(lines), 2)
        self.assertTrue(lines[0].startswith("PASS\toverlap A gap 20 ms"))
        self.assertIn("4 B", lines[0])
        self.assertIn("t=1200 ms", lines[0])
        self.assertTrue(lines[1].startswith("FAIL\tdial"))

    def test_all_pass_is_true(self):
        checks = [nbt.Check("PASS", "a", ""), nbt.Check("PASS", "b", "")]
        self.assertTrue(nbt.write_summary(self.path, checks))

    def test_inconclusive_is_not_pass(self):
        checks = [nbt.Check("PASS", "a", ""),
                  nbt.Check("INCONCLUSIVE", "b", "result came first")]
        self.assertFalse(nbt.write_summary(self.path, checks))
        self.assertIn("INCONCLUSIVE\tb", self.path.read_text())

    def test_no_checks_is_not_pass(self):
        self.assertFalse(nbt.write_summary(self.path, []))

    def test_fill_missing_adds_fail_lines_for_steps_never_reached(self):
        plan = nbt.plan_overlaps([20])
        checks = [nbt.Check("PASS", "ATE0", "")]
        nbt.fill_missing(checks, plan)
        names = [check.name for check in checks]
        self.assertIn(nbt.step_name(20, "C"), names)
        self.assertIn("dial", names)
        statuses = {check.name: check.status for check in checks}
        self.assertEqual(statuses[nbt.step_name(20, "C")], "FAIL")
        self.assertEqual(statuses["dial"], "FAIL")


if __name__ == "__main__":
    unittest.main()
