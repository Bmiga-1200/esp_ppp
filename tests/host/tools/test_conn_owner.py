# SPDX-License-Identifier: GPL-3.0-only
"""Tests for scripts/attrib/conn_owner.py (VS-HS-03).

The logger is read-only, writes only its log directory, and never opens a
network connection.  These cases use a loopback server created by the test,
a synthetic ``ss`` dump, and a temporary log directory; none contacts
1.1.1.1.
"""

import datetime as dt
import importlib.util
import pathlib
import re
import shutil
import socket
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[3]
LOGGER = ROOT / "scripts" / "attrib" / "conn_owner.py"

SS_OUTPUT = """\
State  Recv-Q Send-Q Local Address:Port Peer Address:Port Process
ESTAB  0      0      192.168.11.2:59490 1.1.1.1:443 users:(("curl",pid=4321,fd=3))
ESTAB  0      0      192.168.11.2:59491 1.1.1.10:443 users:(("curl",pid=4322,fd=3))
ESTAB  0      0      192.168.11.2:59492 1.1.1.1:444 users:(("curl",pid=4323,fd=3))
SYN-SENT 0    1      192.168.11.2:59493 1.1.1.1:443
ESTAB  0      0      192.168.11.2:59494 [::ffff:1.1.1.1]:443 users:(("curl",pid=4324,fd=3))
"""

SS_HEADER = """\
State  Recv-Q Send-Q Local Address:Port Peer Address:Port Process
"""

SS_ONE_MATCH = SS_HEADER + (
    'ESTAB  0      0      192.168.11.2:59490 1.1.1.1:443 '
    'users:(("curl",pid=4321,fd=3))\n')


def load_logger():
    spec = importlib.util.spec_from_file_location("conn_owner", LOGGER)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class ConnOwnerTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not LOGGER.is_file():
            raise AssertionError("missing %s" % LOGGER)
        cls.owner = load_logger()

    def test_filter_keeps_only_peer_1_1_1_1_port_443(self):
        found = self.owner.parse_ss(SS_OUTPUT)

        self.assertEqual(len(found), 2, found)
        self.assertEqual(found[0]["local"], "192.168.11.2:59490")
        self.assertEqual(found[0]["state"], "ESTAB")
        self.assertEqual(found[0]["name"], "curl")
        self.assertEqual(found[0]["pid"], "4321")
        self.assertEqual(found[1]["local"], "192.168.11.2:59493")
        self.assertEqual(found[1]["state"], "SYN-SENT")
        self.assertIsNone(found[1]["name"])

    def test_missing_users_field_prints_unknown_owner(self):
        found = self.owner.parse_ss(SS_OUTPUT)
        stamp = dt.datetime(2026, 12, 14, 18, 0, 0)

        line = self.owner.format_line(found[1], stamp)

        self.assertIn("unknown owner", line)

    def test_log_line_has_time_local_state_owner_and_pid(self):
        conn = {"state": "ESTAB", "local": "192.168.11.2:59490",
                "name": "curl", "pid": "4321"}
        stamp = dt.datetime(2025, 1, 2, 18, 0, 0, 123000)

        line = self.owner.format_line(conn, stamp)

        self.assertTrue(line.startswith("2025-01-02T18:00:00.123 "), line)
        self.assertIn("local=192.168.11.2:59490", line)
        self.assertIn("state=ESTAB", line)
        self.assertIn("owner=curl pid=4321", line)

    @unittest.skipUnless(shutil.which("ss"), "ss is not installed")
    def test_real_loopback_connection_is_not_caught(self):
        server = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        server.bind(("127.0.0.1", 0))
        server.listen(1)
        port = server.getsockname()[1]

        client = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        try:
            client.connect(("127.0.0.1", port))
            output = self.owner.run_ss()

            # The ss dump includes the loopback socket, so the filter rejects
            # a real connection and keeps no 1.1.1.1:443 peer.
            self.assertIn(":%d" % port, output)
            self.assertEqual(self.owner.parse_ss(output), [])
        finally:
            client.close()
            server.close()

    def test_once_writes_one_line_per_match_to_its_own_log(self):
        lines = self.poll_to_file(SS_OUTPUT)
        self.assertEqual(len(lines), 3, lines)
        self.assertIn("poll=1", lines[0])
        self.assertIn("matches=2", lines[0])
        self.assertIn("local=192.168.11.2:59490", lines[1])
        self.assertIn("unknown owner", lines[2])

    def poll_to_file(self, output):
        """Run the logger once with fake ss output and return its log lines."""
        with tempfile.TemporaryDirectory() as tmp:
            original = self.owner.run_ss
            self.owner.run_ss = lambda: output
            try:
                self.assertEqual(
                    self.owner.main(["--log-dir", tmp, "--once"]), 0)
            finally:
                self.owner.run_ss = original

            logs = list(pathlib.Path(tmp).glob("*.log"))
            self.assertEqual(len(logs), 1, logs)
            return logs[0].read_text(encoding="utf-8").splitlines()

    def test_zero_matches_still_writes_a_heartbeat(self):
        lines = self.poll_to_file(SS_HEADER)

        self.assertEqual(len(lines), 1, lines)
        self.assertTrue(re.match(
            r"^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}\.\d{3}"
            r"(?:[+-]\d{2}:\d{2})? poll=1 ss_lines=1 matches=0$", lines[0]),
            lines[0])

    def test_one_match_writes_heartbeat_and_connection_line(self):
        lines = self.poll_to_file(SS_ONE_MATCH)

        self.assertEqual(len(lines), 2, lines)
        self.assertIn("poll=1", lines[0])
        self.assertIn("ss_lines=2", lines[0])
        self.assertIn("matches=1", lines[0])
        self.assertIn("local=192.168.11.2:59490", lines[1])
        self.assertIn("owner=curl pid=4321", lines[1])

    def test_heartbeat_carries_the_poll_number(self):
        stamp = dt.datetime(2025, 1, 2, 18, 0, 0)
        heartbeat, lines = self.owner.poll_once(
            run=lambda: SS_HEADER, now=stamp, number=7)

        self.assertEqual(lines, [])
        self.assertTrue(
            heartbeat.startswith("2025-01-02T18:00:00.000 poll=7 "),
            heartbeat)


if __name__ == "__main__":
    unittest.main()
