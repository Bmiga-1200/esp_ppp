# esp_ppp *Zephyr Port*

ESP32 firmware that turns an ESP32S3 into a WiFi-to-PPP gateway: it joins a
WiFi network as a station and offers that connection to another MCU as a
standard PPP server over UART, NAT'ing the MCU's traffic onto the WiFi link.

This can be used to provide WiFi capabilities to the MiSTle FPGA Companion
via USB through a ESP32.

## Build

### 1. Install Zephyr

### 2. Configure

* From this project's directory set WiFi SSID/password under inside prj.local.conf
```fish
set -gx ZEPHYR_SDK_INSTALL_DIR $PWD/zephyr/sdk/zephyr-sdk-1.0.1
set -gx ZEPHYR_BASE $PWD/zephyr/zephyr
```

### 3. Build

```fish
west build -p always -b (string trim < board.txt) . -- -DEXTRA_CONF_FILE=prj.local.conf
```


## Wiring

*Note* Refer to the boards/esp32s3_devkitc_procpu.overlay for pin assignment

Connect the ESP32's PPP UART to the peer MCU (cross TX/RX, common ground):

| ESP32 | Peer MCU |
|-------|----------|
| TX    | RX       |
| RX    | TX       |
| GND   | GND      |


## Status LED

An LED on `GPIO10` (active low) reflects WiFi/PPP connection state:

| State                                         | LED behavior            |
|------------------------------------------------|--------------------------|
| Waiting for credentials input / connect retries exhausted | Fast blink (100 ms) |
| WiFi connected, waiting for PPP client to dial in | Slow blink (500 ms)  |
| PPP client connected (`IP_EVENT_PPP_GOT_IP`)  | Solid on                |
| PPP link lost (`IP_EVENT_PPP_LOST_IP`)        | Back to slow blink       |

## Peer MCU configuration

The ESP32 acts as PPP server with a fixed address scheme:

- Server (ESP32) address: `192.168.11.1`
- Client (peer MCU) address: `192.168.11.2`
- No PPP authentication (no PAP/CHAP)

Configure the peer's PPP client to use those addresses (or accept them via
IPCP negotiation) and route default traffic over the PPP link. The ESP32
does not negotiate a DNS server address, so the peer should use a fixed
public resolver (e.g. `8.8.8.8`) or IP literals.

`app_main.c`'s `eppp_listen()` call blocks until the peer dials in, then
enables NAPT on the PPP netif so all of the peer's traffic is translated
onto the WiFi connection.

## Testing with a Linux PC

You don't need real peer-MCU firmware to try this out — a Linux PC can act
as the PPP client itself, using the standard `pppd` daemon over a serial
link.

### 1. Connect the PC to the ESP32's PPP UART

If the PPP UART is still on its default pins/port (UART0, GPIO1/3), it's
the same port as the board's built-in USB-serial adapter — just plug the
ESP32 into the PC and note the device node (typically `/dev/ttyUSB0` or
`/dev/ttyACM0`). In that case, first move the ESP-IDF console off UART0
(`idf.py menuconfig` -> Component config -> ESP System Settings -> Channel
for console output), otherwise log messages will corrupt the PPP stream.

Alternatively, configure the PPP link on a separate UART (e.g. GPIO17/18)
and wire that to a separate 3.3V USB-to-TTL adapter (cross TX/RX, common
ground) as described under [Wiring](#wiring) — this keeps the console
available on the original port for debugging.

### 2. Install pppd

```
sudo apt install ppp
```

Add your user to the dialout group (for /dev/ttyACM0 access) and the dip group (for dial-up/PPP access):

```
sudo usermod -aG dialout,dip $USER
```

### 3. Flash and start the ESP32, then dial in from the PC

Flash and reset the ESP32 as usual (see [Build](#build) above) and wait
for WiFi to connect; `idf.py monitor` (if the console is still reachable)
should print `waiting for PPP client on UART...`.

Then, on the PC, bring up `pppd` as the client, using the fixed address
scheme the firmware expects:

```
pppd /dev/ttyACM0 115200 192.168.11.2:192.168.11.1 noauth local nodetach debug nocrtscts
```

- Replace `/dev/ttyUSB0` and `115200` with your actual device node and the
  configured baudrate.
- `192.168.11.2:192.168.11.1` fixes the PC's own PPP address and the
  ESP32's address, matching what the firmware hard-codes.
- `local` tells `pppd` to ignore modem control lines, since this is a
  direct wired link, not a modem.
- `nodetach debug` keep `pppd` in the foreground and log the negotiation;
  drop them for normal use.

A `ppp0` interface should come up on the PC once negotiation succeeds, and
the ESP32 should log `PPP client connected, NAT to WiFi enabled`.

### 4. Verify the link and the NAT gateway

Check the link itself:

```
ping 192.168.11.1
```

Check that NAT onto the WiFi network works, without disturbing the PC's
own default route:

```
sudo ip route add 8.8.8.8 via 192.168.11.1 dev ppp0
ping 8.8.8.8
```

To instead route *all* of the PC's traffic through the ESP32 (fully
exercising it as an internet gateway), add `defaultroute` to the `pppd`
command line in step 3.

### 5. Tear down

```
sudo kill %pppd   # or Ctrl+C the foreground pppd
```
