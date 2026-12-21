#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Bridge a simulator UART link to a local PTY for a serial tool.

The simulator exposes a UART over raw TCP (``socket://`` or ``tcp://`` for
esp32sim) or RFC2217.  A serial tool that cannot open those URLs can open a
PTY.  This bridge owns one PTY and a symlink to its slave path and forwards
bytes in both directions:

    simulator <--raw TCP or RFC2217--> bridge <--PTY master/slave--> serial tool

Start one independent bridge for each UART that needs a PTY.  The bridge never
invokes ``sudo`` or ``pppd``; a human may run their own tool against the printed
symlink.  Starting the bridge first is fine: it keeps the link live, waits for
the simulator, and reconnects if the simulator restarts.

The setup slave fd is closed after raw mode is set, so the serial tool is the
only holder.  Until it opens the symlink the kernel returns ``EIO`` on the
master.  That is treated as "no slave" rather than an error; bytes from the
device are buffered and delivered when the slave appears, because writing to
the master without a slave silently discards data on Linux.

Inputs are ``--url`` (raw TCP or RFC2217 endpoint, default
``rfc2217://localhost:4000``), ``--baudrate`` for RFC2217, ``--link`` (PTY
symlink, default ``/tmp/ppp-bridge``) and optional ``--trace FILE``.  Side
effects are the PTY and its symlink (an existing symlink at ``--link`` is
replaced; a non-symlink path is refused) and the optional trace file.  The
process writes status messages to stdout/stderr and needs pySerial only for
``rfc2217://`` URLs.  Exit status is 0 on Ctrl-C or a clean close and 2 on
setup or import errors.
"""

import argparse
import errno
import os
import select
import sys
import time
import tty

try:
    from . import wire
except ImportError:
    import wire  # noqa: E402

DEFAULT_URL = "rfc2217://localhost:4000"
DEFAULT_LINK = "/tmp/ppp-bridge"
DEFAULT_BAUDRATE = 115200
BUFFER_LIMIT = 64 * 1024
RETRY_SECONDS = 2.0
REPORT_SECONDS = 30.0
PUMP_TIMEOUT = 0.05


class RemoteClosed(Exception):
    """The RFC2217 connection failed; the caller should reconnect."""


class TraceWriter:
    """Best-effort hex trace of every forwarded chunk.

    Each record is two lines::

        <milliseconds> <direction> <byte count>
        <space-separated lowercase hex bytes>

    ``direction`` is ``DEV->PTY`` for bytes read from RFC2217 and
    ``PTY->DEV`` for bytes read from the PTY master.  The file is flushed
    after every record so a crash or Ctrl-C keeps what was forwarded.
    Trace failures never stop the bridge.
    """

    def __init__(self, path):
        self.path = path
        self._start = time.monotonic()
        self._file = None
        try:
            self._file = open(path, "w", encoding="ascii")
        except OSError as exc:
            self._warn(exc)

    def _warn(self, exc):
        if self._file is not None:
            try:
                self._file.close()
            except OSError:
                pass
            self._file = None
        print("bridge: trace %s disabled: %s" % (self.path, exc),
              file=sys.stderr)

    def record(self, direction, data):
        if self._file is None or not data:
            return
        elapsed_ms = (time.monotonic() - self._start) * 1000.0
        try:
            self._file.write("%.3f %s %d\n%s\n" % (
                elapsed_ms, direction, len(data), data.hex(" ")))
            self._file.flush()
        except (OSError, ValueError) as exc:
            self._warn(exc)

    def close(self):
        if self._file is None:
            return
        try:
            self._file.close()
        except OSError:
            pass
        self._file = None


def replace_symlink(link_path, target):
    """Point ``link_path`` at ``target``, replacing only a symlink."""
    link_path = os.path.abspath(link_path)
    if os.path.lexists(link_path):
        if not os.path.islink(link_path):
            raise OSError(
                "%s exists and is not a symlink; refusing to replace it"
                % link_path)
        os.unlink(link_path)
    parent = os.path.dirname(link_path)
    if parent:
        os.makedirs(parent, exist_ok=True)
    os.symlink(target, link_path)


def remove_symlink(link_path, target):
    """Remove ``link_path`` only if it still points at ``target``."""
    link_path = os.path.abspath(link_path)
    if os.path.islink(link_path) and os.readlink(link_path) == target:
        os.unlink(link_path)


class Bridge:
    """Pump bytes between one PTY master and one RFC2217 transport."""

    def __init__(self, link_path, master_fd, pts_path, remote=None,
                 trace=None):
        self.link_path = os.path.abspath(link_path)
        self.master_fd = master_fd
        self.pts_path = pts_path
        self.remote = remote
        self.trace = trace
        self.slave_present = False
        self.to_slave = bytearray()
        self.to_remote = bytearray()
        self._closed = False

    @classmethod
    def create(cls, link_path, remote=None, trace=None):
        """Create the PTY, set raw mode, close the slave, and add the link."""
        master_fd, slave_fd = os.openpty()
        try:
            tty.setraw(slave_fd)
            pts_path = os.ttyname(slave_fd)
        except Exception:
            os.close(slave_fd)
            os.close(master_fd)
            raise
        os.close(slave_fd)
        os.set_blocking(master_fd, False)
        try:
            replace_symlink(link_path, pts_path)
        except Exception:
            os.close(master_fd)
            raise
        return cls(link_path, master_fd, pts_path, remote, trace)

    def attach(self, remote):
        self.remote = remote

    def detach(self):
        remote, self.remote = self.remote, None
        if remote is not None:
            remote.close()

    def pump(self, timeout=PUMP_TIMEOUT):
        """One non-blocking pass in both directions."""
        select.select([self.master_fd], [], [], timeout)
        self._read_master()
        self._drain_remote()
        self._flush_to_slave()
        self._flush_to_remote()

    def run(self):
        """Pump until Ctrl-C (False) or a lost connection (True)."""
        try:
            while True:
                self.pump()
        except KeyboardInterrupt:
            return False
        except RemoteClosed as exc:
            print("bridge: RFC2217 connection lost: %s" % exc.args[0],
                  file=sys.stderr)
            return True

    def close(self):
        if self._closed:
            return
        self._closed = True
        try:
            self.detach()
        finally:
            remove_symlink(self.link_path, self.pts_path)
            os.close(self.master_fd)

    def _read_master(self):
        try:
            data = os.read(self.master_fd, 4096)
        except BlockingIOError:
            self.slave_present = True
            return
        except OSError as exc:
            if exc.errno == errno.EIO:
                self.slave_present = False
                return
            raise
        if not data:
            return
        self.slave_present = True
        self.to_remote += data

    def _drain_remote(self):
        if self.remote is None or len(self.to_slave) >= BUFFER_LIMIT:
            return
        try:
            data = self.remote.read_available()
        except OSError as exc:
            raise RemoteClosed(exc) from exc
        if data:
            self.to_slave += data

    def _flush_to_slave(self):
        if not self.slave_present or not self.to_slave:
            return
        try:
            written = os.write(self.master_fd, self.to_slave)
        except BlockingIOError:
            return
        except OSError as exc:
            if exc.errno == errno.EIO:
                self.slave_present = False
                return
            raise
        if written:
            if self.trace is not None:
                self.trace.record("DEV->PTY", bytes(self.to_slave[:written]))
            del self.to_slave[:written]

    def _flush_to_remote(self):
        if self.remote is None or not self.to_remote:
            return
        data = bytes(self.to_remote)
        try:
            self.remote.write(data)
        except OSError as exc:
            raise RemoteClosed(exc) from exc
        if self.trace is not None:
            self.trace.record("PTY->DEV", data)
        del self.to_remote[:len(data)]


def connect_once(url, baudrate, serial_factory=None):
    """Open one transport for ``url``; raise OSError/ImportError on failure."""
    if url.startswith("rfc2217://"):
        if serial_factory is None:
            import serial  # noqa: PLC0415 - optional dependency by design
            serial_factory = serial.serial_for_url
        return wire.Rfc2217Transport(
            url, baudrate=baudrate, timeout=0,
            serial_factory=serial_factory)
    if url.startswith(("socket://", "tcp://")):
        host, port = wire.parse_tcp_url(url)
        return wire.RawTcpTransport(host, port)
    raise ValueError("--url must start with socket://, tcp:// or rfc2217://")


def connect_forever(url, baudrate, serial_factory=None):
    """Return a connected raw-TCP or RFC2217 transport, retrying on failure."""
    last_report = None
    while True:
        try:
            return connect_once(url, baudrate, serial_factory=serial_factory)
        except OSError as exc:
            now = time.monotonic()
            if last_report is None or now - last_report >= REPORT_SECONDS:
                print("bridge: cannot connect to %s: %s" % (url, exc),
                      file=sys.stderr)
                print("bridge: start the simulator; retrying every %.0f s."
                      % RETRY_SECONDS, file=sys.stderr)
                last_report = now
            time.sleep(RETRY_SECONDS)


def parse_args(argv):
    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--url", default=DEFAULT_URL,
                        help="raw TCP or RFC2217 URL (default %(default)s)")
    parser.add_argument("--baudrate", type=int, default=DEFAULT_BAUDRATE,
                        help="RFC2217 baud rate (ignored for raw TCP; "
                             "default %(default)s)")
    parser.add_argument("--link", default=DEFAULT_LINK,
                        help="PTY symlink for a serial tool "
                             "(default %(default)s)")
    parser.add_argument("--trace", metavar="FILE",
                        help="write a hex trace of forwarded bytes to FILE")
    return parser.parse_args(argv)


def main(argv=None):
    args = parse_args(sys.argv[1:] if argv is None else argv)

    trace = TraceWriter(args.trace) if args.trace else None
    try:
        try:
            bridge = Bridge.create(args.link, trace=trace)
        except OSError as exc:
            print("bridge: cannot create the PTY link: %s" % exc,
                  file=sys.stderr)
            return 2

        print("bridge: link %s -> %s" % (bridge.link_path, bridge.pts_path))
        print("bridge: waiting for %s" % args.url)

        try:
            while True:
                try:
                    remote = connect_forever(args.url, args.baudrate)
                except ImportError as exc:
                    print("bridge: RFC2217 needs pySerial: %s" % exc,
                          file=sys.stderr)
                    print("bridge: install it with: python3 -m pip install "
                          "pyserial", file=sys.stderr)
                    return 2
                bridge.attach(remote)
                print("bridge: connected to %s" % args.url)
                try:
                    reconnect = bridge.run()
                finally:
                    bridge.detach()
                if not reconnect:
                    break
                print("bridge: reconnecting to %s" % args.url,
                      file=sys.stderr)
        except KeyboardInterrupt:
            pass
        finally:
            bridge.close()
            print("bridge: closed %s" % bridge.link_path)
        return 0
    finally:
        if trace is not None:
            trace.close()


if __name__ == "__main__":
    sys.exit(main())
