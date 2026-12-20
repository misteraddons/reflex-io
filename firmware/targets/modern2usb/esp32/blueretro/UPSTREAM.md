# BlueRetro integration

This directory vendors the complete BlueRetro Bluetooth host and controller
decoder stack behind Reflex Adapt's existing RP2040-to-ESP32 SPI neutral-frame
bridge.

- Upstream: https://github.com/darthcloud/BlueRetro
- Pinned commit: `e1a9831a875f5313a923160a1379a7ebbfaa2b11`
- Upstream state: archived 2025-12-14
- License: Apache-2.0; see `LICENSE`

Bridge changes are guarded by `ADAPT_BLUERETRO_BRIDGE`. They publish decoded
inputs, bonds, feedback, pairing state, and the ESP32 Classic Bluetooth address
through the unchanged bridge protocol. Parser, BLE and transport hardening also
changed files, without that guard. No BlueRetro wired-output backend is started
because the RP2040 owns all USB and controller output modes.

Build with:

```text
pio run -d firmware/targets/modern2usb/esp32/blueretro -e esp32-wroom-32d-blueretro
```

## Changes from upstream

MiSTer Addons changed this BlueRetro source for Reflex Modern2USB. The lists
below come from comparing every file's Git blob hash with the pinned commit.
A file not listed here matches upstream, apart from line endings.

Each changed file carries this notice on its first line:

```text
Changed by MiSTer Addons from upstream BlueRetro; see UPSTREAM.md.
```

The C files take it on the existing opening comment line, so no line moves
and `__LINE__` values and compiled objects stay the same. Keep the list and
the notices in step: `host_tests/test_esp32_blueretro_artifact.py` checks them.

### Files changed from upstream

- `CMakeLists.txt`
- `main/CMakeLists.txt`
- `main/adapter/adapter.c`
- `main/adapter/adapter.h`
- `main/adapter/hid_parser.c`
- `main/adapter/wireless/ps.c`
- `main/adapter/wireless/ps3.c`
- `main/adapter/wireless/wii.c`
- `main/bluetooth/att.c`
- `main/bluetooth/att_cfg.c`
- `main/bluetooth/att_hid.c`
- `main/bluetooth/hci.c`
- `main/bluetooth/hci.h`
- `main/bluetooth/hidp/generic.c`
- `main/bluetooth/hidp/hidp.c`
- `main/bluetooth/hidp/ps.c`
- `main/bluetooth/hidp/ps.h`
- `main/bluetooth/hidp/ps3.c`
- `main/bluetooth/hidp/sw.c`
- `main/bluetooth/hidp/sw2.c`
- `main/bluetooth/hidp/wii.c`
- `main/bluetooth/host.c`
- `main/bluetooth/host.h`
- `main/bluetooth/l2cap.c`
- `main/bluetooth/l2cap.h`
- `main/bluetooth/sdp.c`
- `main/bluetooth/sdp.h`
- `main/bluetooth/smp.c`
- `main/system/fs.c`
- `main/system/manager.c`
- `main/system/startup.c`
- `partitions.csv`
- `sdkconfig.defaults`

### Files added here

- `UPSTREAM.md`, `platformio.ini` and `uv_environment.py`
- `main/adapt/` and `main/bluetooth/adapt_le_advertisement.h`
- `components/queue_bss/liblfds/`, a Git submodule upstream, copied here as
  files without changes from `darthcloud/liblfds7.1.1` at `da3494fe`. See
  `third_party/licenses/liblfds-license-statement.md`.

### Upstream files left out

`.github/`, `.vscode/`, `configs/`, `static/`, `tests/`, `tools/`, `.gitignore`,
`.gitmodules`, `README.md`, `pytest.ini` and `main/main.c`. The firmware entry
point is `../bluedroid/main/sketch.cpp`.
