# Reflex Adapt

Unified firmware repository for the Reflex Adapt family (**Adapt Classic**,
**Adapt Modern**, and **Adapt JVS**). All supported input and output modes
share one codebase, so changing controllers or hosts does not need a reflash.

- **Firmware:** the [Releases](https://github.com/misteraddons/reflex-io/releases)
  page holds each tested release package.
- **Setup and manuals:** [docs.misteraddons.com](https://docs.misteraddons.com/products/reflex-adapt/).
- **MiSTer:** [`reflex_adapt_manager.sh`](tools/release_assets/adapt-manager/mister/Scripts/Reflex_Adapt/reflex_adapt_manager.sh)
  installs firmware, rollbacks and mappings.
- **Browser tool:** [`web/Adapt.html`](web/Adapt.html) changes settings, remaps
  buttons and updates firmware.
- **Adding a controller:** [ADDING_CONTROLLERS.md](ADDING_CONTROLLERS.md) shows
  how to map, share or report a USB controller on Adapt Modern.
- **Hardware:** [Reflex Adapt](https://misteraddons.com/collections/kits/products/reflex-adapt)
  and [HDMI controller adapters](https://misteraddons.com/products/hdmi-controller-adapters).
- **Reflex Adapt V1:** the original firmware is in
  [Reflex-Adapt-Legacy](https://github.com/misteraddons/Reflex-Adapt-Legacy).

## About this repository

Each release publishes the source of its tested RP2040 firmware alongside the
MiSTer and browser tools. The ESP32 firmware of Adapt Modern is closed source
and comes ready to use with each release. Development happens in a private repository, so this one has
one commit for each release.

## Building

You need [PlatformIO](https://platformio.org/) and Git.

**Adapt Classic (`classic2usb`):**
```bash
pio run -e classic2usb
```
Output: `.pio/build/classic2usb/firmware.uf2`.

**Adapt JVS (`jvsio2usb`, Host mode: Cabinet → USB):**
```bash
pio run -e jvsio2usb
```
Output: `.pio/build/jvsio2usb/firmware.uf2`.

**Adapt Modern (`modern2usb`, RP2040):**
```bash
pio run -e modern2usb
```
Outputs: `.pio/build/modern2usb/firmware.bin` (RP2040 updater) and
`.pio/build/modern2usb/firmware.uf2` (RP2040 BOOTSEL recovery). For the ESP32,
use the `ESP32.bin` from the matching
[release](https://github.com/misteraddons/reflex-io/releases). A build embeds
its own date and time, so it won't match a released binary byte for byte.

## License

GPL-3.0-or-later: see [LICENSE](LICENSE). Third-party notices are in
[NOTICE.md](NOTICE.md), with license copies in
[third_party/licenses](third_party/licenses).
