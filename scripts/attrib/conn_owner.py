#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Read-only logger for host sockets connected to 1.1.1.1:443.

Every poll runs ``ss -tnp`` (never with sudo) and writes one heartbeat line
plus one line per connection whose peer is 1.1.1.1 port 443.  The heartbeat
carries the timestamp, the poll number, the number of ``ss`` lines examined
and the number of matches, so a log with no matches still shows that the
logger ran.  The default log is ``zephyr/tmp/attrib/<timestamp>.log`` under
the repository, so nothing is written outside the workspace.

Options: ``--log-dir`` selects the log directory, ``--interval`` sets the poll
interval in seconds and ``--once`` runs one poll and exits.  Run it in a
second terminal while the hardware acceptance runner or another owner-run
check is active:

  python3 scripts/attrib/conn_owner.py

Stop it with Ctrl-C.  It reads ``ss`` output only: it never sends traffic,
never changes a connection and writes only the log file.
"""

import argparse
import datetime as dt
import pathlib
import re
import subprocess
import sys
import time

REPO = pathlib.Path(__file__).resolve().parents[2]
DEFAULT_LOG_DIR = REPO / "zephyr" / "tmp" / "attrib"
PEER_ADDR = "1.1.1.1"
PEER_PORT = 443
POLL_SECONDS = 1.0

# State Recv-Q Send-Q Local Peer [Process]
SS_ROW = re.compile(r"^\s*(\S+)\s+\d+\s+\d+\s+(\S+)\s+(\S+)(?:\s+(.*))?$")
USERS = re.compile(r'users:\(\("([^"]*)",pid=(\d+)')
IPV4_ENDPOINT = re.compile(r"^(\d{1,3}(?:\.\d{1,3}){3}):(\d+)$")


def split_endpoint(token):
    """Return (address, port) for ss's ``addr:port`` token, or (None, None)."""
    match = IPV4_ENDPOINT.match(token)
    if match is None:
        return None, None
    return match.group(1), int(match.group(2))


def parse_ss(output, peer_addr=PEER_ADDR, peer_port=PEER_PORT):
    """Keep only connections whose peer is the watched address and port."""
    found = []

    for line in output.splitlines():
        row = SS_ROW.match(line)
        if row is None:
            continue

        state, local, peer, rest = (
            row.group(1),
            row.group(2),
            row.group(3),
            row.group(4) or "",
        )
        host, port = split_endpoint(peer)
        if host != peer_addr or port != peer_port:
            continue

        owner = USERS.search(rest)
        found.append({
            "state": state,
            "local": local,
            "name": owner.group(1) if owner else None,
            "pid": owner.group(2) if owner else None,
        })

    return found


def format_line(conn, now):
    """One log line: timestamp, local endpoint, state, process owner and pid."""
    stamp = now.isoformat(timespec="milliseconds")
    if conn["name"] is None:
        owner = "unknown owner"
    else:
        owner = "owner=%s pid=%s" % (conn["name"], conn["pid"])
    return "%s local=%s state=%s %s" % (
        stamp, conn["local"], conn["state"], owner)


def format_heartbeat(number, examined, matches, now):
    """One heartbeat: timestamp, poll number, ss lines examined and matches."""
    stamp = now.isoformat(timespec="milliseconds")
    return "%s poll=%d ss_lines=%d matches=%d" % (
        stamp, number, examined, matches)


def run_ss():
    """Read the host's TCP sockets. No sudo, no writes."""
    result = subprocess.run(
        ["ss", "-tnp"], capture_output=True, text=True, check=False)
    return result.stdout


def poll_once(run=None, now=None, number=1):
    """Return (heartbeat line, connection lines) for one poll."""
    stamp = now if now is not None else dt.datetime.now().astimezone()
    source = run_ss if run is None else run
    output = source()
    found = parse_ss(output)
    heartbeat = format_heartbeat(number, len(output.splitlines()),
                                 len(found), stamp)
    return heartbeat, [format_line(conn, stamp) for conn in found]


def main(argv=None):
    parser = argparse.ArgumentParser(
        description="Log host connections to 1.1.1.1:443 (read-only).")
    parser.add_argument("--log-dir", default=str(DEFAULT_LOG_DIR),
                        help="where to write <timestamp>.log "
                             "(default %(default)s)")
    parser.add_argument("--interval", type=float, default=POLL_SECONDS,
                        help="seconds between polls (default %(default)s)")
    parser.add_argument("--once", action="store_true",
                        help="poll once and exit, for a smoke check")
    args = parser.parse_args(argv)

    log_dir = pathlib.Path(args.log_dir)
    log_dir.mkdir(parents=True, exist_ok=True)
    log_path = log_dir / (dt.datetime.now().strftime("%Y%m%dT%H%M%S") + ".log")

    print("Logging to %s (Ctrl-C to stop)" % log_path, flush=True)
    with log_path.open("a", encoding="utf-8") as log:
        poll = 0
        try:
            while True:
                poll += 1
                heartbeat, lines = poll_once(number=poll)
                log.write(heartbeat + "\n")
                for line in lines:
                    log.write(line + "\n")
                log.flush()
                print(heartbeat, flush=True)
                for line in lines:
                    print(line, flush=True)
                if args.once:
                    break
                time.sleep(args.interval)
        except KeyboardInterrupt:
            print("\nStopped. Log: %s" % log_path, file=sys.stderr, flush=True)

    return 0


if __name__ == "__main__":
    sys.exit(main())
