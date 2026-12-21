#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Decode a bridge ``--trace FILE`` into PPP frames.

Trace parsing and the one-line display live here.  The async-HDLC deframing,
FCS validation and control/option parsing are reused from
``scripts/ppp/wire.py``:

- ``FrameDecoder.feed``: incremental 0x7E flag and 0x7D escape handling, so a
  frame split across trace chunks still decodes.
- ``parse_frame``: FCS-16 check, ACFC-aware address/control stripping and
  protocol-field parsing.
- ``fcs16``: the RFC 1662 FCS-16 itself.
- ``parse_ctrl`` and ``parse_options``: RFC 1661 control header and CI list.

No framing or FCS code is duplicated here.  The command reads the trace file
named on the command line and prints one description line per HDLC frame to
stdout; it writes no files, needs no privileges and uses only the standard
library.  Exit status is 0 on success and 1 when the trace cannot be read or
decoded.
"""

import argparse
import re
import socket
import sys

try:
    from . import wire
except ImportError:
    import wire  # noqa: E402

PROTOCOLS = {
    0xC021: "LCP",
    0x8021: "IPCP",
    0x8057: "IPV6CP",
    0x80FD: "CCP",
    0x0021: "IP",
}

# IPv6CP and CCP use the same RFC 1661 control header as LCP/IPCP.
CONTROL_PROTOCOLS = frozenset((0xC021, 0x8021, 0x8057, 0x80FD))
OPTION_PROTOCOLS = frozenset((0xC021, 0x8021))

CODES = {
    1: "Configure-Request",
    2: "Configure-Ack",
    3: "Configure-Nak",
    4: "Configure-Reject",
    5: "Terminate-Request",
    6: "Terminate-Ack",
    7: "Code-Reject",
    8: "Protocol-Reject",
    9: "Echo-Request",
    10: "Echo-Reply",
    11: "Discard-Request",
}

LCP_OPTIONS = {
    1: "MRU",
    2: "ACCM",
    3: "Auth-Protocol",
    4: "Quality-Protocol",
    5: "Magic-Number",
    7: "PFC",
    8: "ACFC",
}

IPCP_OPTIONS = {
    1: "IP-Addresses",
    2: "IP-Compression-Protocol",
    3: "IP-Address",
    129: "Primary-DNS",
    131: "Secondary-DNS",
}

HEADER = re.compile(
    r"^\s*([0-9]+(?:\.[0-9]+)?)\s+(DEV->PTY|PTY->DEV)\s+([0-9]+)\s*$")


def iter_chunks(path):
    """Yield ``(time_ms, direction, data)`` records from a bridge trace."""
    with open(path, encoding="ascii") as handle:
        lines = handle.read().splitlines()
    index = 0
    while index < len(lines):
        if not lines[index].strip():
            index += 1
            continue
        match = HEADER.match(lines[index])
        if match is None:
            raise ValueError("bad trace header at line %d" % (index + 1))
        time_ms = float(match.group(1))
        direction = match.group(2)
        count = int(match.group(3))
        index += 1
        while index < len(lines) and not lines[index].strip():
            index += 1
        if index >= len(lines):
            raise ValueError("trace record without a hex dump")
        try:
            data = bytes.fromhex(lines[index].strip())
        except ValueError as exc:
            raise ValueError(
                "bad hex dump at line %d" % (index + 1)) from exc
        if len(data) != count:
            raise ValueError(
                "record says %d bytes but the hex dump has %d"
                % (count, len(data)))
        yield time_ms, direction, data
        index += 1


def iter_frames(chunks):
    """Yield ``(time_ms, direction, raw_frame)`` with per-direction state."""
    decoders = {
        "DEV->PTY": wire.FrameDecoder(),
        "PTY->DEV": wire.FrameDecoder(),
    }
    for time_ms, direction, data in chunks:
        for raw in decoders[direction].feed(data):
            yield time_ms, direction, raw


def format_option(protocol, opt_type, value):
    """Render one CI as ``Name=value`` (or just ``Name`` for flags)."""
    names = LCP_OPTIONS if protocol == 0xC021 else IPCP_OPTIONS
    name = names.get(opt_type, "type-%d" % opt_type)
    if protocol == 0x8021 and opt_type in (3, 129, 131) and len(value) == 4:
        text = socket.inet_ntoa(value)
    elif protocol == 0xC021 and opt_type == 1 and len(value) == 2:
        text = str(int.from_bytes(value, "big"))
    elif protocol == 0xC021 and opt_type == 5 and len(value) == 4:
        text = "0x" + value.hex()
    elif value:
        text = "0x" + value.hex()
    else:
        text = ""
    return "%s=%s" % (name, text) if text else name


def format_frame(time_ms, direction, raw):
    """Return the one-line description for one complete HDLC frame."""
    body = raw[:-2] if len(raw) >= 2 else b""
    fcs_ok = (len(raw) >= 4
              and wire.fcs16(body) == int.from_bytes(raw[-2:], "little"))

    # A bad FCS is still worth decoding.  Recompute the FCS over the body so
    # wire.parse_frame can expose the (possibly corrupted) protocol/code/id.
    shown = raw
    if not fcs_ok and len(raw) >= 2:
        shown = body + int.to_bytes(wire.fcs16(body), 2, "little")
    try:
        protocol, payload = wire.parse_frame(shown)
    except wire.FrameError:
        protocol, payload = None, b""

    if protocol is None:
        proto_name = "?"
    else:
        proto_name = PROTOCOLS.get(protocol, "0x%04x" % protocol)

    fields = ["%.3fms" % time_ms, direction, proto_name]
    status = "FCS ok" if fcs_ok else "FCS BAD"

    if protocol in CONTROL_PROTOCOLS and payload:
        try:
            code, ident, data = wire.parse_ctrl(payload)
        except wire.FrameError:
            code, ident, data = None, None, b""
        if code is not None:
            fields.append(CODES.get(code, "code-0x%02x" % code))
            fields.append("id=%d" % ident)
            fields.append(status)
            if code in (1, 2, 3, 4) and protocol in OPTION_PROTOCOLS:
                try:
                    options = wire.parse_options(data)
                except wire.FrameError:
                    options = []
                if options:
                    fields.append("options: " + ", ".join(
                        format_option(protocol, opt_type, value)
                        for opt_type, value in options))
            return " ".join(fields)

    fields.append("code=-")
    fields.append("id=-")
    fields.append(status)
    return " ".join(fields)


def decode(path):
    """Return one display line per HDLC frame in ``path``."""
    return [format_frame(time_ms, direction, raw)
            for time_ms, direction, raw in iter_frames(iter_chunks(path))]


def parse_args(argv):
    parser = argparse.ArgumentParser(
        description="Decode a bridge --trace file into PPP frames.")
    parser.add_argument("trace", metavar="FILE",
                        help="trace written by bridge.py --trace")
    return parser.parse_args(argv)


def main(argv=None):
    args = parse_args(sys.argv[1:] if argv is None else argv)
    try:
        lines = decode(args.trace)
    except (OSError, ValueError) as exc:
        print("decode_trace: %s" % exc, file=sys.stderr)
        return 1
    for line in lines:
        print(line)
    return 0


if __name__ == "__main__":
    sys.exit(main())
