#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Run the host-side lwIP PPP peer against an esp32sim UART byte stream
(VS-HS-01).

The C helper reads PPP bytes on stdin and writes PPP bytes on stdout.  Its
stderr carries logs and the final result.  This module relays the modem TCP
transport to the helper and captures the helper log.
"""

import dataclasses
import os
import pathlib
import subprocess
import threading

from .config import REPO

DEFAULT_PEER_BIN = REPO / "build" / "lwip-peer" / "lwip-ppp-peer"


@dataclasses.dataclass
class LwipPeerResult:
    returncode: int
    log: str
    relay_errors: list


def peer_binary():
    """Return the helper binary path from the environment or the build tree."""
    override = os.environ.get("ESP_PPP_LWIP_PEER", "").strip()
    if override:
        return pathlib.Path(override)
    return DEFAULT_PEER_BIN


def run_lwip_peer(transport, pending, args, timeout=25.0, log_path=None,
                  binary=None, process_hook=None, line_callback=None):
    """Relay ``transport`` to the helper and wait for it to finish.

    ``process_hook`` receives the started ``Popen`` object.  ``line_callback``
    receives each stderr line as it arrives (for prompts and live progress).
    """
    binary = pathlib.Path(binary) if binary is not None else peer_binary()
    if not binary.is_file():
        raise FileNotFoundError(
            "lwIP peer helper not found at %s; run make lwip-peer" % binary)

    proc = subprocess.Popen(
        [str(binary)] + list(args),
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    if process_hook is not None:
        process_hook(proc)
    stop = threading.Event()
    relay_errors = []
    log_parts = []
    log_file = None
    if log_path is not None:
        path = pathlib.Path(log_path)
        path.parent.mkdir(parents=True, exist_ok=True)
        log_file = open(path, "w", encoding="utf-8")

    def relay_error(message):
        if not stop.is_set() and proc.poll() is None:
            relay_errors.append(message)

    def modem_to_peer():
        try:
            if pending:
                proc.stdin.write(pending)
                proc.stdin.flush()
            while not stop.is_set():
                try:
                    data = transport.read(0.05)
                except (OSError, ValueError) as exc:
                    relay_error("modem->peer read: %s" % exc)
                    return
                if data:
                    proc.stdin.write(data)
                    proc.stdin.flush()
        except (BrokenPipeError, OSError, ValueError) as exc:
            relay_error("modem->peer write: %s" % exc)
        finally:
            try:
                proc.stdin.close()
            except (OSError, ValueError):
                pass

    def peer_to_modem():
        try:
            fd = proc.stdout.fileno()
            while True:
                data = os.read(fd, 4096)
                if not data:
                    return
                transport.write(data)
        except (OSError, ValueError) as exc:
            relay_error("peer->modem: %s" % exc)

    def collect_stderr():
        try:
            for line in iter(proc.stderr.readline, b""):
                text = line.decode("latin-1", "replace")
                log_parts.append(text)
                if log_file is not None:
                    log_file.write(text)
                    log_file.flush()
                if line_callback is not None:
                    line_callback(text)
        except (OSError, ValueError) as exc:
            relay_error("peer stderr: %s" % exc)

    threads = [
        threading.Thread(target=modem_to_peer, name="lwip-in", daemon=True),
        threading.Thread(target=peer_to_modem, name="lwip-out", daemon=True),
        threading.Thread(target=collect_stderr, name="lwip-log", daemon=True),
    ]
    for thread in threads:
        thread.start()

    timed_out = False
    try:
        returncode = proc.wait(timeout=timeout)
    except subprocess.TimeoutExpired:
        timed_out = True
        proc.kill()
        returncode = proc.wait(timeout=5.0)
    finally:
        stop.set()
        # Let the relay/log threads finish draining the pipes before closing
        # the streams, so final PPP bytes and log lines are never truncated.
        for thread in threads:
            thread.join(timeout=2.0)
        for stream in (proc.stdin, proc.stdout, proc.stderr):
            try:
                stream.close()
            except (OSError, ValueError):
                pass
        if log_file is not None:
            log_file.close()

    log = "".join(log_parts)
    if timed_out:
        raise TimeoutError(
            "lwIP peer timed out after %.1f s\n%s" % (timeout, log[-2000:]))
    return LwipPeerResult(returncode, log, relay_errors)
