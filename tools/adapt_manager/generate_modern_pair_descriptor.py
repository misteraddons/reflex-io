#!/usr/bin/env python3
"""Generate a separate Manager descriptor for a verified Modern2USB pair or .zip bundle."""
import argparse
import hashlib
import json
from pathlib import Path
import sys
import tempfile

from reflex_adapt_manager import (
    extract_modern_pair_zip,
    find_modern_pair_manifest,
    safe_artifact_filename,
    validate_modern_descriptor,
    verify_modern_pair,
)


def descriptor(directory: Path, tag: str, *, bundle: Path | None = None) -> dict:
    if bundle is not None:
        name = safe_artifact_filename(bundle.name)
        data = bundle.read_bytes()
        with tempfile.TemporaryDirectory(prefix="modern-bundle-") as temp:
            extract_modern_pair_zip(data, Path(temp))
            pair = verify_modern_pair(Path(temp))
        assets = {
            "bundle": {
                "filename": name,
                "bytes": len(data),
                "sha256": hashlib.sha256(data).hexdigest(),
                "url": f"https://github.com/misteraddons/reflex-io/releases/download/{tag}/{name}",
            }
        }
        value = {"schema": 1, "product": "MODERN2USB", "tag": tag,
                 "version": pair["version"], "assets": assets}
        return validate_modern_descriptor(value, tag)

    pair = verify_modern_pair(directory)
    manifest_name = find_modern_pair_manifest(directory).name
    files = {"manifest": manifest_name, "esp32": pair["esp32"], "rp2040": pair["rp2040"]}
    assets = {}
    for kind, filename in files.items():
        name = safe_artifact_filename(filename)
        data = (directory / name).read_bytes()
        assets[kind] = {
            "filename": name, "bytes": len(data), "sha256": hashlib.sha256(data).hexdigest(),
            "url": f"https://github.com/misteraddons/reflex-io/releases/download/{tag}/{name}",
        }
    value = {"schema": 1, "product": "MODERN2USB", "tag": tag,
             "version": pair["version"], "assets": assets}
    return validate_modern_descriptor(value, tag)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("pair_directory", type=Path, nargs="?", default=None)
    parser.add_argument("--bundle", type=Path, default=None, help="single Adapt-Modern-FWv*.zip bundle")
    parser.add_argument("--tag", required=True, help="explicit release tag")
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    if args.bundle is None and args.pair_directory is None:
        print("FAIL: pass pair_directory or --bundle", file=sys.stderr)
        return 1
    try:
        value = descriptor(args.pair_directory or args.bundle.parent, args.tag, bundle=args.bundle)
        args.output.write_text(json.dumps(value, indent=2) + "\n", encoding="utf-8")
    except (OSError, ValueError) as error:
        print(f"FAIL: {error}", file=sys.stderr)
        return 1
    print(f"PASS: Adapt Modern pair descriptor {args.output}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
