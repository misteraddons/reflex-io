"""Resolve the shared firmware defaults and optional product version override."""

import re
from pathlib import Path


def resolve_version(header: Path, profile: Path | None = None) -> str:
    shared = header.read_text(encoding="utf-8")
    product = profile.read_text(encoding="utf-8") if profile else ""
    values = {}
    for part in ("MAJOR", "MINOR", "PATCH", "STRING"):
        name = "FIRMWARE_VERSION_" + part
        default = re.search(rf'^#ifndef\s+{name}\s*\n#define\s+{name}\s+([^\s]+)\s*$', shared, re.M)
        if not default:
            raise ValueError(f"missing shared default {name} in {header}")
        override = re.findall(rf'^\s*#define\s+PRODUCT_VERSION_{part}\s+([^\s]+)\s*$', product, re.M)
        if len(override) > 1:
            raise ValueError(f"multiple product version definitions for {part} in {profile}")
        values[part] = override[0] if override else default.group(1)
    if profile and any(re.search(rf'^\s*#define\s+PRODUCT_VERSION_{part}\b', product, re.M)
                       for part in ("MAJOR", "MINOR", "PATCH", "STRING")):
        if not all(re.search(rf'^\s*#define\s+PRODUCT_VERSION_{part}\b', product, re.M)
                   for part in ("MAJOR", "MINOR", "PATCH", "STRING")):
            raise ValueError(f"incomplete product version override in {profile}")
    if not all(re.fullmatch(r"\d+", values[p]) for p in ("MAJOR", "MINOR", "PATCH")):
        raise ValueError("firmware version components must be nonnegative integers")
    version = values["STRING"]
    if not re.fullmatch(r'"\d+\.\d+\.\d+"', version):
        raise ValueError("firmware version string must be quoted x.y.z")
    version = version[1:-1]
    if ".".join(values[p] for p in ("MAJOR", "MINOR", "PATCH")) != version:
        raise ValueError(f"firmware version triple disagrees with {version}")
    return version
