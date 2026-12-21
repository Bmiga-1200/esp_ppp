#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Unit tests for the shared PPP wire helpers and transports (VS-HS-02).

Protects FCS/framing, control and option encoding, and RFC2217/raw-TCP
transport contracts.
"""

import socket
import struct
import threading
import time
import unittest

from scripts.ppp import wire


class FakeSerial:
    """In-memory stand-in for a pySerial instance."""

    def __init__(self):
        self.timeout = None
        self.rx = bytearray()
        self.tx = bytearray()
        self.flushed = 0
        self.closed = False

    def read(self, size):
        if not self.rx:
            return b""
        data = bytes(self.rx[:size])
        del self.rx[:size]
        return data

    @property
    def in_waiting(self):
        return len(self.rx)

    def write(self, data):
        self.tx += data
        return len(data)

    def flush(self):
        self.flushed += 1

    def close(self):
        self.closed = True


class FcsAndFramingTests(unittest.TestCase):
    def test_fcs_known_check_value(self):
        self.assertEqual(wire.fcs16(b"123456789"), 0x906E)

    def test_frame_roundtrip_with_special_bytes(self):
        payload = bytes((0x00, 0x7E, 0x7D, 0x20, 0xFF, 0x03, 0x11))
        encoded = wire.encode_frame(wire.PPP_LCP, payload)
        self.assertEqual(encoded[0], wire.PPP_FLAG)
        self.assertEqual(encoded[-1], wire.PPP_FLAG)

        decoder = wire.FrameDecoder()
        frames = decoder.feed(encoded)
        self.assertEqual(len(frames), 1)
        protocol, decoded = wire.parse_frame(frames[0])
        self.assertEqual(protocol, wire.PPP_LCP)
        self.assertEqual(decoded, payload)

    def test_decoder_splits_two_frames(self):
        one = wire.encode_frame(wire.PPP_LCP, b"one")
        two = wire.encode_frame(wire.PPP_IP, b"two")
        decoder = wire.FrameDecoder()
        frames = decoder.feed(one + two)
        self.assertEqual([wire.parse_frame(f)[1] for f in frames],
                         [b"one", b"two"])

    def test_bad_fcs_is_rejected(self):
        bad = wire.encode_frame(wire.PPP_LCP, b"data")
        raw = bytearray(wire.FrameDecoder().feed(bad)[0])
        raw[-1] ^= 0xFF
        with self.assertRaises(wire.FrameError):
            wire.parse_frame(bytes(raw))

    def test_compressed_address_control_and_protocol(self):
        body = bytearray((0xFF,))
        body.append(0x21)
        body += b"abc"
        body += struct.pack("<H", wire.fcs16(bytes(body)))
        protocol, payload = wire.parse_frame(bytes(body))
        self.assertEqual(protocol, wire.PPP_IP)
        self.assertEqual(payload, b"abc")


class ControlPacketTests(unittest.TestCase):
    def test_ctrl_roundtrip(self):
        packet = wire.build_ctrl(wire.CONF_REQ, 7, b"opts")
        code, ident, data = wire.parse_ctrl(packet)
        self.assertEqual((code, ident, data), (wire.CONF_REQ, 7, b"opts"))

    def test_option_roundtrip(self):
        raw = wire.build_option(wire.LCP_MRU, struct.pack(">H", 1400))
        self.assertEqual(wire.parse_options(raw),
                         [(wire.LCP_MRU, b"\x05\x78")])


class Rfc2217TransportTests(unittest.TestCase):
    def _transport(self, fake=None, **kwargs):
        fake = fake or FakeSerial()
        calls = {}

        def factory(url, **kw):
            calls["url"] = url
            calls.update(kw)
            return fake

        transport = wire.Rfc2217Transport(
            "rfc2217://localhost:4000", serial_factory=factory, **kwargs)
        return transport, fake, calls

    def test_open_uses_url_baudrate_and_timeout(self):
        transport, _, calls = self._transport(baudrate=115200, timeout=0.25)
        self.assertEqual(calls["url"], "rfc2217://localhost:4000")
        self.assertEqual(calls["baudrate"], 115200)
        self.assertEqual(calls["timeout"], 0.25)
        transport.close()

    def test_read_sets_per_call_timeout_and_drains(self):
        transport, fake, _ = self._transport()
        fake.rx += b"abc"
        self.assertEqual(transport.read(0.05), b"abc")
        self.assertEqual(fake.timeout, 0.05)
        self.assertEqual(transport.read(0.05), b"")
        transport.close()

    def test_write_flushes_all_bytes(self):
        transport, fake, _ = self._transport()
        transport.write(b"frame")
        self.assertEqual(bytes(fake.tx), b"frame")
        self.assertEqual(fake.flushed, 1)
        transport.close()

    def test_short_write_raises(self):
        class ShortSerial(FakeSerial):
            def write(self, data):
                super().write(data[:1])
                return 1

        transport, fake, _ = self._transport(fake=ShortSerial())
        with self.assertRaises(OSError):
            transport.write(b"abcdef")
        self.assertEqual(bytes(fake.tx), b"a")
        transport.close()

    def test_close_closes_serial(self):
        transport, fake, _ = self._transport()
        transport.close()
        self.assertTrue(fake.closed)

    def test_read_available_returns_only_buffered_bytes(self):
        transport, fake, _ = self._transport(timeout=0)
        self.assertEqual(transport.read_available(), b"")
        fake.rx += b"two"
        self.assertEqual(transport.read_available(), b"two")
        self.assertEqual(transport.read_available(), b"")
        transport.close()


class RawTcpTransportTests(unittest.TestCase):
    def setUp(self):
        self.server = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.server.bind(("127.0.0.1", 0))
        self.server.listen(1)
        self.port = self.server.getsockname()[1]
        self.accepted = []
        self.ready = threading.Event()

        def accept():
            conn, _ = self.server.accept()
            self.accepted.append(conn)
            self.ready.set()

        self.thread = threading.Thread(target=accept, daemon=True)
        self.thread.start()
        self.transport = wire.RawTcpTransport("127.0.0.1", self.port)
        self.ready.wait(2.0)
        self.conn = self.accepted[0]

    def tearDown(self):
        self.transport.close()
        self.conn.close()
        self.server.close()
        self.thread.join(timeout=1.0)

    def test_parse_tcp_url_accepts_socket_and_tcp(self):
        self.assertEqual(wire.parse_tcp_url("socket://127.0.0.1:4101"),
                         ("127.0.0.1", 4101))
        self.assertEqual(wire.parse_tcp_url("tcp://localhost:9"),
                         ("localhost", 9))
        with self.assertRaises(ValueError):
            wire.parse_tcp_url("rfc2217://localhost:4000")
        with self.assertRaises(ValueError):
            wire.parse_tcp_url("socket://localhost:0")

    def test_write_read_and_burst_drain(self):
        self.transport.write(b"hello")
        self.assertEqual(self.conn.recv(16), b"hello")
        self.conn.sendall(b"abc")
        self.conn.sendall(b"def")
        got = b""
        deadline = time.monotonic() + 1.0
        while got != b"abcdef" and time.monotonic() < deadline:
            got += self.transport.read_available()
            if got != b"abcdef":
                time.sleep(0.01)
        self.assertEqual(got, b"abcdef")

    def test_read_timeout_returns_empty_then_reads(self):
        self.assertEqual(self.transport.read(0.01), b"")
        self.conn.sendall(b"x")
        self.assertEqual(self.transport.read(1.0), b"x")

    def test_closed_remote_raises_oserror(self):
        self.conn.close()
        with self.assertRaises(OSError):
            deadline = time.monotonic() + 1.0
            while time.monotonic() < deadline:
                self.transport.read(0.1)


if __name__ == "__main__":
    unittest.main()
