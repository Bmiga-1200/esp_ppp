#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Parse esp32sim --buslog files and check the status-LED GPIO pattern
(VS-HS-01).
"""

import dataclasses
import pathlib
import re

EDGE_RE = re.compile(r"^g(\d+)([\^v])$")


class BuslogError(ValueError):
    """The buslog is truncated or cannot be parsed."""


@dataclasses.dataclass(frozen=True)
class Edge:
    time: float
    level: bool


@dataclasses.dataclass
class TimingReport:
    edges: int
    fast_intervals: int
    slow_intervals: int
    min_fast: float
    max_fast: float
    min_slow: float
    max_slow: float
    last_time: float
    last_level: bool
    end_time: float


def parse_buslog(path, pin=10):
    """Return the GPIO edges for ``pin`` from a buslog file.

    Raises BuslogError when the observer says that it dropped edges or omitted
    lines, because a timing check must not run on a truncated log.
    """
    edges = []
    path = pathlib.Path(path)
    try:
        lines = path.read_text(encoding="ascii", errors="replace").splitlines()
    except OSError as exc:
        raise BuslogError("cannot read buslog %s: %s" % (path, exc)) from exc
    for line in lines:
        if line.startswith("#"):
            if "further edges not recorded" in line:
                raise BuslogError("buslog dropped edges: %s" % line)
            if "recorded edges omitted" in line:
                raise BuslogError("buslog omitted edge lines: %s" % line)
            continue
        if line.startswith("..."):
            continue
        parts = line.split()
        if not parts:
            continue
        try:
            timestamp = float(parts[0])
        except ValueError as exc:
            raise BuslogError("bad buslog timestamp line: %s" % line) from exc
        for token in parts[1:]:
            match = EDGE_RE.match(token)
            if match and int(match.group(1)) == pin:
                edges.append(Edge(timestamp, match.group(2) == "^"))
    return edges


def _in_range(value, target, tolerance):
    return abs(value - target) <= target * tolerance


def verify_led_timing(edges, end_time, fast_half=0.05, slow_half=0.25,
                      tolerance=0.15, min_fast=2, min_slow=2,
                      min_solid=1.0):
    """Check fast blink, slow blink, then solid high on one GPIO.

    ``end_time`` is the emulated time of the end of the run in seconds.
    Transition intervals between modes are allowed to fall outside both
    ranges.  The final state must be high with no edge during the last
    ``min_solid`` seconds.
    """
    if len(edges) < min_fast + min_slow + 2:
        raise AssertionError("too few edges for timing check: %d" % len(edges))
    for before, after in zip(edges, edges[1:]):
        if before.time > after.time:
            raise AssertionError("buslog edges are not in time order")
        if before.level == after.level:
            raise AssertionError(
                "GPIO level did not change at %.6f s" % after.time)

    deltas = [b.time - a.time for a, b in zip(edges, edges[1:])]
    fast = [d for d in deltas if _in_range(d, fast_half, tolerance)]
    slow = [d for d in deltas if _in_range(d, slow_half, tolerance)]
    if len(fast) < min_fast:
        raise AssertionError("too few fast-blink intervals: %r" % fast)
    if len(slow) < min_slow:
        raise AssertionError("too few slow-blink intervals: %r" % slow)

    # Fast blink must come before slow blink: count fast intervals before the
    # first slow interval, and count slow intervals after it.
    first_slow = next(i for i, d in enumerate(deltas)
                      if _in_range(d, slow_half, tolerance))
    fast_before = [d for d in deltas[:first_slow]
                   if _in_range(d, fast_half, tolerance)]
    if len(fast_before) < min_fast:
        raise AssertionError(
            "fast blink was not observed before slow blink: %r"
            % deltas[:first_slow])
    slow_after = [d for i, d in enumerate(deltas)
                  if i > first_slow and _in_range(d, slow_half, tolerance)]
    if len(slow_after) + 1 < min_slow:
        raise AssertionError("slow blink was not sustained: %r" % slow)

    last = edges[-1]
    plateau = end_time - last.time
    if not last.level:
        raise AssertionError("final GPIO level is low, expected solid high")
    if plateau < min_solid:
        raise AssertionError(
            "final high plateau is only %.3f s (< %.3f s)"
            % (plateau, min_solid))
    return TimingReport(
        edges=len(edges),
        fast_intervals=len(fast),
        slow_intervals=len(slow),
        min_fast=min(fast),
        max_fast=max(fast),
        min_slow=min(slow),
        max_slow=max(slow),
        last_time=last.time,
        last_level=last.level,
        end_time=end_time,
    )
