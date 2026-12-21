#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Shared PPPoS framing, control helpers, and byte transports (VS-HS-02).

The manual PTY bridge (``scripts/ppp/bridge.py``), the trace decoder
(``scripts/ppp/decode_trace.py``) and the esp32sim harness reuse these
helpers; the host lwIP helper (``tests/lwip-peer/``) is the PPP engine for
automated tests.  The module uses only the Python standard library; the
RFC2217 transport imports pySerial lazily when it is instantiated.  Importing
the module has no side effects and no helper runs a privileged command.
"""

import select
import socket
import struct
import time

PPP_FLAG = 0x7E
PPP_ESCAPE = 0x7D
PPP_ESCAPE_XOR = 0x20

PPP_LCP = 0xC021
PPP_IP = 0x0021
CONF_REQ = 1
LCP_MRU = 1

_ESCAPE_BYTES = frozenset((PPP_FLAG, PPP_ESCAPE))


class FrameError(Exception):
    """Raised when a received frame is malformed or has a bad FCS."""


def fcs16(data):
    """RFC 1662 FCS-16 (reflected CRC-16/X-25, init/xorout 0xffff)."""
    crc = 0xFFFF
    for byte in data:
        crc ^= byte
        for _ in range(8):
            if crc & 1:
                crc = (crc >> 1) ^ 0x8408
            else:
                crc >>= 1
    return crc ^ 0xFFFF


def encode_frame(protocol, payload):
    """Build one async-HDLC frame (leading/trailing 0x7e, FCS, escaping)."""
    body = bytearray((0xFF, 0x03))
    body += struct.pack(">H", protocol)
    body += payload
    body += struct.pack("<H", fcs16(bytes(body)))

    out = bytearray((PPP_FLAG,))
    for byte in body:
        if byte in _ESCAPE_BYTES or byte < 0x20:
            out.append(PPP_ESCAPE)
            out.append(byte ^ PPP_ESCAPE_XOR)
        else:
            out.append(byte)
    out.append(PPP_FLAG)
    return bytes(out)


def parse_frame(raw):
    """Validate a de-escaped frame and return ``(protocol, payload)``."""
    if len(raw) < 4:
        raise FrameError("short frame")
    body, fcs_bytes = raw[:-2], raw[-2:]
    if fcs16(body) != struct.unpack("<H", fcs_bytes)[0]:
        raise FrameError("bad FCS")

    # Address/control may be present or compressed away (ACFC).
    if body[:2] == b"\xff\x03":
        body = body[2:]
    elif body[:1] == b"\xff":
        body = body[1:]

    if not body:
        raise FrameError("no protocol field")

    # A protocol field whose first octet is odd is a compressed one octet.
    if body[0] & 1:
        protocol = body[0]
        body = body[1:]
    else:
        if len(body) < 2:
            raise FrameError("truncated protocol field")
        protocol = struct.unpack(">H", body[:2])[0]
        body = body[2:]

    return protocol, bytes(body)


class FrameDecoder:
    """Incremental async-HDLC decoder."""

    def __init__(self):
        self._buf = bytearray()
        self._escape = False
        self._in_frame = False

    def feed(self, data):
        frames = []
        for byte in data:
            if byte == PPP_FLAG:
                if self._in_frame and len(self._buf) >= 2:
                    frames.append(bytes(self._buf))
                self._buf.clear()
                self._escape = False
                self._in_frame = True
                continue

            if not self._in_frame:
                continue

            if self._escape:
                self._buf.append(byte ^ PPP_ESCAPE_XOR)
                self._escape = False
            elif byte == PPP_ESCAPE:
                self._escape = True
            else:
                self._buf.append(byte)
        return frames


def build_ctrl(code, ident, data=b""):
    return bytes((code, ident)) + struct.pack(">H", 4 + len(data)) + data


def parse_ctrl(payload):
    if len(payload) < 4:
        raise FrameError("short control packet")
    code, ident, length = payload[0], payload[1], struct.unpack(">H", payload[2:4])[0]
    if length < 4:
        raise FrameError("bad control length")
    return code, ident, payload[4:min(length, len(payload))]


def build_option(opt_type, value):
    return bytes((opt_type, len(value) + 2)) + value


def parse_options(data):
    options = []
    offset = 0
    while offset < len(data):
        if offset + 2 > len(data):
            raise FrameError("truncated option")
        opt_type, opt_len = data[offset], data[offset + 1]
        if opt_len < 2 or offset + opt_len > len(data):
            raise FrameError("bad option length")
        options.append((opt_type, data[offset + 2:offset + opt_len]))
        offset += opt_len
    return options


class Rfc2217Transport:
    """pySerial RFC2217 transport for a generic ser2net serial bridge.

    pySerial is imported only when this class is instantiated, so the existing
    stdlib-only tests and the PTY path keep working without it.
    """

    def __init__(self, url, baudrate=115200, timeout=0.1, serial_factory=None):
        if serial_factory is None:
            import serial  # noqa: PLC0415 - optional dependency by design
            serial_factory = serial.serial_for_url
        self._serial = serial_factory(url, baudrate=baudrate, timeout=timeout)

    def read(self, timeout=0.1):
        self._serial.timeout = timeout
        return self._serial.read(4096)

    def read_available(self):
        """Return all buffered bytes without waiting for more.

        Intended for callers that create the port with ``timeout=0`` and
        drive the loop with ``select()`` on another descriptor.

        pySerial's RFC2217 ``read(size)`` returns a single queue entry when
        the timeout is zero: ``rfc2217.py`` breaks as soon as
        ``timeout.expired()`` after the first ``get()``.  Its queue holds one
        byte per entry, so asking for ``in_waiting`` bytes still returns one
        byte.  Snapshot the count and drain that many entries here so one
        call returns the whole burst (without changing ``timeout``, whose
        setter renegotiates the RFC2217 port settings).
        """
        remaining = self._serial.in_waiting
        data = bytearray()
        while remaining > 0:
            chunk = self._serial.read(remaining)
            if not chunk:
                break
            data += chunk
            remaining -= len(chunk)
        return bytes(data)

    def write(self, data):
        written = self._serial.write(data)
        self._serial.flush()
        if written != len(data):
            raise OSError("short serial write: %d/%d" % (written, len(data)))

    def close(self):
        self._serial.close()


def parse_tcp_url(target):
    """Return ``(host, port)`` for ``socket://HOST:PORT`` or ``tcp://HOST:PORT``."""
    for prefix in ("socket://", "tcp://"):
        if target.startswith(prefix):
            rest = target[len(prefix):]
            break
    else:
        raise ValueError("expected socket://HOST:PORT or tcp://HOST:PORT, got %r"
                         % target)
    host, sep, port_text = rest.rpartition(":")
    if not sep or not host or not port_text.isdigit():
        raise ValueError("expected HOST:PORT, got %r" % target)
    port = int(port_text)
    if not 1 <= port <= 65535:
        raise ValueError("port must be 1..65535, got %d" % port)
    return host, port


