#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Timed test for the AT+NETTEST BUSY rules.

Typing by hand is not fast enough to make a second AT command arrive while the
first probe is still running, so this script sends the commands itself over a
raw TCP socket (esp32sim UART1, ``socket://HOST:PORT`` or
``tcp://HOST:PORT``).  It uses only the Python standard library; no bridge, no
pppd, no Wokwi and no sudo.  It opens the target once and keeps one read
timeout for the whole run.

The second command goes out at ``first send + gap``, whether or not the probe
has answered.  Nothing waits for the first reply on the way: the gap is a
sleep, not a read.  The 20 ms and 50 ms gaps place the second command inside
a running probe; the measured duration and real gap are printed so a late send
is visible.

One session, in this order:

1. ``ATE0``.  Expect ``OK``.
2. ``AT+CWJAP="<ssid>","<psk>"`` (default ``ESP-PPP``, PSK ``esp32sim``).
   Expect ``OK`` (up to 60 s).
3. Overlap A at a 20 ms gap: ``AT+NETTEST``, then ``AT+NETTEST`` again.
   The probe target defaults to ``1.1.1.1:443`` and can be changed with
   ``--probe HOST:PORT``.  ``--probe 192.0.2.1:443`` selects a reserved
   address that times out deterministically without external network access
   (docs/10-operations-and-diagnostics.md).
4. Overlap B at a 20 ms gap: ``AT+NETTEST``, then ``ATD*99#``.
5. Overlap C at a 20 ms gap: ``AT+NETTEST``, then ``AT+CWJAP``.
6. Overlap A and B again at a 50 ms gap, so the result does not depend on one
   timing value.
7. ``ATD*99#`` once, with no overlap, after every overlap test.  Expect
   ``CONNECT``.  This is the last step: the device then stays in PPP framing.

A check is PASS only when the reply to the second command is ``BUSY`` and the
second command was sent before the first probe's result arrived.  If the
result was already waiting when the second command was sent, the check is
INCONCLUSIVE, not PASS: the gap was too long for that probe, so BUSY would
prove nothing.  The summary and the screen print the measured probe duration
and the real gap between the two sends.

Usage, from the repo:

  python3 scripts/netprobe_busy_test.py --target socket://127.0.0.1:PORT

Use the UART1 TCP address announced by esp32sim (``[emu] UART1 on tcp
HOST:PORT``).  The target must start with ``socket://`` or ``tcp://``.

Results go to ``zephyr/tmp/netprobe-busy-runs/<timestamp>/`` by default:
``summary.txt`` has one line per check (status, bytes received, timing) and
``transcript.txt`` has every byte sent and received with a millisecond
timestamp.  The exit code is 0 only if every overlap check is PASS and the
dial answers CONNECT.

See ``docs/10-operations-and-diagnostics.md`` for the diagnostic tooling
context.  The script opens one raw TCP target, writes only under the runs
directory and runs no privileged command.
"""

import argparse
import ast
import collections
import datetime as dt
import os
import pathlib
import re
import select
import socket
import sys
import time

TARGET = "socket://127.0.0.1:4101"
READ_TIMEOUT = 0.05
READ_SIZE = 256
DEFAULT_SSID = "ESP-PPP"
DEFAULT_PSK = "esp32sim"
DEFAULT_PROBE = "1.1.1.1:443"
NETTEST = 'AT+NETTEST="1.1.1.1",443'
DIAL = "ATD*99#"
GAPS_MS = (20, 50)
JOIN_TIMEOUT = 60.0
REPLY_TIMEOUT = 5.0
COLLECT_TIMEOUT = 15.0
DIAL_TIMEOUT = 20.0
PPP_NOTICE = "Device is now in PPP. Restart the session before any further modem test."
BUSY = "BUSY"
RESULT_KINDS = ("NETTEST_OK", "NETTEST_FAIL")
REPLY_KINDS = ("BUSY", "OK", "ERROR", "CONNECT", "NO CARRIER") + RESULT_KINDS
STEP_LABELS = {"A": "second AT+NETTEST", "B": "ATD", "C": "AT+CWJAP"}

Check = collections.namedtuple("Check", "status name detail")


class Reply(collections.namedtuple("Reply", "kind reason final pos end raw")):
    """One AT reply found in the receive buffer.

    ``kind`` is ``BUSY``, ``OK``, ``ERROR``, ``CONNECT``, ``NO CARRIER``,
    ``NETTEST_OK`` or ``NETTEST_FAIL``.  ``reason`` is the reason of a failed
    probe (``CONNECT_REFUSED`` and so on).  ``final`` is the closing ``OK`` or
    ``ERROR`` line of a probe result, empty until that line arrives.
    """

    __slots__ = ()

    @property
    def size(self):
        """Bytes the reply text covers."""
        return self.end - self.pos

    @property
    def escaped(self):
        """The reply text with control bytes written out (``\\r\\n``)."""
        return self.raw.encode("unicode_escape").decode("ascii")


_LINE = r"(?m)^[ \t]*%s[ \t]*(?=\r?$)"
_BUSY_LINE = re.compile(_LINE % "BUSY")
_OK_LINE = re.compile(_LINE % "OK")
_ERROR_LINE = re.compile(_LINE % "ERROR")
_CONNECT_LINE = re.compile(_LINE % "CONNECT")
_NO_CARRIER_LINE = re.compile(_LINE % "NO CARRIER")
_NETTEST_OK = re.compile(r"\+NETTEST:OK")
_NETTEST_FAIL = re.compile(r"\+NETTEST:FAIL,([A-Z_]+)")


def classify(text):
    """Return the first complete reply in ``text``, or None.  Pure, no I/O.

    ``text`` is the receive buffer decoded one char per byte.  A plain reply
    needs its whole line.  A probe line is reported at once, but ``final``
    stays empty until the closing ``OK`` or ``ERROR`` line is in the buffer,
    so a caller does not take a half-read result for a finished one.
    """
    found = []
    for kind, pattern in (("BUSY", _BUSY_LINE), ("OK", _OK_LINE),
                          ("ERROR", _ERROR_LINE), ("CONNECT", _CONNECT_LINE),
                          ("NO CARRIER", _NO_CARRIER_LINE)):
        match = pattern.search(text)
        if match:
            found.append(Reply(kind, "", "", match.start(), match.end(),
                               match.group(0)))
    match = _NETTEST_OK.search(text)
    if match:
        tail = _OK_LINE.search(text, match.end())
        end = tail.end() if tail else match.end()
        found.append(Reply("NETTEST_OK", "", "OK" if tail else "",
                           match.start(), end, text[match.start():end]))
    match = _NETTEST_FAIL.search(text)
    if match:
        tail = _ERROR_LINE.search(text, match.end())
        end = tail.end() if tail else match.end()
        found.append(Reply("NETTEST_FAIL", match.group(1),
                           "ERROR" if tail else "", match.start(), end,
                           text[match.start():end]))
    if not found:
        return None
    found.sort(key=lambda reply: (reply.pos, -reply.end))
    return found[0]


def complete(reply):
    """True when ``reply`` is not still waiting for its closing line."""
    if reply is None:
        return False
    if reply.kind in RESULT_KINDS:
        return bool(reply.final)
    return True


def overlap_verdict(second_kind, first_ms, second_ms, result_ms):
    """Judge one overlap check.  Return ``(status, reason)``.  Pure.

    ``first_ms`` and ``second_ms`` are the send times of the probe and of the
    second command.  ``result_ms`` is when the probe's result arrived, or None
    if it never did.  ``second_kind`` is the reply to the second command, or
    None if it never came.

    A result that arrived before the second send means no overlap happened, so
    the check is INCONCLUSIVE: the gap was longer than the probe.
    """
    if result_ms is not None and result_ms <= second_ms:
        return ("INCONCLUSIVE",
                "the probe result at t=%d ms arrived before the second command "
                "at t=%d ms: the gap of %d ms was too long for this %d ms "
                "probe, so re-run with a shorter gap"
                % (result_ms, second_ms, second_ms - first_ms,
                   result_ms - first_ms))
    if second_kind is None:
        return "FAIL", "no reply to the second command"
    if second_kind != BUSY:
        return "FAIL", "the second command answered %s, not BUSY" % second_kind
    if result_ms is None:
        return "FAIL", "the probe result never arrived after the BUSY"
    return "PASS", "the second command answered BUSY and the probe result followed"


def join_command(ssid=DEFAULT_SSID, psk=DEFAULT_PSK):
    """Build the AT+CWJAP command for an SSID and optional PSK."""
    return 'AT+CWJAP="%s","%s"' % (ssid, psk)


JOIN = join_command(DEFAULT_SSID, DEFAULT_PSK)


def nettest_command(probe=DEFAULT_PROBE):
    """Build AT+NETTEST from a ``HOST:PORT`` probe target."""
    host, sep, port_text = probe.rpartition(":")
    if not sep or not host or not port_text.isdigit():
        raise ValueError("probe must be HOST:PORT, got %r" % probe)
    port = int(port_text)
    if not 1 <= port <= 65535:
        raise ValueError("probe port must be 1..65535, got %d" % port)
    return 'AT+NETTEST="%s",%d' % (host, port)


def plan_overlaps(gaps, join=JOIN):
    """Return the overlap steps: ``(gap_ms, letter, second command)``.

    The first gap gets tests A, B and C.  Every later gap gets A and B again.
    """
    plan = [(gaps[0], "A", NETTEST),
            (gaps[0], "B", DIAL),
            (gaps[0], "C", join)]
    for gap_ms in gaps[1:]:
        plan.append((gap_ms, "A", NETTEST))
        plan.append((gap_ms, "B", DIAL))
    return plan


def step_name(gap_ms, letter):
    """Name of one overlap check, as it appears in the summary."""
    return "overlap %s gap %d ms: %s" % (letter, gap_ms, STEP_LABELS[letter])


def probe_duration(first_ms, result_ms):
    """Measured probe time, as text for the summary."""
    if result_ms is None:
        return "unknown (no result)"
    return "%d ms" % (result_ms - first_ms)


def describe(reply, at_ms):
    """Readable form of a reply: text, byte count and time."""
    if reply is None:
        return "no reply (timeout)"
    if at_ms is None:
        return '%s (%d B)' % (reply.escaped, reply.size)
    return '%s (%d B) at t=%d ms' % (reply.escaped, reply.size, at_ms)


_RX_TRANSCRIPT_LINE = re.compile(r"^\[t=\s*\d+ ms\] RX \d+ B (.+)$")


def transcript_rx_text(transcript):
    """Return received text joined across chunk-split transcript lines."""
    chunks = []
    for line in transcript.splitlines():
        match = _RX_TRANSCRIPT_LINE.match(line)
        if match:
            chunks.append(ast.literal_eval(match.group(1)))
    return "".join(chunks)


def render_summary(checks):
    """One tab-separated line per check: status, name, detail.  Pure."""
    return ["%s\t%s\t%s" % (check.status, check.name, check.detail)
            for check in checks]


def write_summary(path, checks):
    """Write the summary.  Return True only if every check is PASS."""
    path = pathlib.Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    with open(path, "w", encoding="utf-8") as handle:
        for line in render_summary(checks):
            handle.write(line + "\n")
    return bool(checks) and all(check.status == "PASS" for check in checks)


def fill_missing(checks, plan):
    """Add a FAIL line for every planned check the run never reached."""
    present = {check.name for check in checks}
    for gap_ms, letter, _ in plan:
        name = step_name(gap_ms, letter)
        if name not in present:
            checks.append(Check("FAIL", name,
                                "not run: the session stopped earlier"))
    if "dial" not in {check.name for check in checks}:
        checks.append(Check("FAIL", "dial",
                            "not run: the session stopped earlier"))
    return checks


class Session:
    """Owns the open port and the transcript file for one run.

    The port timeout is set once, in the constructor.  Changing it later can
    change the read timing and stretch the gaps between commands.
    """

    def __init__(self, port, transcript_path, echo=True):
        self.port = port
        self.echo = echo
        self.started = time.monotonic()
        self.buffer = ""
        self.commands = []  # [(command, sent at ms)]
        if port.timeout != READ_TIMEOUT:
            port.timeout = READ_TIMEOUT
        self.transcript = open(transcript_path, "w", encoding="utf-8")

    def ms(self):
        """Milliseconds since the session started."""
        return int(round((time.monotonic() - self.started) * 1000))

    def sleep_until(self, target_ms):
        """Wait until the session clock reads ``target_ms``.  No reads."""
        left = target_ms / 1000.0 - (time.monotonic() - self.started)
        if left > 0:
            time.sleep(left)

    def _log(self, direction, text):
        line = "[t=%6d ms] %s %s" % (self.ms(), direction, text)
        if self.echo:
            print(line, flush=True)
        self.transcript.write(line + "\n")
        self.transcript.flush()

    def note(self, text):
        """Write a note line to the transcript."""
        self._log("--", text)

    def send(self, command):
        """Send one AT line with CR.  Return the send time in ms."""
        wire = (command + "\r").encode("ascii")
        self.port.write(wire)  # write() puts the bytes on the wire; no flush()
        sent_ms = self.ms()
        self.commands.append((command, sent_ms))
        self._log("TX", "%d B %r" % (len(wire), command + "\r"))
        return sent_ms

    def _accept(self, chunk):
        text = chunk.decode("latin-1")  # one char per byte, no data loss
        self._log("RX", "%d B %r" % (len(chunk), text))
        self.buffer += text

    def _read(self):
        """One read with the port's fixed timeout."""
        chunk = self.port.read(READ_SIZE)
        if chunk:
            self._accept(chunk)
        return bool(chunk)

    def wait_reply(self, kinds, timeout):
        """Read until a complete reply of ``kinds`` arrives.

        Return ``(reply, ms)``, or ``(None, None)`` when the timeout runs out.
        The reply is removed from the buffer, so the next wait does not see it
        twice.
        """
        deadline = time.monotonic() + timeout
        while True:
            reply = classify(self.buffer)
            if reply is not None and reply.kind in kinds and complete(reply):
                self.buffer = self.buffer[reply.end:]
                return reply, self.ms()
            if time.monotonic() >= deadline:
                return None, None
            self._read()

    def drain_result(self):
        """Return a complete probe result the port already holds, if any.

        Only bytes already received are read, so this costs no wait and the
        second command still goes out on time.  A result here arrived before
        the second command was sent.
        """
        while True:
            waiting = getattr(self.port, "in_waiting", 0)
            if not waiting:
                break
            chunk = self.port.read(waiting)
            if not chunk:
                break
            self._accept(chunk)
        reply = classify(self.buffer)
        if reply is not None and reply.kind in RESULT_KINDS and complete(reply):
            self.buffer = self.buffer[reply.end:]
            return reply, self.ms()
        return None

    def collect_after(self, timeout, known_result=None):
        """Read until the probe result and the second command's reply arrive.

        Return ``(result, result_ms, second_reply, second_reply_ms)``.  A
        missing item is None with a None time.  ``timeout`` bounds the whole
        wait; each read inside it uses the port's fixed timeout.  Pass
        ``known_result`` when the probe result was already read before the
        second send: then the first reply of any kind answers the second
        command.
        """
        deadline = time.monotonic() + timeout
        result = result_ms = None
        if known_result is not None:
            result, result_ms = known_result
        second_reply = second_reply_ms = None
        while True:
            reply = classify(self.buffer)
            if reply is not None and complete(reply):
                self.buffer = self.buffer[reply.end:]
                if reply.kind in RESULT_KINDS and result is None:
                    result, result_ms = reply, self.ms()
                elif second_reply is None:
                    second_reply, second_reply_ms = reply, self.ms()
                continue
            if result is not None and second_reply is not None:
                return result, result_ms, second_reply, second_reply_ms
            if time.monotonic() >= deadline:
                return result, result_ms, second_reply, second_reply_ms
            self._read()

    def close(self):
        """Close the transcript.  The port belongs to the caller."""
        if not self.transcript.closed:
            self.transcript.close()


def parse_tcp_url(target):
    """Return ``(host, port)`` for ``socket://HOST:PORT`` or ``tcp://HOST:PORT``."""
    for prefix in ("socket://", "tcp://"):
        if target.startswith(prefix):
            rest = target[len(prefix):]
            break
    else:
        raise ValueError("expected socket:// or tcp:// URL, got %r" % target)
    host, sep, port_text = rest.rpartition(":")
    if not sep or not host or not port_text.isdigit():
        raise ValueError("expected HOST:PORT, got %r" % target)
    port = int(port_text)
    if not 1 <= port <= 65535:
        raise ValueError("port must be 1..65535, got %d" % port)
    return host, port


class RawTcpPort:
    """Minimal pySerial-like raw TCP port for the script's timed send/read."""

    def __init__(self, host, port, timeout=READ_TIMEOUT):
        sock = socket.create_connection((host, port), timeout=5.0)
        sock.setblocking(False)
        self._sock = sock
        self._timeout = timeout
        self._buffer = bytearray()

    @property
    def timeout(self):
        return self._timeout

    @timeout.setter
    def timeout(self, value):
        self._timeout = value

    def _check_open(self):
        if self._sock is None:
            raise OSError("TCP port is closed")

    def _read_nowait(self):
        self._check_open()
        while not self._buffer:
            try:
                readable, _, _ = select.select([self._sock], [], [], 0)
            except (OSError, ValueError) as exc:
                raise OSError("TCP select failed: %s" % exc) from exc
            if not readable:
                return
            try:
                data = self._sock.recv(65536)
            except BlockingIOError:
                return
            except OSError as exc:
                raise OSError("TCP read failed: %s" % exc) from exc
            if not data:
                raise OSError("TCP connection closed by remote")
            self._buffer.extend(data)

    @property
    def in_waiting(self):
        self._read_nowait()
        return len(self._buffer)

    def write(self, data):
        self._check_open()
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

    def read(self, size=1):
        self._check_open()
        if not self._buffer:
            try:
                readable, _, _ = select.select([self._sock], [], [],
                                               self._timeout)
            except (OSError, ValueError) as exc:
                raise OSError("TCP select failed: %s" % exc) from exc
            if not readable:
                return b""
            try:
                data = self._sock.recv(max(1, size))
            except BlockingIOError:
                return b""
            except OSError as exc:
                raise OSError("TCP read failed: %s" % exc) from exc
            if not data:
                raise OSError("TCP connection closed by remote")
            return data
        data = bytes(self._buffer[:size])
        del self._buffer[:size]
        return data

    def close(self):
        sock, self._sock = self._sock, None
        if sock is not None:
            sock.close()


def open_port(target):
    """Open a raw TCP target once.  Return it, or None with a message."""
    if not target.startswith(("socket://", "tcp://")):
        print("unsupported target %s: use socket://HOST:PORT or "
              "tcp://HOST:PORT" % target, file=sys.stderr)
        print("Start esp32sim and pass its UART1 TCP URL as --target",
              file=sys.stderr)
        return None
    try:
        host, port = parse_tcp_url(target)
        return RawTcpPort(host, port, timeout=READ_TIMEOUT)
    except (OSError, ValueError) as exc:
        print("cannot open %s: %s" % (target, exc), file=sys.stderr)
        print("Start esp32sim and pass its UART1 TCP URL as --target",
              file=sys.stderr)
        return None


def overlap(session, gap_ms, second, letter, timeout=COLLECT_TIMEOUT,
            probe=NETTEST):
    """Run one overlap check.  Return ``(status, detail, entered_ppp)``.

    The second command goes out at ``first send + gap_ms``, whether or not the
    probe has answered.  Nothing reads the port between the two sends, so the
    reply cannot stretch the gap.
    """
    name = step_name(gap_ms, letter)
    session.note("%s: send the probe, then %r %d ms later"
                 % (name, second, gap_ms))
    first_ms = session.send(probe)
    session.sleep_until(first_ms + gap_ms)
    early = session.drain_result()
    second_ms = session.send(second)
    result, result_ms, second_reply, second_reply_ms = session.collect_after(
        timeout, known_result=early)

    if early is not None:
        result, result_ms = early
    status, reason = overlap_verdict(
        second_reply.kind if second_reply is not None else None,
        first_ms, second_ms, result_ms)
    parts = [reason,
             "asked gap %d ms, actual gap %d ms"
             % (gap_ms, second_ms - first_ms),
             "probe duration %s" % probe_duration(first_ms, result_ms),
             "second command %r sent at t=%d ms" % (second, second_ms),
             "reply to it %s" % describe(second_reply, second_reply_ms),
             "probe result %s" % describe(result, result_ms)]
    if result_ms is not None:
        parts.append("%+d ms after the second command" % (result_ms - second_ms))
    session.note("%s: %s; actual gap %d ms, probe duration %s"
                 % (name, status, second_ms - first_ms,
                    probe_duration(first_ms, result_ms)))
    entered_ppp = second_reply is not None and second_reply.kind == "CONNECT"
    return status, "; ".join(parts), entered_ppp


def run(args, session, checks):
    """Run the whole sequence.  Return True if the dial reached CONNECT."""
    join = getattr(args, "join", JOIN)
    nettest = getattr(args, "nettest", NETTEST)
    plan = plan_overlaps(args.gaps, join=join)

    session.send("ATE0")
    reply, at_ms = session.wait_reply(("OK", "ERROR"), REPLY_TIMEOUT)
    checks.append(Check("PASS" if reply is not None and reply.kind == "OK"
                        else "FAIL", "ATE0", "reply %s" % describe(reply, at_ms)))
    if reply is None or reply.kind != "OK":
        return False

    session.note("join Wi-Fi (up to %d s)" % JOIN_TIMEOUT)
    session.send(join)
    reply, at_ms = session.wait_reply(("OK", "ERROR"), JOIN_TIMEOUT)
    checks.append(Check("PASS" if reply is not None and reply.kind == "OK"
                        else "FAIL", "join Wi-Fi",
                        "reply %s" % describe(reply, at_ms)))
    if reply is None or reply.kind != "OK":
        return False

    ppp = False
    for gap_ms, letter, second in plan:
        name = step_name(gap_ms, letter)
        if ppp:
            checks.append(Check("FAIL", name, "not run: the device is in PPP"))
            continue
        status, detail, dialed = overlap(session, gap_ms, second, letter,
                                        probe=nettest)
        checks.append(Check(status, name, detail))
        if dialed:
            ppp = True
            print(PPP_NOTICE, flush=True)
            session.note(PPP_NOTICE)

    if ppp:
        checks.append(Check("FAIL", "dial", "not run: the device is in PPP"))
        return False

    session.send(DIAL)
    reply, at_ms = session.wait_reply(("CONNECT", "NO CARRIER", "ERROR"),
                                      DIAL_TIMEOUT)
    ok = reply is not None and reply.kind == "CONNECT"
    checks.append(Check("PASS" if ok else "FAIL", "dial",
                        "reply %s; %s" % (describe(reply, at_ms), PPP_NOTICE)))
    if ok:
        print(PPP_NOTICE, flush=True)
        session.note(PPP_NOTICE)
    return ok


def parse_gaps(text):
    """Turn ``"20,50"`` into ``[20, 50]``."""
    return [int(item) for item in text.split(",") if item.strip()]


def main(argv=None):
    parser = argparse.ArgumentParser(
        description="Timed test for the AT+NETTEST BUSY rules.")
    parser.add_argument("--target", default=TARGET,
                        help="raw TCP socket://HOST:PORT or tcp://HOST:PORT "
                             "(default %(default)s)")
    parser.add_argument("--ssid", default=DEFAULT_SSID,
                        help="Wi-Fi SSID to join (default %(default)s)")
    parser.add_argument("--psk", default=DEFAULT_PSK,
                        help="Wi-Fi PSK; empty for an open network "
                             "(default %(default)s)")
    parser.add_argument("--probe", default=DEFAULT_PROBE, metavar="HOST:PORT",
                        help="AT+NETTEST target (default %(default)s)")
    parser.add_argument("--runs-dir",
                        default=str(pathlib.Path(__file__).resolve().parents[2]
                                    / "zephyr" / "tmp" / "netprobe-busy-runs"),
                        help="where to write summary.txt and transcript.txt "
                             "(default %(default)s)")
    parser.add_argument("--gaps", default=",".join(str(gap) for gap in GAPS_MS),
                        help="millisecond gaps before the second command "
                             "(default %(default)s); the first gap gets tests "
                             "A, B and C, later gaps get A and B")
    args = parser.parse_args(argv)
    args.gaps = parse_gaps(args.gaps)
    if not args.gaps or any(gap <= 0 for gap in args.gaps):
        parser.error("--gaps needs one or more positive millisecond values")
    try:
        args.join = join_command(args.ssid, args.psk)
        args.nettest = nettest_command(args.probe)
    except ValueError as exc:
        parser.error("--probe: %s" % exc)

    run_dir = (pathlib.Path(args.runs_dir)
               / dt.datetime.now().strftime("%Y%m%dT%H%M%S"))
    run_dir.mkdir(parents=True, exist_ok=True)
    print("Run folder: %s" % run_dir, flush=True)

    port = open_port(args.target)
    if port is None:
        return 2

    checks = []
    session = None
    try:
        session = Session(port, run_dir / "transcript.txt")
        run(args, session, checks)
    except KeyboardInterrupt:
        print("\nInterrupted by you.", flush=True)
        checks.append(Check("FAIL", "run completed", "interrupted by you"))
    finally:
        if session is not None:
            session.close()
        try:
            port.close()
        except Exception:  # keep the exit path clean
            pass

    fill_missing(checks, plan_overlaps(args.gaps))
    ok = write_summary(run_dir / "summary.txt", checks)
    print("Summary: %s" % (run_dir / "summary.txt"), flush=True)
    print("RESULT: %s" % ("PASS" if ok else "FAIL"), flush=True)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
