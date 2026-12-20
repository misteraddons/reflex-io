"""The Modern2USB update-signature switch, read from the firmware's own policy header.

The firmware decides with ADAPT_MODERN2USB_UPDATE_SIGNATURES in
firmware/core/modern2usb_update_policy.h; the tools read the same default so a
package they prepare matches what the images accept. Off (owner, 2026-11-15):
an update is the plain build output (the RP2040 updater BIN, the ESP32 app BIN)
with no signature trailer.
"""

from __future__ import annotations

import pathlib
import re

POLICY_HEADER = (
    pathlib.Path(__file__).resolve().parents[1]
    / "firmware"
    / "core"
    / "modern2usb_update_policy.h"
)
SIGNATURE_SIZE = 256
SIGNATURE_TRAILER_SIZE = SIGNATURE_SIZE + 4
_SWITCH = re.compile(
    r"^#define\s+ADAPT_MODERN2USB_UPDATE_SIGNATURES\s+([01])\s*$", re.M
)


def signatures_required(header: pathlib.Path = POLICY_HEADER) -> bool:
    """True when the firmware built from this tree requires signed packages."""
    match = _SWITCH.search(header.read_text(encoding="utf-8"))
    if match is None:
        raise ValueError(f"ADAPT_MODERN2USB_UPDATE_SIGNATURES not found in {header}")
    return match[1] == "1"


def looks_signed(package: bytes) -> bool:
    """True when a package ends in the RSA-2048 signature-length trailer."""
    return (
        len(package) > SIGNATURE_TRAILER_SIZE
        and int.from_bytes(package[-4:], "little") == SIGNATURE_SIZE
    )


def payload(package: bytes, required: bool | None = None) -> bytes:
    """The image a package carries under the switch: minus the trailer when signed."""
    if required is None:
        required = signatures_required()
    if not required:
        if looks_signed(package):
            raise ValueError(
                "update signatures are off (firmware/core/modern2usb_update_policy.h): "
                "use the plain updater BIN, not a signed package"
            )
        return package
    if not looks_signed(package):
        raise ValueError("signed package trailer is missing or invalid")
    return package[:-SIGNATURE_TRAILER_SIZE]
