#!/usr/bin/env python3
"""Validate production BlueRetro ESP32 artifacts and flash-size headroom."""

from __future__ import annotations

import argparse
import csv
from dataclasses import dataclass
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
DEFAULT_PROJECT = ROOT / "firmware/targets/modern2usb/esp32/blueretro"
DEFAULT_BUILD_DIR = (
    DEFAULT_PROJECT / ".pio" / "build" / "esp32-wroom-32d-blueretro"
)
DEFAULT_PARTITIONS = DEFAULT_PROJECT / "partitions.csv"

FLASH_SIZE = 0x400000
PARTITION_TABLE_OFFSET = 0x8000
PARTITION_TABLE_LIMIT = 0x1000
BOOTLOADER_OFFSET = 0x1000
APP_OFFSET = 0x10000
APP_SLOT_SIZE = 0x180000
APP_SAFETY_MARGIN = 0x10000
MAX_FIRMWARE_IMAGE = APP_SLOT_SIZE - APP_SAFETY_MARGIN
MIN_FIRMWARE_IMAGE = 0x100000
ROLLBACK_CONFIG_DEFINE = "#define CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE 1"
BOOTLOADER_WDT_CONFIG_PREFIX = "#define CONFIG_BOOTLOADER_WDT_TIME_MS "
MINIMUM_BOOTLOADER_WDT_MS = 30000
# A hung watched task must reset the ESP32 (review D2-09). A cached
# sdkconfig keeps an earlier "not set", so check what the build generated.
TASK_WDT_PANIC_DEFINE = "#define CONFIG_ESP_TASK_WDT_PANIC 1"


class VerificationError(RuntimeError):
    pass


@dataclass(frozen=True)
class Partition:
    name: str
    offset: int
    size: int

    @property
    def end(self) -> int:
        return self.offset + self.size


def parse_integer(value: str) -> int:
    return int(value.strip(), 0)


def read_partitions(path: Path) -> dict[str, Partition]:
    partitions: dict[str, Partition] = {}
    with path.open("r", encoding="utf-8", newline="") as source:
        rows = csv.reader(
            line for line in source
            if line.strip() and not line.lstrip().startswith("#")
        )
        for row in rows:
            if len(row) < 5:
                raise VerificationError(f"malformed partition row: {row!r}")
            name = row[0].strip()
            if not name:
                raise VerificationError("partition name is empty")
            if name in partitions:
                raise VerificationError(f"duplicate partition: {name}")
            partitions[name] = Partition(
                name=name,
                offset=parse_integer(row[3]),
                size=parse_integer(row[4]),
            )
    return partitions


def validate_partition_layout(partitions: dict[str, Partition]) -> None:
    expected = {
        "nvs": (0x9000, 0x4000),
        "otadata": (0xD000, 0x2000),
        "phy_init": (0xF000, 0x1000),
        "ota_0": (0x10000, APP_SLOT_SIZE),
        "ota_1": (0x190000, APP_SLOT_SIZE),
        "storage": (0x310000, 0xF0000),
    }
    if set(partitions) != set(expected):
        missing = sorted(set(expected) - set(partitions))
        extra = sorted(set(partitions) - set(expected))
        raise VerificationError(
            f"partition set changed; missing={missing} extra={extra}"
        )
    for name, (offset, size) in expected.items():
        got = partitions[name]
        if (got.offset, got.size) != (offset, size):
            raise VerificationError(
                f"{name} is 0x{got.offset:X}+0x{got.size:X}; "
                f"expected 0x{offset:X}+0x{size:X}"
            )

    ordered = sorted(partitions.values(), key=lambda part: part.offset)
    for previous, current in zip(ordered, ordered[1:]):
        if previous.end > current.offset:
            raise VerificationError(
                f"partitions overlap: {previous.name} and {current.name}"
            )
    if ordered[-1].end > FLASH_SIZE:
        raise VerificationError(
            f"partition layout ends at 0x{ordered[-1].end:X}, "
            f"past 0x{FLASH_SIZE:X}"
        )


def require_artifact(path: Path) -> int:
    if not path.is_file():
        raise VerificationError(f"missing artifact: {path}")
    size = path.stat().st_size
    if size <= 0:
        raise VerificationError(f"empty artifact: {path}")
    return size