class RawTcpTransport:
    """Raw TCP byte transport for esp32sim ``--uart-tcp``/``--uart1-tcp`` ports.

    The simulator's UART socket is raw: no telnet/RFC2217 negotiation, no baud
    setting.  It serves one client at a time and carries bytes both ways.
    """

    def __init__(self, host, port, connect_timeout=5.0):
        try:
            sock = socket.create_connection((host, port),
                                            timeout=connect_timeout)
        except OSError as exc:
            raise OSError("cannot connect to %s:%d: %s"
                          % (host, port, exc)) from exc
        sock.setblocking(False)
        self._sock = sock

    def read(self, timeout=0.1):
        if self._sock is None:
            raise OSError("TCP transport is closed")
        try:
            readable, _, _ = select.select([self._sock], [], [], timeout)
        except (OSError, ValueError) as exc:
            raise OSError("TCP select failed: %s" % exc) from exc
        if not readable:
            return b""
        try:
            data = self._sock.recv(4096)
        except BlockingIOError:
            return b""
        except OSError as exc:
            raise OSError("TCP read failed: %s" % exc) from exc
        if not data:
            raise OSError("TCP connection closed by remote")
        return data

    def read_available(self):
        """Return every byte already waiting, without waiting for more."""
        if self._sock is None:
            raise OSError("TCP transport is closed")
        data = bytearray()
        while True:
            try:
                readable, _, _ = select.select([self._sock], [], [], 0)
            except (OSError, ValueError) as exc:
                raise OSError("TCP select failed: %s" % exc) from exc
            if not readable:
                return bytes(data)
            try:
                chunk = self._sock.recv(65536)
            except BlockingIOError:
                return bytes(data)
            except OSError as exc:
                raise OSError("TCP read failed: %s" % exc) from exc
            if not chunk:
                if data:
                    return bytes(data)
                raise OSError("TCP connection closed by remote")
            data += chunk

    def write(self, data):
        if self._sock is None:
            raise OSError("TCP transport is closed")
        view = memoryview(data)
        deadline = time.monotonic() + 5.0
        while view:
            left = deadline - time.monotonic()
            if left <= 0:
                raise OSError("TCP write timed out")
            try:
                _, writable, _ = select.select([], [self._sock], [], left)
            except (OSError, ValueError) as exc:
                raise OSError("TCP select failed: %s" % exc) from exc
            if not writable:
                raise OSError("TCP write timed out")
            try:
                written = self._sock.send(view)
            except BlockingIOError:
                continue
            except OSError as exc:
                raise OSError("TCP write failed: %s" % exc) from exc
            if written <= 0:
                raise OSError("TCP connection closed during write")
            view = view[written:]

    def close(self):
        sock, self._sock = self._sock, None
        if sock is not None:
            sock.close()
