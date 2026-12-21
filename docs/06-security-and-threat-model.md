# Security and Threat Model

## 1. Purpose and security objectives

This document states the assets, trust boundaries, threats and accepted
residual risks for `esp_ppp`. The security posture is deliberately simple: the
device is a locally administered gateway whose UART-side interfaces are trusted
because access requires physical access.

Security objectives:

| ID | Objective |
|---|---|
| SO-1 | Wi-Fi credentials are never disclosed through logs, test transcripts or default configuration. |
| SO-2 | Malformed or invalid credentials cannot bypass the credential validation rules through stored settings. |
| SO-3 | The device does not expose services on the Wi-Fi network beyond outbound connections it initiates (DHCP, TCP probe, and traffic forwarded for the PPP peer). |
| SO-4 | Untranslated or non-forwardable peer traffic cannot loop back to the peer. |
| SO-5 | The firmware depends only on pinned, reviewable upstream sources. |

## 2. Assets

| Asset | Location | Sensitivity |
|---|---|---|
| Wi-Fi SSID and PSK | RAM snapshot; Settings/NVS `esp_ppp/wifi/*` in plaintext; dev credentials in Kconfig | Secret (PSK), private (SSID) |
| PPP session traffic | `uart1` in data mode | Depends on upper-layer protocols; not encrypted by the device |
| Availability of the gateway | Firmware runtime | Integrity / availability |
| Reachable networks | Device can initiate TCP connects and forward peer traffic | Network resource |
| Firmware image and toolchain | Source repository, pinned Zephyr, SDK, submodules | Integrity |
| Stored credentials on flash | NVS partition | Physical access required to read |

## 3. Trust boundaries and assumptions

| Boundary | Trust | Notes |
|---|---|---|
| PPP UART (`uart1`) | Trusted physical interface | AT commands, credential replacement, dial and TCP probe are available to anyone with UART access. This is the primary trust assumption. |
| Console UART | Trusted operator | Logs only; never exposes the command port or secrets. |
| Wi-Fi network | Untrusted | Provides DHCP and upstream routing; reply packets are processed by the network stack and NAT. |
| Storage (NVS) | Device-local | Plaintext credentials are accepted; an attacker with flash read access can recover the PSK. |
| Host/toolchain | Trusted | Pinned upstream revisions; tests never run privileged commands. |
| Peer device | Trusted peer | No PPP authentication: any device that can drive the UART can use the gateway. |

## 4. Threat analysis

