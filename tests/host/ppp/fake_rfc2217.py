#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Minimal RFC2217 server for bridge delivery tests (stdlib only, VS-HS-02).

pySerial's RFC2217 client does not open a bare TCP socket: it negotiates
Telnet options, then sends ``IAC SB COM_PORT_OPTION SET_*`` subnegotiations
and waits for the matching ``SERVER_SET_*`` answer.  This server speaks just
enough of that exchange for ``serial.serial_for_url("rfc2217://...")`` to
open, then pushes one payload with a single ``socket.send`` call, doubling
any IAC (0xFF) byte as the Telnet layer requires.

It is a test double, not a general RFC2217 implementation: it handles one
connection and only the subset pySerial uses during ``open()``.
"""

import socket
import threading

IAC = 0xFF
SB = 0xFA
SE = 0xF0
DO = 0xFD
DONT = 0xFE
WILL = 0xFB
WONT = 0xFC

COM_PORT_OPTION = 0x2C

PURGE_DATA = 0x0C
PURGE_TRANSMIT_BUFFER = 0x02

# Client SET_* option -> SERVER_SET_* answer.  The server echoes the value so
# pySerial's check_answer() accepts the change.
ANSWER = {
    0x01: 0x65,   # SET_BAUDRATE   -> SERVER_SET_BAUDRATE
    0x02: 0x66,   # SET_DATASIZE   -> SERVER_SET_DATASIZE
    0x03: 0x67,   # SET_PARITY     -> SERVER_SET_PARITY
    0x04: 0x68,   # SET_STOPSIZE   -> SERVER_SET_STOPSIZE
    0x05: 0x69,   # SET_CONTROL    -> SERVER_SET_CONTROL
    0x0A: 0x6E,   # SET_LINESTATE_MASK -> SERVER_SET_LINESTATE_MASK
    0x0B: 0x6F,   # SET_MODEMSTATE_MASK -> SERVER_SET_MODEMSTATE_MASK
    PURGE_DATA: 0x70,  # -> SERVER_PURGE_DATA
}


class FakeRfc2217Server:
    """One-shot RFC2217 endpoint that sends ``payload`` in one ``send``."""

    def __init__(self, payload):
        self.payload = bytes(payload)
        self.error = None
        self.sent = threading.Event()
        self._sent_once = False
        self._stop = False
        self._conn = None
        self._listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self._listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self._listener.bind(("127.0.0.1", 0))
        self._listener.listen(1)
        self.port = self._listener.getsockname()[1]
        self._thread = threading.Thread(target=self._serve, daemon=True)

    def start(self):
        self._thread.start()
        return self

    def close(self):
        self._stop = True
        for sock in (self._conn, self._listener):
            try:
                if sock is not None:
                    sock.close()
            except OSError:
                pass

    def _serve(self):
        try:
            conn, _ = self._listener.accept()
            self._conn = conn
            conn.settimeout(30)
            self._handle(conn)
        except Exception as exc:  # reported to the test via ``error``
            if not self._stop:
                self.error = exc
        finally:
            try:
                if self._conn is not None:
                    self._conn.close()
            except OSError:
                pass

    def _handle(self, conn):
        state = "data"
        command = None
        suboption = bytearray()
        while not self._stop:
            try:
                chunk = conn.recv(1024)
            except socket.timeout:
                break
            if not chunk:
                break
            for byte in chunk:
                if state == "data":
                    if byte == IAC:
                        state = "iac"
                elif state == "iac":
                    if byte == IAC:
                        state = "data"  # escaped client data byte 0xFF
                    elif byte in (DO, DONT, WILL, WONT):
                        command = byte
                        state = "negotiate"
                    elif byte == SB:
                        suboption = bytearray()
                        state = "sub"
                    else:
                        state = "data"
                elif state == "negotiate":
                    self._mirror(conn, command, byte)
                    state = "data"
                elif state == "sub":
                    if byte == IAC:
                        state = "sub_iac"
                    else:
                        suboption.append(byte)
                elif state == "sub_iac":
                    if byte == SE:
                        self._subnegotiate(conn, bytes(suboption))
                        state = "data"
                    elif byte == IAC:
                        suboption.append(IAC)
                        state = "sub"
                    else:
                        suboption += bytes((IAC, byte))
                        state = "sub"

    @staticmethod
    def _mirror(conn, command, option):
        # Accept every positive option negotiation so pySerial's mandatory
        # BINARY and COM_PORT_OPTION options become active.
        if command == WILL:
            conn.sendall(bytes((IAC, DO, option)))
        elif command == DO:
            conn.sendall(bytes((IAC, WILL, option)))

    def _subnegotiate(self, conn, suboption):
        if len(suboption) < 2 or suboption[0] != COM_PORT_OPTION:
            return
        option = suboption[1]
        value = suboption[2:]
        answer = ANSWER.get(option)
        if answer is None:
            return
        reply = (bytes((IAC, SB, COM_PORT_OPTION, answer))
                 + value.replace(b"\xff", b"\xff\xff")
                 + bytes((IAC, SE)))
        conn.sendall(reply)
        # pySerial sends PURGE_TRANSMIT_BUFFER last in open(), after it has
        # drained the local queue for PURGE_RECEIVE_BUFFER.  Sending the
        # payload here keeps it out of that receive-buffer drain.
        if (option == PURGE_DATA and value[:1]
                == bytes((PURGE_TRANSMIT_BUFFER,))):
            self._send_payload(conn)

    def _send_payload(self, conn):
        if self._sent_once:
            return
        self._sent_once = True
        wire = self.payload.replace(b"\xff", b"\xff\xff")
        sent = conn.send(wire)  # one send call, as the burst contract requires
        if sent != len(wire):
            raise OSError("short send: %d/%d" % (sent, len(wire)))
        self.sent.set()
