#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Unit tests for the esp32sim harness helpers without a simulator process
(VS-HS-01).

Protects endpoint parsing, simulator command construction, console draining,
AT command framing/redaction, and raw serial transport contracts.
"""

import os
import pathlib
import pty
import select
import tempfile
import termios
import unittest

from . import harness
from .config import SimConfig


class FakeTransport:
    def __init__(self, chunks=()):
        self.chunks = list(chunks)
        self.written = bytearray()
        self.closed = False
        self.timeout_seen = []

    def write(self, data):
        self.written += data

    def read(self, timeout=0.0):
        self.timeout_seen.append(timeout)
        if self.chunks:
            return self.chunks.pop(0)
        return b""

    def read_available(self):
        return self.chunks.pop(0) if self.chunks else b""

    def close(self):
        self.closed = True


class EndpointTests(unittest.TestCase):
    def test_parse_uart0_and_uart1_lines(self):
        self.assertEqual(
            harness.parse_uart_line(
                "[emu] UART0 on tcp 127.0.0.1:34567: connect with socket://"),
            (0, "127.0.0.1", 34567))
        self.assertEqual(
            harness.parse_uart_line(
                "[emu] UART1 on tcp 127.0.0.1:45678: connect with socket://"),
            (1, "127.0.0.1", 45678))

    def test_non_endpoint_lines_return_none(self):
        self.assertIsNone(harness.parse_uart_line("[emu] booting"))
        self.assertIsNone(harness.parse_uart_line(
            "[emu] UART2 on tcp 127.0.0.1:1: connect with socket://"))
        self.assertIsNone(harness.parse_uart_line(
            "[emu] UART0 on tcp bad:port: connect with socket://"))


class CommandTests(unittest.TestCase):
    def test_command_uses_separate_tcp_endpoints_and_config(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            flash = root / "zephyr.bin"
            flash.write_bytes(b"\0")
            cfg = SimConfig(
                sim_bin="/bin/sim", rom_elf="/rom.elf",
                flash_bin=str(flash), flash_elf=str(root / "missing.elf"),
                max_seconds=12.5, net="nat")
            work = root / "run"
            sim = harness.Esp32Sim(
                cfg, work_dir=work, buslog_path=root / "bus.log",
                vcd_path=root / "trace.vcd")
            cmd = sim.command()
        self.assertEqual(cmd[0], "/bin/sim")
        self.assertIn("--uart-tcp", cmd)
        self.assertEqual(cmd[cmd.index("--uart-tcp") + 1], "127.0.0.1:0")
        self.assertIn("--uart1-tcp", cmd)
        self.assertEqual(cmd[cmd.index("--uart1-tcp") + 1], "127.0.0.1:0")
        self.assertEqual(cmd[cmd.index("--wifi") + 1],
                         "ssid=ESP-PPP,psk=esp32sim")
        self.assertEqual(cmd[cmd.index("--net") + 1], "nat")
        self.assertEqual(cmd[cmd.index("--max-seconds") + 1], "12.5")
        self.assertEqual(cmd[cmd.index("--buslog") + 1],
                         str(root / "bus.log"))
        self.assertEqual(cmd[cmd.index("--vcd") + 1],
                         str(root / "trace.vcd"))
        self.assertIn("--no-dump", cmd)
        self.assertNotIn("--elf", cmd)

    def test_flash_elf_is_added_when_present(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            flash = root / "zephyr.bin"
            elf = root / "zephyr.elf"
            flash.write_bytes(b"\0")
            elf.write_bytes(b"\0")
            cfg = SimConfig(sim_bin="/bin/sim", rom_elf="/rom.elf",
                            flash_bin=str(flash), flash_elf=str(elf))
            cmd = harness.Esp32Sim(cfg, work_dir=root / "run").command()
        self.assertEqual(cmd[cmd.index("--elf") + 1], str(elf))


class ConsoleReaderTests(unittest.TestCase):
    def test_close_drains_bytes_queued_on_the_socket(self):
        with tempfile.TemporaryDirectory() as tmp:
            log_path = pathlib.Path(tmp) / "console.log"
            transport = FakeTransport()
            reader = harness.ConsoleReader(transport, log_path).start()
            transport.chunks.append(b"<dbg> late line\n")
            reader.close()
            self.assertEqual(reader.data(), b"<dbg> late line\n")
            self.assertEqual(log_path.read_bytes(), b"<dbg> late line\n")
            self.assertTrue(transport.closed)


class AtModemTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="atmodem-test-")
        self.addCleanup(self.tmp.cleanup)
        self.transcript = pathlib.Path(self.tmp.name) / "modem.txt"

    def test_send_and_expect_preserves_bytes_after_token(self):
        transport = FakeTransport([b"ATE0\r\nOK\r\n", b"trailing"])
        modem = harness.AtModem(transport, self.transcript)
        modem.send("ATE0")
        self.assertEqual(bytes(transport.written), b"ATE0\r")
        self.assertEqual(modem.expect(["OK", "ERROR"], 1.0), "OK")
        # The second chunk is read and preserved after the token.
        self.assertIsNone(modem.expect(["NEVER"], 0.05))
        self.assertEqual(modem.take_pending(), b"\r\ntrailing")
        self.assertIn(">> ATE0", self.transcript.read_text("latin-1"))
        modem.close()
        self.assertTrue(transport.closed)

    def test_read_line_and_timeout(self):
        transport = FakeTransport([b"esp_ppp\r\nOK\r\n"])
        modem = harness.AtModem(transport)
        self.assertEqual(modem.read_line(0.5), "esp_ppp")
        self.assertEqual(modem.read_line(0.5), "OK")
        self.assertIsNone(modem.read_line(0.01))

    def test_connect_reply_keeps_ppp_prefix_bytes(self):
        transport = FakeTransport([b"\r\nOK\r\nCONNECT\r\n\x7e\xff\x7d\x23"])
        modem = harness.AtModem(transport)
        token, pending = modem.dial_ppp(1.0)
        self.assertEqual(token, "CONNECT")
        self.assertEqual(pending, b"\r\n\x7e\xff\x7d\x23")

    def test_wait_command_mode_and_join(self):
        transport = FakeTransport([b"OK\r\n", b"OK\r\n"])
        modem = harness.AtModem(transport)
        self.assertTrue(modem.wait_command_mode(1.0))
        self.assertEqual(modem.join('AT+CWJAP="lab",""', 1.0), "OK")
        self.assertEqual(bytes(transport.written),
                         b"ATE0\rAT+CWJAP=\"lab\",\"\"\r")

    def test_transcript_redacts_secrets_but_history_stays_raw(self):
        transport = FakeTransport([
            b'echo AT+CWJAP="lab","topsecret"\r\nOK\r\n'])
        modem = harness.AtModem(transport, self.transcript,
                                redact=["topsecret"])
        modem.send('AT+CWJAP="lab","topsecret"')
        self.assertEqual(modem.expect(["OK"], 1.0), "OK")
        text = self.transcript.read_text("latin-1")
        self.assertNotIn("topsecret", text)
        self.assertIn('AT+CWJAP="lab","***"', text)
        self.assertIn("echo AT+CWJAP=\"lab\",\"***\"", text)
        self.assertIn(b"topsecret", bytes(modem.history))
        modem.close()

    def test_expect_keeps_transport_error_in_last_error(self):
        class BrokenTransport(FakeTransport):
            def read(self, timeout=0.0):
                raise OSError("adapter gone")

        modem = harness.AtModem(BrokenTransport())
        self.assertIsNone(modem.expect(["OK"], 0.05))
        self.assertIsInstance(modem.last_error, OSError)
        self.assertIn("adapter gone", str(modem.last_error))
        healthy = harness.AtModem(FakeTransport())
        healthy.last_error = OSError("old")
        self.assertIsNone(healthy.expect(["OK"], 0.01))
        self.assertIsNone(healthy.last_error)


class SerialTransportTests(unittest.TestCase):
    def test_pty_roundtrip_raw_settings_and_restore(self):
        master, slave = pty.openpty()
        self.addCleanup(os.close, master)
        self.addCleanup(os.close, slave)
        name = os.ttyname(slave)
        before = termios.tcgetattr(slave)
        transport = harness.SerialTransport(name, 115200)
        try:
            self.assertEqual(transport.baud, 115200)
            attrs = termios.tcgetattr(slave)
            self.assertEqual(attrs[4], termios.B115200)
            self.assertEqual(attrs[5], termios.B115200)
            self.assertEqual(attrs[2] & termios.CSIZE, termios.CS8)
            self.assertFalse(attrs[2] & termios.PARENB)
            self.assertFalse(attrs[2] & termios.CSTOPB)
            self.assertFalse(attrs[3] & termios.ICANON)
            self.assertFalse(attrs[3] & termios.ECHO)
            transport.write(b"to-device\r")
            ready, _, _ = select.select([master], [], [], 1.0)
            self.assertTrue(ready)
            self.assertEqual(os.read(master, 64), b"to-device\r")
            os.write(master, b"from-device\r")
            self.assertEqual(transport.read(1.0), b"from-device\r")
        finally:
            transport.close()
        self.assertEqual(termios.tcgetattr(slave), before)
        with self.assertRaises(OSError):
            transport.read(0.1)
        with self.assertRaises(OSError):
            transport.write(b"x")

    def test_unsupported_baud_rejected_before_open(self):
        with self.assertRaises(ValueError):
            harness.SerialTransport("/dev/does-not-exist", 12345)

    def test_missing_device_raises_oserror(self):
        with self.assertRaises(OSError):
            harness.SerialTransport("/dev/esp-ppp-missing-device", 115200)


if __name__ == "__main__":
    unittest.main()
