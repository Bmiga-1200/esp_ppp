#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Start esp32sim with separate UART0 console and UART1 modem TCP streams
(VS-HS-01).

The harness uses only the Python standard library.  It starts the simulator
with dynamic loopback TCP ports, reads the ports from the simulator's stderr,
keeps the two UART streams separate, and stops the child process cleanly.
"""

import os
import pathlib
import re
import select
import signal
import socket
import subprocess
import sys
import tempfile
import termios
import threading
import time

from .config import SimConfig
from scripts.ppp.wire import RawTcpTransport

UART_LINE_RE = re.compile(
    r"^\[emu\] UART([01]) on tcp ([^\s]+): connect with socket://")
REPORT_TIME_RE = re.compile(r"\bt=([0-9]+(?:\.[0-9]+)?)s\b")


class SimError(RuntimeError):
    """A simulator setup or process failure."""


class SerialTransport:
    """Raw serial byte transport for a USB-TTL adapter on the PPP UART.

    The port uses 8N1, no flow control and nonblocking I/O.  The original
    termios settings are restored on close.  The transport has the same
    read/write/read_available/close interface as RawTcpTransport.
    """

    def __init__(self, device, baud=115200):
        self.device = str(device)
        self._baud = int(baud)
        speed = getattr(termios, "B%d" % self._baud, None)
        if speed is None:
            raise ValueError("unsupported serial baud rate: %d" % self._baud)
        fd = os.open(self.device,
                     os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        try:
            old_attrs = termios.tcgetattr(fd)
            attrs = list(old_attrs)
            attrs[0] &= ~(termios.IGNBRK | termios.BRKINT |
                          termios.PARMRK | termios.ISTRIP |
                          termios.INLCR | termios.IGNCR |
                          termios.ICRNL | termios.IXON |
                          termios.IXOFF | termios.IXANY)
            attrs[1] &= ~termios.OPOST
            attrs[2] &= ~(termios.CSIZE | termios.PARENB |
                          termios.CSTOPB)
            attrs[2] |= termios.CS8 | termios.CREAD | termios.CLOCAL
            if hasattr(termios, "CRTSCTS"):
                attrs[2] &= ~termios.CRTSCTS
            attrs[3] &= ~(termios.ECHO | termios.ECHONL |
                          termios.ICANON | termios.ISIG |
                          termios.IEXTEN)
            attrs[4] = speed
            attrs[5] = speed
            termios.tcsetattr(fd, termios.TCSANOW, attrs)
        except Exception:
            os.close(fd)
            raise
        self._fd = fd
        self._old_attrs = old_attrs

    @property
    def baud(self):
        return self._baud

    def _check_open(self):
        if self._fd is None:
            raise OSError("serial transport is closed")

    def read(self, timeout=0.1):
        self._check_open()
        try:
            readable, _, _ = select.select([self._fd], [], [], timeout)
        except (OSError, ValueError) as exc:
            raise OSError("serial select failed: %s" % exc) from exc
        if not readable:
            return b""
        try:
            return os.read(self._fd, 4096)
        except BlockingIOError:
            return b""
        except OSError as exc:
            raise OSError("serial read failed: %s" % exc) from exc

    def read_available(self):
        """Return every byte already waiting, without waiting for more."""
        self._check_open()
        data = bytearray()
        while True:
            try:
                readable, _, _ = select.select([self._fd], [], [], 0)
            except (OSError, ValueError) as exc:
                raise OSError("serial select failed: %s" % exc) from exc
            if not readable:
                return bytes(data)
            try:
                chunk = os.read(self._fd, 65536)
            except BlockingIOError:
                return bytes(data)
            except OSError as exc:
                raise OSError("serial read failed: %s" % exc) from exc
            if not chunk:
                return bytes(data)
            data += chunk

    def write(self, data):
        self._check_open()
        view = memoryview(data)
        deadline = time.monotonic() + 5.0
        while view:
            left = deadline - time.monotonic()
            if left <= 0:
                raise OSError("serial write timed out")
            try:
                _, writable, _ = select.select([], [self._fd], [], left)
            except (OSError, ValueError) as exc:
                raise OSError("serial select failed: %s" % exc) from exc
            if not writable:
                raise OSError("serial write timed out")
            try:
                written = os.write(self._fd, view)
            except BlockingIOError:
                continue
            except OSError as exc:
                raise OSError("serial write failed: %s" % exc) from exc
            if written <= 0:
                raise OSError("serial write returned zero")
            view = view[written:]

    def close(self):
        fd, self._fd = self._fd, None
        if fd is None:
            return
        try:
            termios.tcsetattr(fd, termios.TCSANOW, self._old_attrs)
        except OSError:
            pass
        try:
            os.close(fd)
        except OSError:
            pass


def parse_uart_line(line):
    """Return ``(uart_number, host, port)`` for an endpoint line, or None."""
    match = UART_LINE_RE.match(line.strip())
    if not match:
        return None
    address = match.group(2)
    host, sep, port_text = address.rpartition(":")
    if not sep or not host or not port_text.isdigit():
        return None
    return int(match.group(1)), host, int(port_text)


def _line_reader(stream, chunks, log_path, lock, notify, endpoint_cb=None):
    try:
        with open(log_path, "wb") as log:
            while True:
                line = stream.readline()
                if not line:
                    break
                with lock:
                    chunks.extend(line)
                if endpoint_cb is not None:
                    endpoint_cb(line)
                with lock:
                    notify.notify_all()
                log.write(line)
                log.flush()
    finally:
        try:
            stream.close()
        except Exception:
            pass
        with lock:
            notify.notify_all()


class ConsoleReader:
    """Read UART0 continuously into memory and an optional log file."""

    def __init__(self, transport, log_path=None, echo=False):
        self.transport = transport
        self.log_path = pathlib.Path(log_path) if log_path else None
        self.echo = echo
        self._data = bytearray()
        self._lock = threading.Lock()
        self._cond = threading.Condition(self._lock)
        self._stop = threading.Event()
        self._thread = None
        self.error = None
        if self.log_path is not None:
            self.log_path.parent.mkdir(parents=True, exist_ok=True)
            self._file = open(self.log_path, "wb")
        else:
            self._file = None

    def start(self):
        self._thread = threading.Thread(target=self._run, daemon=True)
        self._thread.start()
        return self

    def _store(self, data):
        if not data:
            return
        with self._cond:
            self._data.extend(data)
            if self._file is not None:
                self._file.write(data)
                self._file.flush()
            self._cond.notify_all()

    def _run(self):
        try:
            while not self._stop.is_set():
                try:
                    data = self.transport.read(0.05)
                except (OSError, AttributeError, ValueError) as exc:
                    self.error = exc
                    break
                if not data:
                    continue
                self._store(data)
                if self.echo:
                    sys.stdout.write(data.decode("latin-1", "replace"))
                    sys.stdout.flush()
        finally:
            with self._cond:
                self._cond.notify_all()

    def wait_for(self, text, timeout=10.0, start=0):
        """Wait until ``text`` appears at or after byte offset ``start``."""
        needle = text.encode("latin-1") if isinstance(text, str) else text
        deadline = time.monotonic() + timeout
        with self._cond:
            while True:
                pos = bytes(self._data).find(needle, start)
                if pos >= 0:
                    return pos
                if self._thread is None or not self._thread.is_alive():
                    return -1
                left = deadline - time.monotonic()
                if left <= 0:
                    return -1
                self._cond.wait(min(left, 0.2))

    def text(self):
        with self._lock:
            return bytes(self._data).decode("latin-1", "replace")

    def data(self):
        with self._lock:
            return bytes(self._data)

    def close(self):
        self._stop.set()
        if self._thread is not None:
            self._thread.join(timeout=1.0)
        # Read bytes already queued on the socket before closing it, so a
        # shutdown right after the last reply still keeps the tail of the log.
        drain = getattr(self.transport, "read_available", None)
        if callable(drain):
            try:
                self._store(drain())
            except Exception:
                pass
        try:
            self.transport.close()
        except Exception:
            pass
        if self._thread is not None:
            self._thread.join(timeout=2.0)
        with self._lock:
            if self._file is not None:
                try:
                    self._file.close()
                except Exception:
                    pass
                self._file = None


class AtModem:
    """AT command helper over one UART byte transport."""

    def __init__(self, transport, transcript_path=None, redact=None):
        self.transport = transport
        self._buf = bytearray()
        self.history = bytearray()
        self.last_error = None
        if isinstance(redact, str):
            redact = (redact,)
        self._redact = tuple(sorted(
            (secret for secret in (redact or ()) if secret),
            key=len, reverse=True))
        self._transcript = None
        if transcript_path is not None:
            path = pathlib.Path(transcript_path)
            path.parent.mkdir(parents=True, exist_ok=True)
            self._transcript = open(path, "w", encoding="latin-1")

    def _redact_text(self, text):
        for secret in self._redact:
            text = text.replace(secret, "***")
        return text

    def note(self, text):
        if self._transcript is not None:
            self._transcript.write(self._redact_text(text))
            self._transcript.flush()

    def send(self, text):
        wire = (text + "\r").encode("latin-1")
        self.note("\n>> %s\n" % text)
        self.transport.write(wire)

    def _append(self, data):
        if not data:
            return
        self._buf.extend(data)
        self.history.extend(data)
        self.note(data.decode("latin-1", "replace"))

    def expect(self, tokens, timeout):
        """Wait for the first complete token; return the token or None.

        Bytes after the token stay in the buffer, so callers can hand pending
        PPP bytes to the peer after a CONNECT reply.  A transport read error
        returns None and is kept in ``last_error`` so callers can tell it
        apart from a timeout.
        """
        self.last_error = None
        encoded = []
        for token in tokens:
            raw = token.encode("latin-1") if isinstance(token, str) else token
            encoded.append((token, raw))
        deadline = time.monotonic() + timeout
        while True:
            hit = None
            for token, raw in encoded:
                pos = self._buf.find(raw)
                if pos >= 0 and (hit is None or pos < hit[0]):
                    hit = (pos, token, raw)
            if hit is not None:
                pos, token, raw = hit
                del self._buf[:pos + len(raw)]
                return token
            left = deadline - time.monotonic()
            if left <= 0:
                return None
            try:
                data = self.transport.read(min(left, 0.1))
            except OSError as exc:
                self.last_error = exc
                return None
            if data:
                self._append(data)

    def read_line(self, timeout):
        self.last_error = None
        deadline = time.monotonic() + timeout
        while True:
            pos = self._buf.find(b"\n")
            if pos >= 0:
                line = bytes(self._buf[:pos])
                del self._buf[:pos + 1]
                return line.decode("latin-1").strip("\r")
            left = deadline - time.monotonic()
            if left <= 0:
                return None
            try:
                data = self.transport.read(min(left, 0.1))
            except OSError as exc:
                self.last_error = exc
                return None
            if data:
                self._append(data)

    def take_pending(self):
        data = bytes(self._buf)
        self._buf.clear()
        return data

    def wait_command_mode(self, timeout=15.0):
        """Retry ATE0 until the modem answers OK, or return False."""
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            self.send("ATE0")
            if self.expect(["OK"], 0.5) == "OK":
                return True
            if self.last_error is not None:
                return False
            time.sleep(0.1)
        return False

    def join(self, command, timeout=40.0):
        """Send one AT+CWJAP command; return OK, ERROR or None."""
        self.send(command)
        return self.expect(["OK", "ERROR"], timeout)

    def dial_ppp(self, timeout=5.0):
        """Send ATD*99#; return (token, bytes after CONNECT)."""
        self.send("ATD*99#")
        token = self.expect(["CONNECT", "NO CARRIER", "ERROR"], timeout)
        pending = self.take_pending() if token == "CONNECT" else b""
        return token, pending

    def close(self):
        if self._transcript is not None:
            try:
                self._transcript.close()
            except Exception:
                pass
            self._transcript = None
        if self.transport is not None:
            try:
                self.transport.close()
            except Exception:
                pass


