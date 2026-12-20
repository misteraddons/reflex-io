# Reflex ESP32 Bluetooth Host

This is the controller-only ESP32 build for Modern2USB's in-house Bluetooth host.
It shares the production SPI bridge and protocol definitions, but it does not
link or initialize Bluedroid.

Current scope:

- ESP32 VHCI/H4 controller transport and command queue
- Classic Bluetooth inquiry, connection, PIN, SSP, and link-key exchange
- eight MRU link-key reservations persisted in NVS
- five Classic ACL plus five BLE controller connections configured in the
  controller
- the same RP2040 SPI pairing/forget controls as the production bridge

ACL packets are received and counted, but the reusable Reflex
L2CAP/SDP/HIDP/ATT layer is not connected to this transport yet. Consequently
this image is a host-stack development target, not the current controller-input
firmware. The Bluedroid build in `../bluedroid` remains the Modern2USB
hardware-test fallback until the shared upper layers publish neutral frames.

Build from this directory:

```powershell
pio run -e esp32-wroom-32d-reflex
```

## Self-hosted Adapt portal

The shared portal implementation bundles `web/Adapt.html`, `reflex.css`, and
`adapt.css` into one deterministic gzip asset. Normal access is through the
user's saved 2.4 GHz home network, not a permanent device access point.

First setup, or an explicit **Change Wi-Fi** action, starts a temporary WPA2
setup network:

- SSID: `Adapt-Modern2USB-XXXX` (fresh random session suffix)
- Password: fresh random value shown on the OLED's Web Config screen or
  retrieved locally with RP2040 serial command `ESP32 PORTAL CREDENTIALS`
- Setup URL: `http://10.77.0.1/`

The setup network runs captive DNS so any ordinary hostname resolves to
`10.77.0.1`. The captive page asynchronously scans for nearby 2.4 GHz
networks, lists signal and security details, and retains an **Other or hidden
network** fallback. Enterprise, WEP, and legacy WPA-only networks are marked
unsupported. The ESP32 tests the selected credentials in AP+station mode,
requires a continuously valid DHCP lease through the five-second handoff
window, switches fully to station mode, rechecks the lease, and only then
commits them to NVS. The page prevents overlapping scans and connection
attempts, waits for that final commit before reporting success, and reports
bounded driver failure details for missing networks, incompatible security,
authentication, association, and signal loss. A drop or failed handoff resets
the stability timer or leaves the setup network running and preserves the
previously saved network.
The setup page receives an independent random `HttpOnly`/`SameSite=Strict`
cookie, so another browser origin cannot submit replacement credentials.
After success, the temporary AP and captive DNS stop and the session moves to
the home-network address.

Saved credentials reconnect automatically at boot and after link loss.
**System Settings > Web Config** or local USB management command
`ESP32 WIFI START` then authorizes the HTTP server for 15 minutes and shows its
LAN IPv4 address on the OLED and CDC status. It also shows a fresh four-hex
session code. The station root accepts that code, issues a random 128-bit
`HttpOnly`/`SameSite=Strict` cookie, and requires the cookie for Adapt, report,
updater, and Wi-Fi API routes. Five bad code attempts lock that session; Stop
and restart Web Config to obtain a new code. **Stop Web** /
`ESP32 WIFI STOP` closes the HTTP server without disconnecting the station, so
later sessions do not require joining a device AP. A normal LAN Web Config
session may remain active with already-connected Bluetooth input controllers,
and RF coexistence prefers Bluetooth. Starting pairing/scanning or DS3
pairing, or entering Bluetooth output, blocks or closes HTTP. First setup and
explicit Change Wi-Fi are stricter: their temporary AP requires all Bluetooth
input/output activity to be idle.

**Forget Wi-Fi** / `ESP32 WIFI FORGET` erases only the saved home-network
record. It does not clear Bluetooth bonds. Factory Reset explicitly clears
both stores. A deleted NVS entry keeps its bytes in flash, so the forget then
rewrites the NVS partition with every other entry and without the record or the
Wi-Fi driver's `nvs.net80211` (`main/adapt_nvs_scrub.h`). The independent setup SSID suffix and password change with each
setup session, preventing clients from reusing expired WPA or DHCP state.
Setup uses 20 MHz bandwidth and Wi-Fi-preferred coexistence. Normal station
operation uses Bluetooth-preferred coexistence so an established controller
link takes priority while Web Config is open.

The browser uses HTTP feature-report endpoints instead of WebHID. Requests are
carried over the 156-byte full-duplex SPI transaction and dispatched
by the RP2040 through the same `webhid_get_report()` and
`webhid_set_report()` handlers as USB WebHID. Controller frames retain their
normal wire size; the page request temporarily overlays the ESP32 pad payload
and the response uses the unused RP2040-to-ESP32 tail. During that report RPC,
the RP2040 briefly holds the previous Bluetooth sample until the next normal
pad frame rather than treating the controller as disconnected. Hardware
coexistence and added-latency measurements remain required.

Production `blueretro` compiles this portal into the normal
BlueRetro image. The custom host target in this directory still starts Web
Config by default for development. The explicit legacy Bluedroid comparison
target is:

```powershell
pio run -d ../bluedroid -e esp32-wroom-32d-portal
```

The normal legacy `esp32-wroom-32d` target does not enable Wi-Fi or the portal.

This remains a development management path. Home credentials are stored in
ESP32 NVS without NVS encryption, the authorized page uses HTTP rather than
TLS, and RP2040 update packages require the trusted RSA-2048/SHA-256 package
format. The per-session code/cookie,
physical authorization, exclusive setup/pairing/output gates, and 15-minute
server lifetime reduce exposure but do not prevent a LAN observer from reading
HTTP traffic. Complete home-router/captive-portal testing, Bluetooth/Wi-Fi
coexistence and latency measurement, updater power-loss/soak testing, and
automatic rollback before treating network firmware
installation as production-safe.

The generated `sdkconfig` must contain:

```text
# CONFIG_BT_BLUEDROID_ENABLED is not set
CONFIG_BT_CONTROLLER_ONLY=y
CONFIG_BTDM_CTRL_BLE_MAX_CONN=5
CONFIG_BTDM_CTRL_BR_EDR_MAX_ACL_CONN=5
```
