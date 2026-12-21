#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Unit tests for buslog parsing and status-LED timing checks (VS-HS-01).

Protects truncation rejection and fast/slow/solid-HIGH timing validation.
"""

import pathlib
import tempfile
import unittest

from . import gpio_trace


class BuslogParserTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="buslog-test-")
        self.addCleanup(self.tmp.cleanup)
        self.path = pathlib.Path(self.tmp.name) / "bus.log"

    def write(self, text):
        self.path.write_text(text, encoding="ascii")

    def test_parses_only_the_requested_pin(self):
        self.write(
            "# buslog\n"
            "1.000 g10^ g9v\n"
            "# 2.000 g10v\n"
            "2.500 g9^ g10v\n"
            "3.000\n"
        )
        edges = gpio_trace.parse_buslog(self.path)
        self.assertEqual(edges, [
            gpio_trace.Edge(1.0, True),
            gpio_trace.Edge(2.5, False),
        ])

    def test_missing_file_raises_buslog_error(self):
        with self.assertRaises(gpio_trace.BuslogError):
            gpio_trace.parse_buslog(self.path)

    def test_dropped_edges_marker_is_an_error(self):
        self.write("# further edges not recorded\n1.0 g10^\n")
        with self.assertRaises(gpio_trace.BuslogError):
            gpio_trace.parse_buslog(self.path)

    def test_omitted_lines_marker_is_an_error(self):
        self.write("# 50 more recorded edges omitted\n1.0 g10^\n")
        with self.assertRaises(gpio_trace.BuslogError):
            gpio_trace.parse_buslog(self.path)


def blink_edges(fast_count=4, slow_count=4):
    t = 0.0
    level = False
    edges = []
    for _ in range(fast_count):
        t += 0.05
        level = not level
        edges.append(gpio_trace.Edge(t, level))
    t += 0.12
    level = not level
    edges.append(gpio_trace.Edge(t, level))
    for _ in range(slow_count):
        t += 0.25
        level = not level
        edges.append(gpio_trace.Edge(t, level))
    if not level:
        t += 0.12
        level = True
        edges.append(gpio_trace.Edge(t, level))
    return edges, t + 3.0


class TimingTests(unittest.TestCase):
    def test_fast_then_slow_then_solid_high_passes(self):
        edges, end = blink_edges()
        report = gpio_trace.verify_led_timing(edges, end)
        self.assertGreaterEqual(report.fast_intervals, 2)
        self.assertGreaterEqual(report.slow_intervals, 2)
        self.assertTrue(report.last_level)
        self.assertAlmostEqual(report.min_fast, 0.05)
        self.assertAlmostEqual(report.min_slow, 0.25)

    def test_final_low_fails(self):
        edges, end = blink_edges()
        if edges[-1].level:
            edges.append(gpio_trace.Edge(edges[-1].time + 0.12, False))
        with self.assertRaises(AssertionError):
            gpio_trace.verify_led_timing(edges, end)

    def test_short_final_plateau_fails(self):
        edges, end = blink_edges()
        with self.assertRaises(AssertionError):
            gpio_trace.verify_led_timing(edges, edges[-1].time + 0.3,
                                         min_solid=1.0)

    def test_slow_before_fast_fails(self):
        edges, end = blink_edges()
        swapped = [gpio_trace.Edge(e.time, e.level)
                   for e in reversed(edges)]
        swapped.reverse()
        # Build slow intervals first, then fast intervals.
        t = 0.0
        level = False
        slow_first = []
        for _ in range(4):
            t += 0.25
            level = not level
            slow_first.append(gpio_trace.Edge(t, level))
        for _ in range(4):
            t += 0.05
            level = not level
            slow_first.append(gpio_trace.Edge(t, level))
        if not level:
            t += 0.12
            slow_first.append(gpio_trace.Edge(t, True))
        with self.assertRaises(AssertionError):
            gpio_trace.verify_led_timing(slow_first, t + 3.0)

    def test_too_few_edges_fails(self):
        with self.assertRaises(AssertionError):
            gpio_trace.verify_led_timing(
                [gpio_trace.Edge(0.05, True), gpio_trace.Edge(0.10, False)],
                5.0)


if __name__ == "__main__":
    unittest.main()
