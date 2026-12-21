#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Unit tests for the bridge trace decoder (stdlib only, VS-HS-02).

Protects incremental per-direction frame reassembly and FCS error reporting.
"""

import os
import shutil
import tempfile
import unittest

from scripts.ppp import decode_trace, wire


def build_hand_trace(path):
    """Write one valid LCP Configure-Request and one bad-FCS frame.

    The valid frame is split across two trace records to exercise the
    per-direction incremental decoder.  The bad frame has its Magic-Number
    byte changed after the FCS was computed, so the FCS must fail while the
    header (protocol, code, id) is still parseable.
    """
    options = (wire.build_option(1, b"\x05\xdc")
               + wire.build_option(5, b"\x12\x34\x56\x78"))
    good = wire.encode_frame(0xC021, wire.build_ctrl(1, 7, options))
    bad = wire.encode_frame(0xC021, wire.build_ctrl(1, 9, options))
    if b"\x34" not in bad:
        raise AssertionError("the test frame has no byte to corrupt")
    bad = bad.replace(b"\x34", b"\x35", 1)

    chunks = [
        (1.000, "DEV->PTY", good[:5]),
        (2.000, "DEV->PTY", good[5:]),
        (3.000, "PTY->DEV", bad),
    ]
    with open(path, "w", encoding="ascii") as handle:
        for time_ms, direction, data in chunks:
            handle.write("%.3f %s %d\n%s\n" % (
                time_ms, direction, len(data), data.hex(" ")))
    return path


class DecodeTraceTests(unittest.TestCase):
    def setUp(self):
        self.tmpdir = tempfile.mkdtemp(prefix="ppp-bridge-trace-")
        self.path = os.path.join(self.tmpdir, "trace.txt")
        build_hand_trace(self.path)

    def tearDown(self):
        shutil.rmtree(self.tmpdir, ignore_errors=True)

    def test_split_lcp_request_is_reassembled_and_options_are_shown(self):
        lines = decode_trace.decode(self.path)
        self.assertEqual(len(lines), 2)
        first = lines[0]
        self.assertTrue(first.startswith("2.000ms "), first)
        self.assertIn("DEV->PTY", first)
        self.assertIn("LCP Configure-Request", first)
        self.assertIn("id=7", first)
        self.assertIn("FCS ok", first)
        self.assertIn("MRU=1500", first)
        self.assertIn("Magic-Number=0x12345678", first)

    def test_bad_fcs_is_reported(self):
        lines = decode_trace.decode(self.path)
        second = lines[1]
        self.assertIn("PTY->DEV", second)
        self.assertIn("FCS BAD", second)
        self.assertIn("LCP Configure-Request", second)
        self.assertIn("id=9", second)


if __name__ == "__main__":
    unittest.main()
