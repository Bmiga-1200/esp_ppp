#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Burst-delivery regression test for the RFC2217 bridge (VS-HS-02).

Protects single-pass delivery of a full 28-byte LCP burst through an RFC2217
transport.  Needs pySerial (only the RFC2217 transport uses it) and is skipped
when it is not importable, so ``make test-py`` stays stdlib-only.
"""

import importlib.util
import unittest

from . import measure_burst

HAS_PYSERIAL = importlib.util.find_spec("serial") is not None


@unittest.skipUnless(HAS_PYSERIAL, "pySerial is not installed")
class BurstDeliveryTests(unittest.TestCase):
    def test_28_byte_burst_reaches_the_pty_in_one_pass(self):
        payload = measure_burst.lcp_frame()
        passes, delivered = measure_burst.measure(payload)
        self.assertEqual(delivered, payload)
        self.assertEqual(passes, 1,
                         "a whole burst should reach the PTY in one pass")


if __name__ == "__main__":
    unittest.main()
