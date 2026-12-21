#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Host-local TCP and UDP servers for esp32sim NAT flow tests (VS-HS-01)."""

import socket
import threading


class TcpTestServer:
    """Host-local TCP server for NAT flow and failure tests.

    Accepts ``connections`` sockets.  If ``reply`` is set, it sends that
    payload on every accepted socket after all connections have sent their
    request bytes; this shows the flows were open at the same time.
    ``reply`` may be a mapping from request payload to reply, or a callable
    that receives the request payload.  With ``keep_open`` it reads the
    request and holds the socket open until ``stop()`` so the peer can hit
    its reply timeout.
    """

    def __init__(self, connections=1, read_len=0, reply=None,
                 keep_open=False, timeout=15.0):
        self.connections = connections
        self.read_len = read_len
        self.reply = reply
        self.keep_open = keep_open
        self.timeout = timeout
        self.received = []
        self.errors = []
        self._release = threading.Event()
        self._stopped = False
        self._sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self._sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self._sock.bind(("0.0.0.0", 0))
        self._sock.listen(max(1, connections))
        self._sock.settimeout(timeout)
        self.port = self._sock.getsockname()[1]
        self._thread = threading.Thread(target=self._serve, daemon=True)

    def start(self):
        self._thread.start()
        return self

    def _read_payload(self, conn):
        conn.settimeout(self.timeout)
        data = bytearray()
        while len(data) < self.read_len:
            chunk = conn.recv(4096)
            if not chunk:
                break
            data.extend(chunk)
        return bytes(data)

    def _reply_for(self, payload):
        if callable(self.reply):
            return self.reply(payload)
        if isinstance(self.reply, dict):
            return self.reply[payload]
        return self.reply

    def _serve(self):
        conns = []
        try:
            for _ in range(self.connections):
                conn, _ = self._sock.accept()
                conn.settimeout(self.timeout)
                conns.append(conn)
            payloads = []
            for conn in conns:
                payload = self._read_payload(conn)
                self.received.append(payload)
                payloads.append(payload)
            if self.keep_open:
                self._release.wait(self.timeout)
            elif self.reply is not None:
                for conn, payload in zip(conns, payloads):
                    conn.sendall(self._reply_for(payload))
        except Exception as exc:  # noqa: BLE001 - asserted by the test
            self.errors.append(exc)
        finally:
            for conn in conns:
                try:
                    conn.close()
                except OSError:
                    pass

    def stop(self):
        self._release.set()
        if not self._stopped:
            self._stopped = True
            try:
                self._sock.close()
            except OSError:
                pass
        if self._thread.is_alive():
            self._thread.join(timeout=3.0)


class UdpTestServer:
    """Host-local UDP server for NAT reply and failure tests.

    Reads one datagram.  If ``reply`` is set, it sends that payload back.
    With ``reply=None`` it stays silent so the peer hits its reply timeout.
    """

    def __init__(self, reply=None, timeout=15.0):
        self.reply = reply
        self.timeout = timeout
        self.received = []
        self.errors = []
        self._sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self._sock.bind(("0.0.0.0", 0))
        self._sock.settimeout(timeout)
        self.port = self._sock.getsockname()[1]
        self._thread = threading.Thread(target=self._serve, daemon=True)

    def start(self):
        self._thread.start()
        return self

    def _serve(self):
        try:
            data, addr = self._sock.recvfrom(4096)
            self.received.append(data)
            if self.reply is not None:
                self._sock.sendto(self.reply, addr)
        except Exception as exc:  # noqa: BLE001 - asserted by the test
            self.errors.append(exc)

    def stop(self):
        try:
            self._sock.close()
        except OSError:
            pass
        if self._thread.is_alive():
            self._thread.join(timeout=3.0)
