#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Central test configuration for esp32sim sessions (VS-HS-01)."""

import dataclasses
import os
import pathlib
import socket

REPO = pathlib.Path(__file__).resolve().parents[3]

DEFAULT_SSID = "ESP-PPP"
DEFAULT_PSK = "esp32sim"
DEFAULT_STATION_IP = "10.0.2.15"
DEFAULT_GATEWAY_IP = "10.0.2.2"
DEFAULT_PPP_DEVICE_IP = "192.168.11.1"
DEFAULT_PPP_PEER_IP = "192.168.11.2"


def board_build_dir(repo=None):
    """Return the build directory for BOARD or the board in board.txt."""
    root = pathlib.Path(repo) if repo is not None else REPO
    board = os.environ.get("BOARD", "").strip()
    if not board:
        board_file = root / "board.txt"
        try:
            board = board_file.read_text(encoding="utf-8").strip()
        except OSError:
            board = "esp32s3_devkitc/esp32s3/procpu"
    return root / "build" / board.replace("/", "_")


def _default_sim_bin():
    return os.environ.get(
        "ESP32SIM_BIN",
        str(REPO / "third_party" / "esp32sim" / "target" / "release" / "esp32sim"),
    )


def _default_rom_elf():
    return os.environ.get(
        "ESP32SIM_ROM_ELF",
        str(REPO / "third_party" / "esp32sim" / "web" / "wasm" / "fw"
            / "esp32s3_rev0_rom.elf"),
    )


def _default_flash_bin():
    explicit = os.environ.get("ESP_PPP_SIM_FIRMWARE")
    if explicit:
        return explicit
    return str(board_build_dir() / "zephyr" / "zephyr.bin")


def _default_flash_elf():
    explicit = os.environ.get("ESP_PPP_SIM_ELF")
    if explicit:
        return explicit
    return str(board_build_dir() / "zephyr" / "zephyr.elf")


def detect_host_ip():
    """Return a local host IPv4 address for simulator NAT targets.

    A UDP connect sends no packet; it only asks the kernel which source
    address the default route would use.  Tests bind their local service on
    0.0.0.0, and esp32sim's NAT connects to this address from the host.
    """
    override = os.environ.get("ESP_PPP_SIM_HOST_IP", "").strip()
    if override:
        return override
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        sock.connect(("192.0.2.1", 9))
        return sock.getsockname()[0]
    except OSError:
        return "127.0.0.1"
    finally:
        sock.close()


@dataclasses.dataclass
class SimConfig:
    """Settings shared by esp32sim tests and scripts.

    The Wi-Fi network defaults to the WPA2 test network ``ESP-PPP`` with
    password ``esp32sim``, and the addresses default to esp32sim's fixed
    virtual network.  Use command-line or environment overrides when a test
    runs against another simulator layout.
    """

    ssid: str = dataclasses.field(
        default_factory=lambda: os.environ.get("ESP_PPP_SIM_SSID",
                                               DEFAULT_SSID))
    psk: str = dataclasses.field(
        default_factory=lambda: os.environ.get("ESP_PPP_SIM_PSK",
                                               DEFAULT_PSK))
    station_ip: str = dataclasses.field(
        default_factory=lambda: os.environ.get("ESP_PPP_SIM_STATION_IP",
                                               DEFAULT_STATION_IP))
    gateway_ip: str = dataclasses.field(
        default_factory=lambda: os.environ.get("ESP_PPP_SIM_GATEWAY_IP",
                                               DEFAULT_GATEWAY_IP))
    ppp_device_ip: str = dataclasses.field(
        default_factory=lambda: os.environ.get("ESP_PPP_SIM_PPP_DEVICE_IP",
                                               DEFAULT_PPP_DEVICE_IP))
    ppp_peer_ip: str = dataclasses.field(
        default_factory=lambda: os.environ.get("ESP_PPP_SIM_PPP_PEER_IP",
                                               DEFAULT_PPP_PEER_IP))
    net: str = dataclasses.field(
        default_factory=lambda: os.environ.get("ESP_PPP_SIM_NET", "nat"))
    nat_host_ip: str = dataclasses.field(
        default_factory=lambda: os.environ.get("ESP_PPP_SIM_HOST_IP", ""))
    max_seconds: float = dataclasses.field(
        default_factory=lambda: float(os.environ.get("ESP_PPP_SIM_SECONDS",
                                                     "120")))
    sim_bin: str = dataclasses.field(default_factory=_default_sim_bin)
    rom_elf: str = dataclasses.field(default_factory=_default_rom_elf)
    flash_bin: str = dataclasses.field(default_factory=_default_flash_bin)
    flash_elf: str = dataclasses.field(default_factory=_default_flash_elf)

    def wifi_spec(self):
        """Return the --wifi value for the configured access point."""
        if not self.ssid:
            raise ValueError("simulator SSID must not be empty")
        if "," in self.ssid or "," in self.psk:
            raise ValueError("SSID and PSK must not contain a comma")
        if self.psk:
            return "ssid=%s,psk=%s" % (self.ssid, self.psk)
        return "ssid=%s" % self.ssid

    def join_command(self):
        """Return the AT+CWJAP command for this network."""
        return 'AT+CWJAP="%s","%s"' % (self.ssid, self.psk)

    def expected_cwjap_prefix(self):
        """Return the expected prefix of the AT+CWJAP? address field."""
        return "+CWJAP:"

    def host_ip(self):
        """Return the host-local IPv4 address that NAT tests target."""
        return self.nat_host_ip or detect_host_ip()