def open_ready_modem(sim, transcript_path=None, timeout=15.0):
    """Open UART1 and wait for the AT command port to answer ATE0."""
    modem = AtModem(sim.open_modem(), transcript_path)
    if not modem.wait_command_mode(timeout):
        history = bytes(modem.history[-400:])
        modem.close()
        raise SimError("modem did not answer ATE0: %r" % history)
    return modem


class Esp32Sim:
    """One running esp32sim process with separate UART0/UART1 TCP endpoints."""

    def __init__(self, config=None, work_dir=None, open_console=False,
                 buslog_path=None, vcd_path=None):
        self.config = config or SimConfig()
        if work_dir is None:
            self.work_dir = pathlib.Path(
                tempfile.mkdtemp(prefix="esp-ppp-sim-"))
            self._owns_work_dir = True
        else:
            self.work_dir = pathlib.Path(work_dir)
            self.work_dir.mkdir(parents=True, exist_ok=True)
            self._owns_work_dir = False
        self.open_console = open_console
        self.buslog_path = (pathlib.Path(buslog_path) if buslog_path
                            else None)
        self.vcd_path = pathlib.Path(vcd_path) if vcd_path else None
        self.stdout_path = self.work_dir / "sim-stdout.log"
        self.stderr_path = self.work_dir / "sim-stderr.log"
        self.console_log_path = self.work_dir / "console.log"
        self.proc = None
        self.console = None
        self._modem = None
        self._transports = []
        self._endpoints = {}
        self._stdout = bytearray()
        self._stderr = bytearray()
        self._lock = threading.Lock()
        self._cond = threading.Condition(self._lock)
        self._threads = []
        self._reader_done = {}
        self._closed = False

    def command(self):
        cfg = self.config
        cmd = [
            cfg.sim_bin,
            "--chip", "s3",
            "--board", "none",
            "--boot", "rom",
            "--flash-at", "0=%s" % cfg.flash_bin,
            "--flash-mb", "32",
            "--psram-mb", "32",
            "--rom", cfg.rom_elf,
            "--console", "uart0",
            "--wifi", cfg.wifi_spec(),
            "--net", cfg.net,
            "--uart-tcp", "127.0.0.1:0",
            "--uart1-tcp", "127.0.0.1:0",
            "--max-seconds", "%g" % cfg.max_seconds,
            "--no-dump",
        ]
        if cfg.flash_elf and pathlib.Path(cfg.flash_elf).exists():
            cmd += ["--elf", cfg.flash_elf]
        if self.buslog_path is not None:
            cmd += ["--buslog", str(self.buslog_path)]
        if self.vcd_path is not None:
            cmd += ["--vcd", str(self.vcd_path)]
        return cmd

    def _parse_endpoint(self, line):
        parsed = parse_uart_line(line.decode("latin-1", "replace"))
        if parsed is not None:
            uart, host, port = parsed
            with self._lock:
                self._endpoints[uart] = (host, port)
                self._cond.notify_all()

    def start(self, timeout=20.0):
        for label, path in (("simulator", self.config.sim_bin),
                            ("ROM ELF", self.config.rom_elf),
                            ("firmware", self.config.flash_bin)):
            if not pathlib.Path(path).is_file():
                raise SimError(
                    "%s not found: %s (run make setup and make build)"
                    % (label, path))
        cmd = self.command()
        try:
            self.proc = subprocess.Popen(
                cmd,
                stdin=subprocess.DEVNULL,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                start_new_session=True,
            )
        except OSError as exc:
            raise SimError("cannot start %s: %s" % (cmd[0], exc)) from exc

        self._reader_done = {"stdout": False, "stderr": False}
        for name, stream, chunks, path, cb in (
            ("stdout", self.proc.stdout, self._stdout, self.stdout_path, None),
            ("stderr", self.proc.stderr, self._stderr, self.stderr_path,
             self._parse_endpoint),
        ):
            def run(stream=stream, chunks=chunks, path=path, cb=cb,
                    name=name):
                try:
                    _line_reader(stream, chunks, path, self._lock,
                                 self._cond, cb)
                finally:
                    with self._cond:
                        self._reader_done[name] = True
                        self._cond.notify_all()
            thread = threading.Thread(target=run, daemon=True)
            thread.start()
            self._threads.append(thread)

        deadline = time.monotonic() + timeout
        with self._cond:
            while True:
                if 0 in self._endpoints and 1 in self._endpoints:
                    break
                if self.proc.poll() is not None:
                    raise SimError(
                        "simulator exited early with %s:\n%s"
                        % (self.proc.returncode, self._tail(self._stderr)))
                left = deadline - time.monotonic()
                if left <= 0:
                    self.stop()
                    raise SimError(
                        "simulator did not open UART TCP ports:\n%s"
                        % self._tail(self._stderr))
                self._cond.wait(min(left, 0.2))

        if self.open_console:
            self.console = ConsoleReader(
                self.open_uart(0), log_path=self.console_log_path).start()
        return self

    def _tail(self, data, limit=2000):
        return bytes(data[-limit:]).decode("latin-1", "replace")

    def endpoint(self, uart):
        with self._lock:
            endpoint = self._endpoints.get(uart)
        if endpoint is None:
            raise SimError("UART%d endpoint was not announced" % uart)
        return endpoint

    def uart_url(self, uart):
        host, port = self.endpoint(uart)
        return "socket://%s:%d" % (host, port)

    def open_uart(self, uart, timeout=3.0):
        """Open a raw TCP connection to UART0 or UART1."""
        host, port = self.endpoint(uart)
        deadline = time.monotonic() + timeout
        last_exc = None
        while True:
            try:
                transport = RawTcpTransport(host, port)
                self._transports.append(transport)
                if uart == 1:
                    self._modem = transport
                return transport
            except OSError as exc:
                last_exc = exc
                if time.monotonic() >= deadline:
                    raise SimError(
                        "cannot connect to UART%d at %s:%d: %s"
                        % (uart, host, port, last_exc)) from exc
                time.sleep(0.05)

    def open_modem(self, timeout=3.0):
        return self.open_uart(1, timeout=timeout)

    def stderr_text(self):
        with self._lock:
            return bytes(self._stderr).decode("latin-1", "replace")

    def stdout_text(self):
        with self._lock:
            return bytes(self._stdout).decode("latin-1", "replace")

    def emulated_time(self):
        """Return the last emulated time printed in the simulator report."""
        found = REPORT_TIME_RE.findall(self.stderr_text())
        return float(found[-1]) if found else None

    def wait(self, timeout=None):
        """Wait for a natural simulator exit and keep the logs available."""
        if self.proc is None:
            return None
        code = self.proc.wait(timeout=timeout)
        for thread in self._threads:
            thread.join(timeout=2.0)
        if self.console is not None:
            self.console.close()
        return code

    def stop(self, timeout=5.0):
        if self._closed:
            return self.proc.returncode if self.proc is not None else None
        self._closed = True
        if self.console is not None:
            self.console.close()
            self.console = None
        for transport in list(self._transports):
            try:
                transport.close()
            except Exception:
                pass
        self._transports = []
        self._modem = None
        if self.proc is not None and self.proc.poll() is None:
            try:
                os.killpg(os.getpgid(self.proc.pid), signal.SIGTERM)
            except OSError:
                try:
                    self.proc.terminate()
                except OSError:
                    pass
            try:
                self.proc.wait(timeout=timeout)
            except subprocess.TimeoutExpired:
                try:
                    os.killpg(os.getpgid(self.proc.pid), signal.SIGKILL)
                except OSError:
                    try:
                        self.proc.kill()
                    except OSError:
                        pass
                try:
                    self.proc.wait(timeout=2.0)
                except subprocess.TimeoutExpired:
                    pass
        for thread in self._threads:
            thread.join(timeout=2.0)
        if self._owns_work_dir:
            # Owned work directories stay in the temporary area for
            # inspection; callers pass work_dir to choose a persistent folder.
            pass
        return self.proc.returncode if self.proc is not None else None

    def __enter__(self):
        return self.start()

    def __exit__(self, exc_type, exc, tb):
        self.stop()
        return False


class CaptureTransport:
    """Wrap a transport and keep the bytes read during a relay.

    The lwIP relay may read a trailing ``NO CARRIER`` just as the peer exits
    and fail to forward it.  Keeping every read lets a runner or test still
    see it after the relay returns.
    """

    def __init__(self, inner):
        self.inner = inner
        self.seen = bytearray()

    def read(self, timeout=0.1):
        data = self.inner.read(timeout)
        if data:
            self.seen.extend(data)
        return data

    def read_available(self):
        data = self.inner.read_available()
        if data:
            self.seen.extend(data)
        return data

    def write(self, data):
        return self.inner.write(data)

    def close(self):
        return self.inner.close()


def wait_until(predicate, timeout, interval=0.05, description="condition"):
    """Poll ``predicate`` until true or raise ``TimeoutError``."""
    deadline = time.monotonic() + timeout
    while True:
        if predicate():
            return True
        if time.monotonic() >= deadline:
            raise TimeoutError("timed out waiting for %s" % description)
        time.sleep(interval)
