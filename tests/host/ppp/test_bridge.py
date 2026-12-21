#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Unit tests for the raw-TCP/RFC2217-to-PTY bridge (stdlib only, VS-HS-02).

These tests protect byte-transparent bidirectional delivery, buffering before
a PTY slave opens, symlink handling and close safety, and trace totals
without loss.
"""

import os
import select
import shutil
import socket
import tempfile
import threading
import time
import tty
import unittest

from scripts.ppp import bridge


class FakeRemote:
    """Loopback stand-in for the RFC2217 transport."""

    def __init__(self):
        self.incoming = bytearray()
        self.sent = bytearray()
        self.closed = False

    def inject(self, data):
        self.incoming += data

    def read_available(self):
        data = bytes(self.incoming)
        self.incoming.clear()
        return data

    def write(self, data):
        self.sent += data

    def close(self):
        self.closed = True


class ChunkedRemote(FakeRemote):
    """Remote that moves data in small pieces, like a slow serial driver.

    ``wire.Rfc2217Transport.write`` accepts all bytes or raises (it rejects a
    short write), so this fake completes the buffer itself but commits it to
    its sink in ``max_write`` pieces.  Reads are likewise capped at
    ``max_read`` so both directions cross the bridge in several chunks.
    """

    def __init__(self, max_read=257, max_write=131):
        super().__init__()
        self.max_read = max_read
        self.max_write = max_write
        self.writes = []

    def read_available(self):
        if not self.incoming:
            return b""
        data = bytes(self.incoming[:self.max_read])
        del self.incoming[:len(data)]
        return data

    def write(self, data):
        view = memoryview(data)
        while view:
            piece = bytes(view[:self.max_write])
            self.sent += piece
            self.writes.append(piece)
            view = view[len(piece):]


def read_trace(path):
    """Return ``(time_ms, direction, data)`` records from a bridge trace."""
    with open(path, encoding="ascii") as handle:
        lines = [line.rstrip("\n") for line in handle if line.strip()]
    if len(lines) % 2:
        raise AssertionError("trace has an odd number of lines")
    records = []
    for header, hexline in zip(lines[0::2], lines[1::2]):
        elapsed, direction, count = header.split()
        data = bytes.fromhex(hexline)
        if len(data) != int(count):
            raise AssertionError("trace count does not match the hex dump")
        records.append((float(elapsed), direction, data))
    return records


class BridgeTests(unittest.TestCase):
    def setUp(self):
        self.tmpdir = tempfile.mkdtemp(prefix="ppp-bridge-")
        self.link = os.path.join(self.tmpdir, "ppp-bridge")
        self.remote = FakeRemote()
        self.bridge = bridge.Bridge.create(self.link, self.remote)
        self.slave = None
        self.trace = None

    def tearDown(self):
        if self.slave is not None:
            os.close(self.slave)
            self.slave = None
        self.bridge.close()
        if self.trace is not None:
            self.trace.close()
            self.trace = None
        shutil.rmtree(self.tmpdir, ignore_errors=True)

    def start_trace(self):
        path = os.path.join(self.tmpdir, "trace.txt")
        self.trace = bridge.TraceWriter(path)
        self.bridge.trace = self.trace
        return path

    def open_slave(self):
        """Act like a serial tool: open the symlink and use raw termios."""
        self.slave = os.open(self.link, os.O_RDWR | os.O_NOCTTY)
        tty.setraw(self.slave)
        return self.slave

    def read_slave(self, timeout=1.0):
        readable, _, _ = select.select([self.slave], [], [], timeout)
        self.assertTrue(readable, "no data reached the PTY slave")
        return os.read(self.slave, 4096)

    def test_device_bytes_reach_the_pty_reader(self):
        self.open_slave()
        self.bridge.pump(0)
        self.remote.inject(b"from-device")
        self.bridge.pump(0)
        self.assertEqual(self.read_slave(), b"from-device")

    def test_pty_bytes_reach_the_device(self):
        self.open_slave()
        self.bridge.pump(0)
        os.write(self.slave, b"from-tool")
        self.bridge.pump(0)
        self.assertEqual(bytes(self.remote.sent), b"from-tool")

    def test_eio_without_a_slave_keeps_running_and_buffers(self):
        self.remote.inject(b"early")
        for _ in range(3):
            self.bridge.pump(0)
        self.assertFalse(self.bridge.slave_present)
        self.assertEqual(bytes(self.remote.sent), b"")
        self.assertEqual(bytes(self.bridge.to_slave), b"early")

        self.open_slave()
        self.bridge.pump(0)
        self.assertTrue(self.bridge.slave_present)
        self.assertEqual(self.read_slave(), b"early")

    def test_symlink_points_at_the_pty(self):
        self.assertTrue(os.path.islink(self.link))
        self.assertEqual(os.readlink(self.link), self.bridge.pts_path)
        self.assertTrue(os.path.exists(self.bridge.pts_path))

    def test_symlink_is_removed_on_close(self):
        self.bridge.close()
        self.assertFalse(os.path.lexists(self.link))
        self.assertTrue(self.remote.closed)

    def test_keys_interrupt_stops_run(self):
        def interrupted(timeout=bridge.PUMP_TIMEOUT):
            raise KeyboardInterrupt

        self.bridge.pump = interrupted
        self.assertFalse(self.bridge.run())

    def test_create_refuses_to_replace_a_regular_file(self):
        other = os.path.join(self.tmpdir, "regular")
        with open(other, "w", encoding="utf-8") as handle:
            handle.write("keep")
        with self.assertRaises(OSError):
            bridge.Bridge.create(other, FakeRemote())
        with open(other, encoding="utf-8") as handle:
            self.assertEqual(handle.read(), "keep")

    def test_close_does_not_remove_a_replaced_symlink(self):
        other = os.path.join(self.tmpdir, "other")
        os.symlink(other, self.link + ".tmp")
        os.unlink(self.link)
        os.rename(self.link + ".tmp", self.link)
        self.bridge.close()
        self.assertEqual(os.readlink(self.link), other)
        os.unlink(self.link)

    def test_4k_round_trip_preserves_order_and_trace_totals(self):
        payload = bytes(range(256)) * 16
        self.assertEqual(len(payload), 4096)

        self.remote = ChunkedRemote(max_read=257, max_write=131)
        self.bridge.attach(self.remote)
        self.open_slave()
        self.bridge.pump(0)
        trace_path = self.start_trace()

        # DEV->PTY: the chunked remote feeds the bridge a little at a time.
        self.remote.inject(payload)
        received = bytearray()
        deadline = time.monotonic() + 10.0
        while len(received) < len(payload):
            self.assertLess(time.monotonic(), deadline,
                            "device data did not reach the PTY")
            self.bridge.pump(0)
            readable, _, _ = select.select([self.slave], [], [], 0.05)
            if readable:
                received += os.read(self.slave, 4096)
        self.assertEqual(bytes(received), payload)

        # PTY->DEV: write in pieces so the PTY master also sees a short write.
        deadline = time.monotonic() + 10.0
        offset = 0
        while offset < len(payload):
            piece = payload[offset:offset + 333]
            offset += os.write(self.slave, piece)
            self.bridge.pump(0)
        while len(self.remote.sent) < len(payload):
            self.assertLess(time.monotonic(), deadline,
                            "PTY data did not reach the device")
            self.bridge.pump(0)
        self.assertEqual(bytes(self.remote.sent), payload)

        records = read_trace(trace_path)
        by_direction = {"DEV->PTY": bytearray(), "PTY->DEV": bytearray()}
        for _, direction, data in records:
            self.assertIn(direction, by_direction)
            by_direction[direction] += data
        self.assertEqual(bytes(by_direction["DEV->PTY"]), payload)
        self.assertEqual(bytes(by_direction["PTY->DEV"]), payload)
        self.assertGreater(len(records), 2)
        self.assertTrue(all(time_ms >= 0 for time_ms, _, _ in records))



class RawTcpConnectTests(unittest.TestCase):
    def setUp(self):
        self.server = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.server.bind(("127.0.0.1", 0))
        self.server.listen(1)
        self.port = self.server.getsockname()[1]
        self.conns = []

        def accept():
            conn, _ = self.server.accept()
            self.conns.append(conn)

        self.thread = threading.Thread(target=accept, daemon=True)
        self.thread.start()

    def tearDown(self):
        for conn in self.conns:
            conn.close()
        self.server.close()
        self.thread.join(timeout=1.0)

    def test_connect_once_accepts_socket_and_tcp_urls(self):
        transport = bridge.connect_once(
            "socket://127.0.0.1:%d" % self.port, 115200)
        try:
            self.thread.join(timeout=1.0)
            self.assertTrue(self.conns)
            conn = self.conns[0]
            transport.write(b"hello")
            self.assertEqual(conn.recv(16), b"hello")
            conn.sendall(b"abc")
            conn.sendall(b"def")
            got = b""
            deadline = time.monotonic() + 1.0
            while got != b"abcdef" and time.monotonic() < deadline:
                got += transport.read_available()
                if got != b"abcdef":
                    time.sleep(0.01)
            self.assertEqual(got, b"abcdef")
        finally:
            transport.close()

    def test_connect_once_rejects_unknown_url(self):
        with self.assertRaises(ValueError):
            bridge.connect_once("http://localhost:4000", 115200)


class BridgeRawTcpTests(unittest.TestCase):
    def setUp(self):
        self.tmpdir = tempfile.mkdtemp(prefix="raw-bridge-")
        self.server = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.server.bind(("127.0.0.1", 0))
        self.server.listen(1)
        port = self.server.getsockname()[1]
        self.conns = []

        def accept():
            conn, _ = self.server.accept()
            self.conns.append(conn)

        self.thread = threading.Thread(target=accept, daemon=True)
        self.thread.start()
        remote = bridge.connect_once(
            "tcp://127.0.0.1:%d" % port, 115200)
        self.bridge = bridge.Bridge.create(
            os.path.join(self.tmpdir, "raw-ppp"), remote)
        self.slave = None
        self.thread.join(timeout=1.0)

    def tearDown(self):
        if self.slave is not None:
            os.close(self.slave)
        self.bridge.close()
        for conn in self.conns:
            conn.close()
        self.server.close()
        shutil.rmtree(self.tmpdir, ignore_errors=True)

    def test_burst_from_raw_tcp_reaches_pty_without_loss(self):
        self.slave = os.open(self.bridge.link_path,
                             os.O_RDWR | os.O_NOCTTY)
        tty.setraw(self.slave)
        payload = bytes(range(256)) * 16
        self.conns[0].sendall(payload)
        received = bytearray()
        deadline = time.monotonic() + 5.0
        while len(received) < len(payload):
            self.assertLess(time.monotonic(), deadline,
                            "raw TCP burst did not reach the PTY")
            self.bridge.pump(0)
            readable, _, _ = select.select([self.slave], [], [], 0.02)
            if readable:
                received += os.read(self.slave, 4096)
        self.assertEqual(bytes(received), payload)


if __name__ == "__main__":
    unittest.main()