def validate_generated_rollback_configs(build_dir: Path) -> None:
    configs = {
        "application": build_dir / "config" / "sdkconfig.h",
        "bootloader": build_dir / "bootloader" / "config" / "sdkconfig.h",
    }
    for role, path in configs.items():
        if not path.is_file():
            raise VerificationError(
                f"missing generated {role} config: {path}"
            )
        lines = {
            line.strip()
            for line in path.read_text(encoding="utf-8").splitlines()
        }
        if ROLLBACK_CONFIG_DEFINE not in lines:
            raise VerificationError(
                f"generated {role} config does not enable ESP32 app rollback"
            )
        watchdog_line = next(
            (
                line
                for line in lines
                if line.startswith(BOOTLOADER_WDT_CONFIG_PREFIX)
            ),
            None,
        )
        if watchdog_line is None:
            raise VerificationError(
                f"generated {role} config does not set the bootloader watchdog"
            )
        try:
            watchdog_ms = int(
                watchdog_line[len(BOOTLOADER_WDT_CONFIG_PREFIX):]
            )
        except ValueError as error:
            raise VerificationError(
                f"generated {role} config has an invalid bootloader watchdog"
            ) from error
        if watchdog_ms < MINIMUM_BOOTLOADER_WDT_MS:
            raise VerificationError(
                f"generated {role} bootloader watchdog is {watchdog_ms} ms; "
                f"minimum is {MINIMUM_BOOTLOADER_WDT_MS} ms for first OTA boot"
            )
        if role == "application" and TASK_WDT_PANIC_DEFINE not in lines:
            raise VerificationError(
                "generated application config does not make the task "
                "watchdog panic; regenerate the cached sdkconfig"
            )


def validate_artifacts(
    build_dir: Path, partitions: dict[str, Partition], *, check_generated_configs: bool = True
) -> dict[str, int]:
    sizes = {
        name: require_artifact(build_dir / name)
        for name in (
            "bootloader.bin",
            "partitions.bin",
            "ota_data_initial.bin",
            "firmware.bin",
        )
    }
    if BOOTLOADER_OFFSET + sizes["bootloader.bin"] > PARTITION_TABLE_OFFSET:
        raise VerificationError("bootloader overlaps the partition table")
    if sizes["partitions.bin"] > PARTITION_TABLE_LIMIT:
        raise VerificationError("partition-table binary exceeds 4 KiB")
    if sizes["ota_data_initial.bin"] > partitions["otadata"].size:
        raise VerificationError("initial OTA data exceeds its partition")

    firmware_size = sizes["firmware.bin"]
    if firmware_size < MIN_FIRMWARE_IMAGE:
        raise VerificationError(
            f"firmware image is unexpectedly small: {firmware_size} bytes"
        )
    if firmware_size > MAX_FIRMWARE_IMAGE:
        raise VerificationError(
            f"firmware image is {firmware_size} bytes; maximum is "
            f"{MAX_FIRMWARE_IMAGE} bytes to retain "
            f"{APP_SAFETY_MARGIN} bytes of OTA-slot headroom"
        )
    if APP_OFFSET + firmware_size > partitions["ota_0"].end:
        raise VerificationError("firmware image exceeds ota_0")
    if check_generated_configs:
        validate_generated_rollback_configs(build_dir)
    return sizes


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument(
        "--build-dir", type=Path, default=DEFAULT_BUILD_DIR,
        help="PlatformIO environment build directory")
    parser.add_argument(
        "--partitions", type=Path, default=DEFAULT_PARTITIONS,
        help="ESP-IDF CSV partition table")
    args = parser.parse_args()

    try:
        partitions = read_partitions(args.partitions)
        validate_partition_layout(partitions)
        sizes = validate_artifacts(args.build_dir, partitions)
    except (OSError, ValueError, VerificationError) as exc:
        print(f"FAIL: {exc}")
        return 1

    firmware = sizes["firmware.bin"]
    print(
        "OK: production BlueRetro ESP32 artifacts verified; "
        f"firmware={firmware} bytes, "
        f"headroom={APP_SLOT_SIZE - firmware} bytes"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
