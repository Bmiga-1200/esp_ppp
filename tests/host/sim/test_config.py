#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Unit tests for the central esp32sim test configuration (VS-HS-01).

Protects default network values, environment overrides, host IP selection,
and wifi_spec validation.
"""

import os
import pathlib
import tempfile
import unittest
from unittest import mock

from . import config


class SimConfigTests(unittest.TestCase):
    def test_defaults_match_the_simulator_virtual_network(self):
        with mock.patch.dict(os.environ, {}, clear=False):
            for name in ("ESP_PPP_SIM_SSID", "ESP_PPP_SIM_PSK",
                         "ESP_PPP_SIM_STATION_IP",
                         "ESP_PPP_SIM_GATEWAY_IP",
                         "ESP_PPP_SIM_PPP_DEVICE_IP",
                         "ESP_PPP_SIM_PPP_PEER_IP"):
                os.environ.pop(name, None)
            cfg = config.SimConfig()
        self.assertEqual(cfg.ssid, "ESP-PPP")
        self.assertEqual(cfg.psk, "esp32sim")
        self.assertEqual(cfg.station_ip, "10.0.2.15")
        self.assertEqual(cfg.gateway_ip, "10.0.2.2")
        self.assertEqual(cfg.ppp_device_ip, "192.168.11.1")
        self.assertEqual(cfg.ppp_peer_ip, "192.168.11.2")
        self.assertEqual(cfg.net, "nat")
        self.assertEqual(cfg.wifi_spec(), "ssid=ESP-PPP,psk=esp32sim")
        self.assertEqual(cfg.join_command(),
                         'AT+CWJAP="ESP-PPP","esp32sim"')

    def test_open_network_omits_psk(self):
        cfg = config.SimConfig(ssid="ESP-PPP-OPEN", psk="")
        self.assertEqual(cfg.wifi_spec(), "ssid=ESP-PPP-OPEN")
        self.assertEqual(cfg.join_command(), 'AT+CWJAP="ESP-PPP-OPEN",""')

    def test_default_dependency_paths_use_third_party(self):
        with mock.patch.dict(os.environ, {}, clear=False):
            os.environ.pop("ESP32SIM_BIN", None)
            os.environ.pop("ESP32SIM_ROM_ELF", None)
            cfg = config.SimConfig()
        self.assertEqual(
            pathlib.Path(cfg.sim_bin),
            config.REPO / "third_party" / "esp32sim" / "target"
            / "release" / "esp32sim")
        self.assertEqual(
            pathlib.Path(cfg.rom_elf),
            config.REPO / "third_party" / "esp32sim" / "web" / "wasm"
            / "fw" / "esp32s3_rev0_rom.elf")

    def test_environment_overrides_and_psk(self):
        env = {
            "ESP_PPP_SIM_SSID": "lab-net",
            "ESP_PPP_SIM_PSK": "secret",
            "ESP_PPP_SIM_STATION_IP": "10.9.0.15",
            "ESP_PPP_SIM_GATEWAY_IP": "10.9.0.1",
            "ESP_PPP_SIM_PPP_DEVICE_IP": "172.16.0.1",
            "ESP_PPP_SIM_PPP_PEER_IP": "172.16.0.2",
            "ESP_PPP_SIM_NET": "none",
            "ESP_PPP_SIM_SECONDS": "42.5",
        }
        with mock.patch.dict(os.environ, env, clear=False):
            cfg = config.SimConfig()
        self.assertEqual(cfg.ssid, "lab-net")
        self.assertEqual(cfg.wifi_spec(), "ssid=lab-net,psk=secret")
        self.assertEqual(cfg.join_command(), 'AT+CWJAP="lab-net","secret"')
        self.assertEqual(cfg.station_ip, "10.9.0.15")
        self.assertEqual(cfg.gateway_ip, "10.9.0.1")
        self.assertEqual(cfg.ppp_device_ip, "172.16.0.1")
        self.assertEqual(cfg.ppp_peer_ip, "172.16.0.2")
        self.assertEqual(cfg.net, "none")
        self.assertEqual(cfg.max_seconds, 42.5)

    def test_comma_in_ssid_or_psk_is_rejected(self):
        cfg = config.SimConfig(ssid="bad,name")
        with self.assertRaises(ValueError):
            cfg.wifi_spec()
        cfg = config.SimConfig(ssid="ok", psk="bad,secret")
        with self.assertRaises(ValueError):
            cfg.wifi_spec()

    def test_host_ip_uses_override_or_detection(self):
        cfg = config.SimConfig(nat_host_ip="192.0.2.77")
        self.assertEqual(cfg.host_ip(), "192.0.2.77")
        with mock.patch.dict(os.environ, {"ESP_PPP_SIM_HOST_IP": ""},
                             clear=False):
            cfg = config.SimConfig(nat_host_ip="")
            with mock.patch.object(config, "detect_host_ip",
                                   return_value="192.0.2.88"):
                self.assertEqual(cfg.host_ip(), "192.0.2.88")
        with mock.patch.dict(os.environ,
                             {"ESP_PPP_SIM_HOST_IP": "192.0.2.99"},
                             clear=False):
            self.assertEqual(config.detect_host_ip(), "192.0.2.99")

    def test_board_build_dir_reads_board_txt(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            (root / "board.txt").write_text(
                "esp32s3_devkitc/esp32s3/procpu\n", encoding="utf-8")
            with mock.patch.dict(os.environ, {"BOARD": ""}, clear=False):
                result = config.board_build_dir(root)
        self.assertEqual(result, root / "build"
                         / "esp32s3_devkitc_esp32s3_procpu")


if __name__ == "__main__":
    unittest.main()