| ID | Threat / scenario | Impact | Control | Residual risk |
|---|---|---|---|---|
| TH-01 | Anyone with physical access to `uart1` issues `AT+CWJAP` and replaces stored credentials or joins another network. | Device connects to attacker-chosen network; peer traffic exposed to it. | None by design: unauthenticated trusted physical interface. | Accepted; physical security of the device is the control. |
| TH-02 | Anyone with `uart1` access uses `AT+NETTEST="&lt;ip&gt;",<port>` to make arbitrary TCP connect attempts from the device to hosts reachable from the Wi-Fi network. | Reconnaissance/SSRF-style probing from the device. | Command is always compiled and unrestricted; probing is bounded (3 s, one at a time) and cannot touch PPP/NAT. | Accepted by design; documented in the interface specification. |
| TH-03 | Credential compromise through logs, transcripts or committed defaults. | PSK disclosure. | SSID may be logged; PSK never logged; test transcripts redact secrets; tracked `prj.local.conf` must have an empty PSK; `make lint` checks log calls for credential identifiers; failure logs include only SSID and error code. | Accepted; SSID is not secret. |
| TH-04 | Malformed credential in NVS bypasses command validation or is partly written. | Wrong network, unexpected open network, or corrupt state. | Single validation function used for command and stored credentials; load rejects invalid pairs and clears snapshot; partial save rolls back to the previous pair; PSK zeroization on suspend/failure; 64-hex PSK rejected and documented. | Accepted; NVS is plaintext. |
| TH-05 | Open-network join inherits a previously stored PSK or drops pending-store intent. | Credential misuse / wrong network join. | Parser rejects PSK with empty SSID; open network request uses an empty PSK explicitly and does not reuse stored PSK; coalesced duplicate join preserves pending-store intent. | Covered by unit/integration tests. |
| TH-06 | Peer or attacker on the UART dials with no authentication (no PAP/CHAP). | Any UART device obtains internet access through the gateway. | No authentication by design (pinned stack lacks verifier; UART is a trusted physical interface); authentication is the physical interface. | Accepted. |
| TH-07 | Triangular/loop traffic from a peer floods the Wi-Fi network or the peer itself through untranslated forwarding. | Bandwidth/loop; packets sent back out PPP. | IPv4 send filter drops untranslated forwarded packets leaving PPP; explicit accept-all terminator; NAT only translates TCP/UDP/ICMP; path covers GRE and full-pool cases; covered by `nat_route` tests. | Accepted; exceptions are dropped rather than forwarded. |
| TH-08 | Conntrack pool exhaustion by many concurrent flows. | New flows fail until entries expire (up to 60 s for replied entries; 5 s for unreplied). | Pool sized at 32 with headroom over the observed peak of 11; no public clear API; FIN/RST do not release entries. | Accepted; do not patch the stack or touch private tables. |
| TH-09 | Peer route persistence after teardown or failed install. | Stale `/32` route retained on the PPP interface. | Route reused for the same peer address on the next dial; no public delete API; no traffic impact when the interface is down. | Accepted. |
| TH-10 | Untrusted Wi-Fi reply traffic reaches parser/NAT logic. | Memory safety or logic bugs in application code. | Zephyr network stack handles untrusted packets; application parser has deterministic malformed-input tests; application code avoids parsing raw Wi-Fi frames; stack limits and bounds-checked copies. | Accepted; residual risk is in upstream stack. |
| TH-11 | Credential leak through `ps`-visible command lines or generated artifacts. | PSK exposure on host. | Hardware runner reads PSK from CLI arguments by design (owner runs locally); test logs redact PSK and acceptance runs store redacted transcripts under `zephyr/tmp/`; firmware never echoes PSK in logs. | Accepted with owner responsibility for host shell history. |
| TH-12 | Supply-chain or unpinned dependency compromise. | Malicious code in build. | Zephyr, SDK, west and modules pinned in `scripts/pins.env`; test-only lwIP and esp32sim are pinned Git submodules with revision checks in setup/doctor; no new dependencies without owner approval. | Accepted; verification is revision checking, not signature verification. |
| TH-13 | Test tooling executed with elevated privileges or host network changes. | Host compromise. | Tests and make targets never invoke `sudo`, `pppd`, TAP or host routes; `make deps` only prints install instructions; owner-run targets are separated. | Accepted. |
| TH-14 | Session traffic is not encrypted by the device. | Confidentiality depends on peer/upper layers. | Out of scope: the device provides PPP framing and NAT; it is not a VPN. | Accepted. |

## 5. Security requirements

| ID | Requirement | Verification |
|---|---|---|
| SEC-01 | Credentials shall never be logged, echoed in logs or committed in defaults; credential logging calls are forbidden by lint. | `make lint`, HS |
| SEC-02 | One validation rule set shall apply to command-supplied and stored credentials; invalid stored pairs shall be rejected on load. | UT, IT |
| SEC-03 | Password buffers shall be zeroed when released or on failure paths; SSID/PSK arguments shall be copied into module-owned buffers before asynchronous use. | IT, code inspection |
| SEC-04 | Open-network joins shall not inherit a stored PSK and an empty SSID with a non-empty PSK shall be rejected. | UT, IT |
| SEC-05 | Untranslated forwarded IPv4 packets leaving PPP shall be dropped. | UT, IT |
| SEC-06 | Test transcripts and acceptance logs shall redact the PSK. | HS |
| SEC-07 | Automated tests and make targets shall not require elevated privileges, `pppd`, TAP interfaces or host routes. | HS, INS (`make lint`, inspection) |
| SEC-08 | Tracked configuration shall not contain a non-empty PSK. | HS (`make lint`) |

## 6. Accepted residual risks

The following risks are accepted by design and documented rather than
mitigated further:

- The AT command port is unauthenticated and reachable by any device with
  physical access to `uart1`.
- `AT+NETTEST` is always compiled and can attempt TCP connects to any host and
  port reachable from the device.
- Wi-Fi credentials are stored in plaintext in NVS.
- PPP has no PAP/CHAP authentication.
- DNS is not negotiated; the peer must use a fixed resolver.
- The device does not originate LCP keepalives; a silently dead peer leaves it
  in data mode until a peer Terminate-Request or power-cycle.
- The NAT implementation in the pinned Zephyr tree is experimental and has no
  public API to free conntrack entries or delete the peer `/32` route.
