#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Measure bridge passes needed to deliver one RFC2217 burst to the PTY
(VS-HS-02).

Uses :class:`fake_rfc2217.FakeRfc2217Server`, which sends the payload with a
single ``socket.send``, and the real bridge with a real ``Rfc2217Transport``.
The regression contract is byte-transparent delivery within bounded bridge
passes.  Run with a Python that has pySerial::

    zephyr/.venv/bin/python tests/host/ppp/measure_burst.py
"""

import os
import select
import shutil
import struct
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
try:
    from scripts.ppp import bridge, wire  # noqa: E402
except ImportError:
    sys.path.insert(0, ROOT)
    from scripts.ppp import bridge, wire  # noqa: E402
try:
    from .fake_rfc2217 import FakeRfc2217Server  # noqa: E402
except ImportError:
    from fake_rfc2217 import FakeRfc2217Server  # noqa: E402


def lcp_frame():
    """Return one 28-byte LCP Configure-Request.

    Laid out exactly as it goes on the wire, without ACCM escaping, so the
    RFC2217 burst is the 28-byte frame under test.  The bridge is
    byte-transparent, so the frame does not need to be re-encodable.
    """
    options = (wire.build_option(1, b"\x05\xdc")   # MRU 1500
               + wire.build_option(2, b"\x00\x00\x00\x00")  # ACCM
               + wire.build_option(5, b"\x12\x34\x56\x78"))  # Magic
    body = b"\xff\x03\xc0\x21" + wire.build_ctrl(1, 7, options)
    frame = b"\x7e" + body + struct.pack("<H", wire.fcs16(body)) + b"\x7e"
    if len(frame) != 28:
        raise AssertionError("expected a 28-byte frame, got %d" % len(frame))
    return frame


def measure(payload, max_passes=200):
    """Return ``(passes, delivered)`` for one burst through the bridge."""
    server = FakeRfc2217Server(payload).start()
    tmpdir = tempfile.mkdtemp(prefix="ppp-bridge-burst-")
    link = os.path.join(tmpdir, "ppp-bridge")
    transport = wire.Rfc2217Transport(
        "rfc2217://127.0.0.1:%d" % server.port, timeout=0)
    burst = bridge.Bridge.create(link, transport)
    slave = os.open(burst.pts_path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    try:
        deadline = time.monotonic() + 5.0
        while transport._serial.in_waiting < len(payload):
            if server.error is not None:
                raise server.error
            if time.monotonic() > deadline:
                raise AssertionError("payload never reached pySerial")
            time.sleep(0.002)

        delivered = bytearray()
        passes = 0
        while len(delivered) < len(payload) and passes < max_passes:
            burst.pump(0)
            passes += 1
            readable, _, _ = select.select([slave], [], [], 0)
            if readable:
                delivered += os.read(slave, 4096)
        return passes, bytes(delivered)
    finally:
        os.close(slave)
        burst.close()
        server.close()
        shutil.rmtree(tmpdir, ignore_errors=True)


def main():
    payload = lcp_frame()
    passes, delivered = measure(payload)
    print("frame bytes: %d" % len(payload))
    print("passes: %d" % passes)
    print("delivered: %d (%s)"
          % (len(delivered), "complete" if delivered == payload else "MISMATCH"))
    return 0 if delivered == payload else 1


if __name__ == "__main__":
    sys.exit(main())
