#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Owner-run hardware acceptance helper using the host lwIP PPP peer (VS-HW).

The helper drives the ESP32-S3 PPP UART through a 3.3 V USB-TTL serial
adapter (8N1, no flow control) and relays the PPP session to the lwIP peer in
``tests/lwip-peer/``.  Inputs are the mode, the serial device (``--port``),
the network credentials and the mode-specific options; the only side effects
are the serial session and the run directory.  It needs no ``sudo``,
``pppd``, host interface or host route.  Each run writes ``summary.txt``, the
PSK-redacted AT transcript (``at-transcript.txt``) and the lwIP peer log
(``lwip-peer*.log``) under
``zephyr/tmp/hw-acceptance-runs/<run-id>-<mode>/``; the run ID is a
timestamp with a numeric suffix on collision.

Modes map to rows in ``docs/09-acceptance-procedure.md``:

- ``smoke``: T3/T4 join, query, dial, IPCP, ping, graceful close.
- ``wrong-psk``: T4b/T9 wrong-PSK join error, no carrier, AT alive.
- ``no-join``: T10 dial without a Wi-Fi join, then AT alive.
- ``nat``: T7 off-link ping and/or TCP flow through NAT.
- ``redial``: T7b graceful terminate, wait, redial, and second off-link flow.
- ``link-loss``: T11 LCP echo timeout after the owner removes power.
- ``kill-peer``: T12 kill the peer in hold mode and observe DATA remains.
"""

import argparse
import datetime as dt
import ipaddress
import pathlib
import re
import sys
import threading
import time

HERE = pathlib.Path(__file__).resolve().parent
REPO = HERE.parent
if str(REPO) not in sys.path:
    sys.path.insert(0, str(REPO))

from tests.host.sim import config as sim_config  # noqa: E402
from tests.host.sim import harness  # noqa: E402
from tests.host.sim import lwip_peer  # noqa: E402

MODES = ("smoke", "wrong-psk", "no-join", "nat", "redial", "link-loss",
         "kill-peer")
OFF_LINK_MODES = ("nat", "redial")
DEFAULT_PORT = "/dev/ttyUSB0"
DEFAULT_BAUD = 115200
DEFAULT_SSID = sim_config.DEFAULT_SSID
DEFAULT_PSK = sim_config.DEFAULT_PSK
DEFAULT_WRONG_PSK = "wrong-psk"
DEFAULT_DEVICE_IP = sim_config.DEFAULT_PPP_DEVICE_IP
DEFAULT_PEER_IP = sim_config.DEFAULT_PPP_PEER_IP
DEFAULT_PING = "8.8.8.8"
DEFAULT_TCP_SEND = "lwip-proof-tcp"
DEFAULT_TCP_EXPECT = "lwip-proof-reply"
DEFAULT_PEER_TIMEOUT = 30
JOIN_TIMEOUT = 60.0
AT_TIMEOUT = 5.0
DIAL_TIMEOUT = 10.0
NO_CARRIER_TIMEOUT = 15.0
COMMAND_MODE_TIMEOUT = 20.0
REDIAL_SETTLE_SECONDS = 5.0
LINK_LOSS_INTERVAL = 10
LINK_LOSS_FAILURES = 3
LINK_LOSS_WAIT = 45
LINK_LOSS_MAX_WAIT = 290
KILL_HOLD_SECONDS = 60
KILL_SETTLE_SECONDS = 2.0
PEER_GRACE_SECONDS = 10
OUTER_GRACE_SECONDS = 10.0
DEFAULT_RUNS_DIR = REPO / "zephyr" / "tmp" / "hw-acceptance-runs"


class RunError(RuntimeError):
    """A hardware acceptance step failed with a clear reason."""


CaptureTransport = harness.CaptureTransport


def _parse_ipv4(text, label):
    try:
        return ipaddress.IPv4Address(text)
    except (ValueError, TypeError) as exc:
        raise ValueError("%s must be an IPv4 address, got %r"
                         % (label, text)) from exc


def _usable_target(address):
    return not (address.is_loopback or address.is_unspecified or
                address.is_multicast)


def parse_host_port(text):
    """Parse an IPv4 ``HOST:PORT`` target for the lwIP peer."""
    host, sep, port_text = str(text).rpartition(":")
    if not sep or not host or not port_text.isdigit():
        raise ValueError("TCP target must be HOST:PORT with an IPv4 host, "
                         "got %r" % text)
    port = int(port_text)
    if not 1 <= port <= 65535:
        raise ValueError("TCP target port must be 1..65535, got %d" % port)
    return _parse_ipv4(host, "TCP target host"), port


def resolve_targets(mode, ping, tcp, device_ip):
    """Return normalized ``(ping, tcp)`` targets and enforce off-link T7/T7b.

    ``nat`` and ``redial`` need at least one target outside the PPP /24
    derived from ``device_ip`` so the DHCP-installed default router is used.
    """
    device = _parse_ipv4(device_ip, "device IP")
    network = ipaddress.IPv4Network("%s/24" % device, strict=False)
    if mode in OFF_LINK_MODES:
        ping_text = ping if ping is not None else DEFAULT_PING
    else:
        ping_text = ping if ping is not None else str(device)
    ping_addr = _parse_ipv4(ping_text, "ping target")
    if not _usable_target(ping_addr):
        raise ValueError("ping target must be a unicast IPv4 address, got %s"
                         % ping_addr)

    tcp_target = None
    tcp_addr = None
    if tcp is not None:
        tcp_addr, port = parse_host_port(tcp)
        if not _usable_target(tcp_addr):
            raise ValueError("TCP target must be a unicast IPv4 address, "
                             "got %s" % tcp_addr)
        tcp_target = "%s:%d" % (tcp_addr, port)

    if mode in OFF_LINK_MODES:
        off_link_ping = ping_addr not in network
        off_link_tcp = tcp_addr is not None and tcp_addr not in network
        if not (off_link_ping or off_link_tcp):
            raise ValueError(
                "mode %s needs an off-link target outside %s; use --ping %s "
                "or an off-link --tcp HOST:PORT"
                % (mode, network, DEFAULT_PING))
    return str(ping_addr), tcp_target


def _validate_at_text(label, value, allow_empty):
    if not isinstance(value, str):
        raise ValueError("%s must be text" % label)
    if not allow_empty and value == "":
        raise ValueError("%s must not be empty" % label)
    if any(char in value for char in ('"', "\\", "\r", "\n")):
        raise ValueError("%s must not contain quotes, backslashes or line "
                         "breaks" % label)


def validate_args(args):
    """Validate and normalize parsed arguments in place."""
    if args.mode not in MODES:
        raise ValueError("unknown mode %r" % args.mode)
    if not args.port:
        raise ValueError("--port must not be empty")
    if args.baud <= 0:
        raise ValueError("--baud must be positive")
    if not 1 <= args.peer_timeout <= 300:
        raise ValueError("--peer-timeout must be 1..300")
    if not 1 <= args.lcp_echo_interval <= 255:
        raise ValueError("--lcp-echo-interval must be 1..255")
    if not 1 <= args.lcp_echo_failure <= 255:
        raise ValueError("--lcp-echo-failure must be 1..255")
    if not 1 <= args.link_loss_wait <= LINK_LOSS_MAX_WAIT:
        raise ValueError("--link-loss-wait must be 1..%d"
                         % LINK_LOSS_MAX_WAIT)

    device = _parse_ipv4(args.device_ip, "device IP")
    peer = _parse_ipv4(args.peer_ip, "peer IP")
    if device == peer:
        raise ValueError("--device-ip and --peer-ip must differ")
    if not _usable_target(device) or not _usable_target(peer):
        raise ValueError("PPP addresses must be unicast IPv4 addresses")

    if args.mode != "no-join":
        _validate_at_text("SSID", args.ssid, allow_empty=False)
        if args.mode == "wrong-psk":
            _validate_at_text("wrong PSK", args.wrong_psk, allow_empty=False)
            if args.wrong_psk == args.psk:
                raise ValueError("--wrong-psk must differ from --psk")
        else:
            _validate_at_text("PSK", args.psk, allow_empty=True)

    if args.tcp is None and (args.tcp_send != DEFAULT_TCP_SEND or
                             args.tcp_expect != DEFAULT_TCP_EXPECT):
        raise ValueError("--tcp-send and --tcp-expect need --tcp")
    if args.tcp is not None:
        send_len = len(args.tcp_send.encode("utf-8"))
        expect_len = len(args.tcp_expect.encode("utf-8"))
        if send_len < 1 or send_len > 65535:
            raise ValueError("--tcp-send must be 1..65535 bytes")
        if expect_len < 1 or expect_len > 255:
            raise ValueError("--tcp-expect must be 1..255 bytes")

    args.ping, args.tcp = resolve_targets(
        args.mode, args.ping, args.tcp, args.device_ip)
    return args


def parse_cwjap_response(text):
    """Return ``(associated, ip_up, gateway)`` from an AT+CWJAP? reply."""
    if isinstance(text, bytes):
        text = text.decode("latin-1", "replace")
    match = re.search(
        r"(?m)^\+CWJAP:(\d+),(\d+),([0-9.]+)[ \t]*\r?$", text)
    if not match:
        return None
    return (match.group(1) == "1", match.group(2) == "1", match.group(3))


def build_peer_args(args, terminate=False, hold_s=None,
                    wait_link_loss_s=None):
    """Build lwIP peer CLI arguments for one hardware session."""
    if hold_s is not None and wait_link_loss_s is not None:
        raise ValueError("hold_s and wait_link_loss_s cannot be combined")
    if terminate and (hold_s is not None or wait_link_loss_s is not None):
        raise ValueError("terminate cannot be combined with hold or wait")
    peer_args = [
        "--local-ip", args.peer_ip,
        "--remote-ip", args.device_ip,
        "--ping", args.ping,
    ]
    if args.tcp is not None:
        peer_args += ["--tcp", args.tcp,
                      "--tcp-send", args.tcp_send,
                      "--tcp-expect", args.tcp_expect]
    if wait_link_loss_s is not None:
        peer_args += [
            "--lcp-echo-interval", str(args.lcp_echo_interval),
            "--lcp-echo-failure", str(args.lcp_echo_failure),
            "--wait-link-loss", str(wait_link_loss_s),
            "--timeout", str(wait_link_loss_s + PEER_GRACE_SECONDS),
        ]
    elif hold_s is not None:
        peer_args += ["--hold", str(hold_s),
                      "--timeout", str(hold_s + PEER_GRACE_SECONDS)]
    else:
        peer_args += ["--timeout", str(args.peer_timeout)]
    if terminate:
        peer_args.append("--terminate")
    return peer_args


def peer_timeout_s(peer_args):
    """Return the peer ``--timeout`` value from built arguments."""
    return float(peer_args[peer_args.index("--timeout") + 1])


def build_parser():
    parser = argparse.ArgumentParser(
        description="Owner-run hardware acceptance with the lwIP PPP peer "
                    "over a USB-TTL serial adapter.",
        epilog="No sudo, pppd, host interface or host route is used.  Logs "
               "go to zephyr/tmp/hw-acceptance-runs/.")
    parser.add_argument("mode", choices=MODES,
                        help="acceptance check to run")
    parser.add_argument("--port", default=DEFAULT_PORT, metavar="DEVICE",
                        help="USB-TTL serial device (default %(default)s)")
    parser.add_argument("--baud", type=int, default=DEFAULT_BAUD,
                        help="PPP UART baud rate (default %(default)s)")
    parser.add_argument("--ssid", default=DEFAULT_SSID,
                        help="Wi-Fi SSID (default %(default)s)")
    parser.add_argument("--psk", default=DEFAULT_PSK,
                        help="Wi-Fi PSK; empty for an open network "
                             "(default %(default)s)")
    parser.add_argument("--wrong-psk", default=DEFAULT_WRONG_PSK,
                        help="bad PSK used by the wrong-psk mode "
                             "(default %(default)s)")
    parser.add_argument("--ping", default=None, metavar="HOST",
                        help="ICMP target; nat/redial default to %s so the "
                             "DHCP default router is exercised; other modes "
                             "default to the PPP device IP" % DEFAULT_PING)
    parser.add_argument("--tcp", default=None, metavar="HOST:PORT",
                        help="optional TCP flow to an IPv4 target; for "
                             "nat/redial an off-link TCP target can replace "
                             "the off-link ping")
    parser.add_argument("--tcp-send", default=DEFAULT_TCP_SEND,
                        help="TCP payload (default %(default)s)")
    parser.add_argument("--tcp-expect", default=DEFAULT_TCP_EXPECT,
                        help="expected TCP reply (default %(default)s)")
    parser.add_argument("--device-ip", default=DEFAULT_DEVICE_IP,
                        help="PPP device address (default %(default)s)")
    parser.add_argument("--peer-ip", default=DEFAULT_PEER_IP,
                        help="PPP peer address (default %(default)s)")
    parser.add_argument("--peer-timeout", type=int,
                        default=DEFAULT_PEER_TIMEOUT,
                        help="normal lwIP peer session timeout in seconds "
                             "(default %(default)s)")
    parser.add_argument("--link-loss-wait", type=int,
                        default=LINK_LOSS_WAIT,
                        help="T11 bound for link loss in seconds "
                             "(default %(default)s, max "
                             + str(LINK_LOSS_MAX_WAIT) + ")")
    parser.add_argument("--lcp-echo-interval", type=int,
                        default=LINK_LOSS_INTERVAL,
                        help="T11 LCP echo interval in seconds "
                             "(default %(default)s)")
    parser.add_argument("--lcp-echo-failure", type=int,
                        default=LINK_LOSS_FAILURES,
                        help="T11 unanswered echoes before failure "
                             "(default %(default)s)")
    parser.add_argument("--runs-dir", default=str(DEFAULT_RUNS_DIR),
                        help="parent directory for run folders "
                             "(default %(default)s)")
    return parser


def make_run_dir(args):
    base = pathlib.Path(args.runs_dir)
    stamp = dt.datetime.now().strftime("%Y%m%dT%H%M%S")
    stem = "%s-%s" % (stamp, args.mode)
    run_dir = base / stem
    suffix = 2
    while run_dir.exists():
        run_dir = base / ("%s-%d" % (stem, suffix))
        suffix += 1
    run_dir.mkdir(parents=True)
    return run_dir


class Runner:
    """Run one acceptance mode over a ready AT modem."""

    def __init__(self, args, modem, run_dir, peer_runner=None, sleep=None):
        self.args = args
        self.modem = modem
        self.run_dir = pathlib.Path(run_dir)
        self._peer_runner = peer_runner or lwip_peer.run_lwip_peer
        self._sleep = sleep or time.sleep

    def log(self, message):
        print(message, flush=True)

    def _fail(self, message):
        error = getattr(self.modem, "last_error", None)
        if error is not None:
            raise RunError("serial error: %s" % error)
        raise RunError(message)

    def run(self):
        return getattr(self, "_run_" + self.args.mode.replace("-", "_"))()

    def _join_command(self):
        return 'AT+CWJAP="%s","%s"' % (self.args.ssid, self.args.psk)

    def _require_peer_success(self, result, label, log_name, required=()):
        if result.returncode != 0:
            raise RunError("%s failed with exit code %d; see %s"
                           % (label, result.returncode,
                              self.run_dir / log_name))
        if "PASS:" not in result.log:
            raise RunError("%s did not log PASS; see %s"
                           % (label, self.run_dir / log_name))
        for text in required:
            if text not in result.log:
                raise RunError("%s log lacks %r; see %s"
                               % (label, text, self.run_dir / log_name))

    def _invoke_peer(self, pending, peer_args, log_name, line_handler=None,
                     allow_relay_errors=False):
        holder = {}

        def hook(proc):
            holder["proc"] = proc

        def on_line(line):
            print(line, end="", flush=True)
            if line_handler is not None:
                line_handler(line, holder.get("proc"))

        timeout = peer_timeout_s(peer_args) + OUTER_GRACE_SECONDS
        result = self._peer_runner(
            self.modem.transport, pending, peer_args, timeout=timeout,
            log_path=self.run_dir / log_name, process_hook=hook,
            line_callback=on_line)
        if result.relay_errors and not allow_relay_errors:
            raise RunError("lwIP peer relay errors: %s"
                           % "; ".join(result.relay_errors))
        return result

    def _join(self):
        token = self.modem.join(self._join_command(), JOIN_TIMEOUT)
        if token != "OK":
            self._fail("Wi-Fi join failed (reply %r, expected OK); see %s"
                       % (token, self.run_dir / "at-transcript.txt"))

    def _query_wifi(self):
        marker = len(self.modem.history)
        self.modem.send("AT+CWJAP?")
        token = self.modem.expect(["OK", "ERROR"], AT_TIMEOUT)
        fresh = bytes(self.modem.history[marker:]).decode("latin-1", "replace")
        parsed = parse_cwjap_response(fresh)
        if token != "OK" or parsed is None:
            self._fail("AT+CWJAP? failed (reply %r, expected "
                       "+CWJAP:<assoc>,<ip>,<gw> then OK)" % token)
        associated, ip_up, gateway = parsed
        if not (associated and ip_up):
            raise RunError("AT+CWJAP? reports not joined: +CWJAP:%d,%d,%s"
                           % (associated, ip_up, gateway))
        self.log("AT+CWJAP? reports associated=1 ip=1 gateway=%s" % gateway)

    def _join_and_query(self):
        self._join()
        self._query_wifi()

    def _dial(self):
        token, pending = self.modem.dial_ppp(DIAL_TIMEOUT)
        if token != "CONNECT":
            self._fail("ATD*99# answered %r (expected CONNECT)" % token)
        return pending

    def _flow_required(self):
        required = ["IPCP up", "ICMP echo reply", "PASS:"]
        if self.args.tcp is not None:
            required.append("TCP reply matched")
        return required

    def _wait_no_carrier(self, capture, timeout):
        if b"NO CARRIER" in capture.seen:
            self.modem.note("\n[NO CARRIER observed during relay]\n")
            self.log("NO CARRIER observed during relay")
            return
        token = self.modem.expect(["NO CARRIER"], timeout)
        if token != "NO CARRIER":
            self._fail("device did not send NO CARRIER after PPP close "
                       "(reply %r)" % token)

    def _run_session(self, log_name, terminate):
        pending = self._dial()
        capture = CaptureTransport(self.modem.transport)
        self.modem.transport = capture
        try:
            peer_args = build_peer_args(self.args, terminate=terminate)
            result = self._invoke_peer(pending, peer_args, log_name)
            required = list(self._flow_required())
            if terminate:
                required += ["PPP link closed", "terminate=closed"]
            self._require_peer_success(result, "lwIP peer", log_name, required)
            if terminate:
                self._wait_no_carrier(capture, NO_CARRIER_TIMEOUT)
        finally:
            self.modem.transport = capture.inner
        return result

    def _targets_text(self):
        targets = "ping %s" % self.args.ping
        if self.args.tcp is not None:
            targets += ", tcp %s" % self.args.tcp
        return targets

    def _run_smoke(self):
        self._join_and_query()
        self._run_session("lwip-peer.log", terminate=True)
        return ("T3/T4 passed: AT join/query/dial, IPCP up, ICMP reply to %s, "
                "graceful close" % self.args.ping)

    def _run_wrong_psk(self):
        command = 'AT+CWJAP="%s","%s"' % (self.args.ssid,
                                           self.args.wrong_psk)
        token = self.modem.join(command, JOIN_TIMEOUT)
        if token != "ERROR":
            self._fail("wrong-PSK AT+CWJAP answered %r (expected ERROR)"
                       % token)
        token, _ = self.modem.dial_ppp(DIAL_TIMEOUT)
        if token != "NO CARRIER":
            self._fail("ATD*99# after wrong PSK answered %r "
                       "(expected NO CARRIER)" % token)
        self.modem.send("AT")
        token = self.modem.expect(["OK", "ERROR"], AT_TIMEOUT)
        if token != "OK":
            self._fail("device did not answer AT after wrong-PSK check "
                       "(reply %r)" % token)
        return ("T4b/T9 passed: wrong PSK rejected, dial answered NO CARRIER, "
                "AT stayed alive")

    def _run_no_join(self):
        token, _ = self.modem.dial_ppp(DIAL_TIMEOUT)
        if token != "NO CARRIER":
            self._fail("ATD*99# without a join answered %r "
                       "(expected NO CARRIER)" % token)
        self.modem.send("AT")
        token = self.modem.expect(["OK", "ERROR"], AT_TIMEOUT)
        if token != "OK":
            self._fail("device did not answer AT after no-join dial "
                       "(reply %r)" % token)
        return ("T10 passed: dial without join answered NO CARRIER and AT "
                "stayed alive")

    def _run_nat(self):
        self._join_and_query()
        self._run_session("lwip-peer.log", terminate=True)
        return ("T7 passed: off-link flow (%s) through NAT; check the console "
                "for the NAT enabled log" % self._targets_text())

    def _run_redial(self):
        self._join_and_query()
        self._run_session("lwip-peer-session1.log", terminate=True)
        self.log("Waiting %.1f s for the LCP stop timer before redial"
                 % REDIAL_SETTLE_SECONDS)
        self._sleep(REDIAL_SETTLE_SECONDS)
        if not self.modem.wait_command_mode(COMMAND_MODE_TIMEOUT):
            raise RunError("device did not return to AT command mode after "
                           "session 1")
        self._join_and_query()
        self._run_session("lwip-peer-session2.log", terminate=True)
        return ("T7b passed: second join/dial/off-link flow (%s) without "
                "reboot" % self._targets_text())

    def _run_link_loss(self):
        self._join_and_query()
        pending = self._dial()
        prompted = {"shown": False}

        def on_line(line, proc):
            if "waiting up to" in line and not prompted["shown"]:
                prompted["shown"] = True
                print("\n>>> Remove power from the ESP32 now (keep the "
                      "USB-TTL adapter connected).", flush=True)

        peer_args = build_peer_args(
            self.args, wait_link_loss_s=self.args.link_loss_wait)
        result = self._invoke_peer(
            pending, peer_args, "lwip-peer.log", line_handler=on_line)
        self._require_peer_success(
            result, "T11 link-loss peer", "lwip-peer.log",
            ["IPCP up", "ICMP echo reply", "PASS: link lost err="])
        return ("T11 passed: PPP link dropped within %d s of the peer "
                "starting its hold wait; power-cycle the device to continue"
                % self.args.link_loss_wait)

    def _run_kill_peer(self):
        self._join_and_query()
        pending = self._dial()
        killed = threading.Event()

        def on_line(line, proc):
            if "holding link open" in line and not killed.is_set():
                killed.set()
                if proc is not None:
                    proc.kill()
                    print("\n>>> Killed the lwIP peer process (T12).",
                          flush=True)

        peer_args = build_peer_args(self.args, hold_s=KILL_HOLD_SECONDS)
        result = self._invoke_peer(
            pending, peer_args, "lwip-peer.log", line_handler=on_line,
            allow_relay_errors=True)
        if not killed.is_set():
            raise RunError("lwIP peer did not reach hold mode (exit %d); "
                           "see %s" % (result.returncode,
                                       self.run_dir / "lwip-peer.log"))
        self._sleep(KILL_SETTLE_SECONDS)
        self.modem.send("AT")
        token = self.modem.expect(["OK", "ERROR"], AT_TIMEOUT)
        if token is not None:
            raise RunError("device answered %r after the peer was killed; "
                           "expected to stay in DATA" % token)
        if getattr(self.modem, "last_error", None) is not None:
            raise RunError("serial error during T12 AT check: %s"
                           % self.modem.last_error)
        return ("T12 observed: peer killed in hold mode; device stayed in "
                "DATA with no AT reply. Known limitation: power-cycle the "
                "device manually to restore command mode.")


def main(argv=None):
    parser = build_parser()
    args = parser.parse_args(argv)
    try:
        validate_args(args)
    except ValueError as exc:
        parser.error(str(exc))

    run_dir = make_run_dir(args)
    summary_path = run_dir / "summary.txt"
    print("Run folder: %s" % run_dir, flush=True)
    print("Mode: %s; port: %s @ %d" % (args.mode, args.port, args.baud),
          flush=True)

    transport = None
    modem = None
    status = "FAIL"
    detail = ""
    exit_code = 1
    try:
        transport = harness.SerialTransport(args.port, args.baud)
        secrets = tuple(secret for secret in (args.psk, args.wrong_psk)
                        if secret)
        modem = harness.AtModem(
            transport, run_dir / "at-transcript.txt", redact=secrets)
        if not modem.wait_command_mode(COMMAND_MODE_TIMEOUT):
            if modem.last_error is not None:
                raise RunError("serial error while waiting for AT command "
                               "mode on %s: %s"
                               % (args.port, modem.last_error))
            raise RunError("modem did not answer ATE0 on %s; check wiring, "
                           "port, and that the device is in AT command mode"
                           % args.port)
        detail = Runner(args, modem, run_dir).run()
        status = "PASS"
        exit_code = 0
    except RunError as exc:
        detail = str(exc)
    except TimeoutError as exc:
        detail = "lwIP peer timed out: %s" % exc
    except KeyboardInterrupt:
        detail = "interrupted"
        exit_code = 130
    except (OSError, ValueError) as exc:
        detail = "error: %s" % exc
    finally:
        if modem is not None:
            modem.close()
        elif transport is not None:
            transport.close()

    summary_path.write_text(
        "result: %s\nmode: %s\nport: %s @ %d\n%s\n"
        % (status, args.mode, args.port, args.baud, detail),
        encoding="utf-8")
    if status == "PASS":
        print("PASS: %s" % detail, flush=True)
        print("Run logs: %s" % run_dir, flush=True)
    else:
        print("FAIL: %s" % detail, file=sys.stderr, flush=True)
        print("Run logs and redacted AT transcript: %s" % run_dir,
              file=sys.stderr, flush=True)
    return exit_code


if __name__ == "__main__":
    sys.exit(main())
