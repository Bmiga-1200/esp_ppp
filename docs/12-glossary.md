# Glossary

| Term | Meaning |
|---|---|
| Access point (AP) | Wi-Fi network provider the device joins as a station. |
| AT command port | Command interface exposed on the PPP UART before dial-up and after PPP teardown. |
| ATD / `ATD*99#` | Dial command that starts PPP and switches the UART to data mode. |
| AT+NETTEST | Bounded TCP connect probe over Wi-Fi, issued in command mode. |
| AT+CWJAP | Command that joins a Wi-Fi network with supplied or stored credentials. |
| Command mode | State in which the PPP UART accepts AT commands (also `COMMAND`). |
| Conntrack | NAT connection-tracking table (32 entries in this project); entries hold translation state until timeout. |
| Console UART | Board default log/console UART, separate from the PPP UART. |
| Data mode | State after dial in which the PPP driver owns the UART and all bytes are PPP payload (`DATA`). |
| Dev credentials | Development-only Wi-Fi SSID/PSK from Kconfig (`ESP_PPP_DEV_SSID`/`ESP_PPP_DEV_PSK`); seed RAM only and never persisted. |
| Devicetree (DT) | Hardware description compiled into the Zephyr image; the only source of UART selection, pins and LED polarity. |
| DHCPv4 | Protocol that assigns the device's Wi-Fi IPv4 address, gateway and lease lifetime. |
| DNS | Domain name resolution; not negotiated by this PPP implementation. |
| Duplicate join coalescing | Merging a repeated matching `AT+CWJAP` into the join already in progress with one eventual outcome. |
| esp32sim | Pinned test-only simulator that runs the built firmware with virtual board peripherals and Wi-Fi network. |
| Failed-join stage | Classification of a join failure: `timeout`, `assoc` or `dhcp`. |
| Flight / probe flight | Single-ownership state of a probe result: IDLE, RUNNING, DONE; busy while RUNNING or DONE. |
| FSM | Finite state machine; the pure modem state machine in `src/modem/modem_fsm.c`. |
| Gateway field | Third field of `AT+CWJAP?` reply: current Wi-Fi gateway or `0.0.0.0`. |
| HDLC-like framing | PPP over serial byte framing with escaping, ACCM and FCS handled by the PPP stack. |
| IPCP | PPP control protocol for IPv4 address negotiation; device serves fixed server/peer addresses. |
| LCP | PPP Link Control Protocol; establishes/maintains the link and carries Echo-Request/Reply. |
| LCP keepalive | Periodic Echo-Request exchange; peer-driven here (device answers only). |
| LED states | `AWAIT_CREDS`, `WIFI_READY`, `PPP_UP`, `PPP_LOST` mapped to blink patterns in `led_logic`. |
| lwIP peer | Host test helper in `tests/lwip-peer/` implementing a PPPoS client with lwIP for ping/TCP/UDP and link-loss scenarios. |
| NAT | Network Address Translation; here native Zephyr IPv4 NAT rewriting peer traffic to the Wi-Fi address. |
| native_sim | Zephyr POSIX-based simulator target (`native_sim/native/64`) used for unit and integration ztests. |
| netprobe | Module implementing `AT+NETTEST` and its probe thread. |
| NVS | Non-Volatile Storage backend for Zephyr Settings; holds credentials in plaintext. |
| PAP / CHAP | PPP authentication protocols; both unsupported/disabled. |
| Peer | External PPP client (for example another MCU) at `192.168.11.2`. |
| Plaintext at rest | Accepted storage of Wi-Fi credentials without encryption in NVS. |
| PPP | Point-to-Point Protocol; runs over the dedicated UART after dial. |
| PPPoS | PPP over serial (HDLC-like framing). |
| PSK | Pre-shared key (Wi-Fi passphrase); 8–63 characters, or empty for an open network. |
| Quiet boot join | Boot-time join from stored credentials with no unsolicited AT response. |
| Reclaim | Returning the UART from PPP to the application: stop RX, drain FIFO, reset app ring, reinstall callback. |
| Ring buffer | Fixed-size received-byte buffer between the UART ISR and the command thread (`ESP_PPP_AT_RX_BUF_LEN`). |
| Send filter | IPv4 packet-filter hook before TX; drops untranslated forwarded packets leaving PPP; ends with accept-all. |
| Settings | Zephyr Settings subsystem storing keys under subtree `esp_ppp/wifi`. |
| Station (STA) | Wi-Fi client role the device uses to join the access point. |
| Twister | Zephyr test runner used for unit and integration ztests. |
| UP build | Single-CPU build; SMP builds are rejected because the dial path relies on scheduler locking. |
| Ztest | Zephyr unit-test framework used by `tests/unit/` and `tests/integration/`. |
