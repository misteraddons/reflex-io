"""Create the deterministic gzip asset embedded by the ESP32 portal build."""

from __future__ import annotations

import argparse
import zopfli.gzip
import hashlib
import re
from pathlib import Path


LOCAL_STYLESHEETS = ("reflex.css", "adapt.css")
ZOPFLI_ITERATIONS = 15
# Title lookups for Classic2USB memory cards and the Transfer Pak. Modern2USB
# has no memory-card input, so the portal never reads them, and the page's
# readers accept an empty table. Together they cost 77 KB of the image limit.
CLASSIC2USB_TABLES = (
    ("GB_GAME_DB_TITLE_LINES", b'""'),
    ("DREAMCAST_VMU_SAVE_LOOKUP", b"Object.freeze({})"),
    ("DREAMCAST_VMU_GAME_LIST_LINES", b'""'),
)
# The output controller illustrations are drawn only while this flag is true,
# and it is false (owner, 2026-11-04). Their SVG builders are then dead code,
# about 130 KB of the gzipped page, so the portal copy leaves them out. The
# span must hold only those builders and the one dispatcher that calls them.
OUTPUT_ART_FLAG = b"const RELEASE_OUTPUT_CONTROLLER_ART_ENABLED = "
OUTPUT_ART_DISABLED = OUTPUT_ART_FLAG + b"false;"
OUTPUT_ART_START = (
    b"    // " + b"=" * 77 + b"\n"
    b"    // Controller SVG Templates\n"
    b"    // " + b"=" * 77 + b"\n"
)
OUTPUT_ART_END = b"    function moveXboxTriggerOverlaysUnderTop(svg) {"
OUTPUT_ART_DISPATCHER = b"getOutputControllerSVG"
OUTPUT_ART_BUILDER = re.compile(rb"\bcreate\w+ControllerSVG\b")
OUTPUT_ART_STUB = (
    b"    // The ESP32 portal copy leaves the output controller SVGs out while\n"
    b"    // RELEASE_OUTPUT_CONTROLLER_ART_ENABLED is false (package_adapt_portal.py).\n"
    b"    function getOutputControllerSVG() {\n"
    b"      return '';\n"
    b"    }\n"
    b"\n"
)


def normalize_newlines(content: bytes) -> bytes:
    """Make the embedded asset identical across Git checkout policies."""
    return content.replace(b"\r\n", b"\n").replace(b"\r", b"\n")


def omit_classic2usb_tables(page: bytes) -> bytes:
    for name, empty in CLASSIC2USB_TABLES:
        declaration = re.compile(
            rb"^(\s*const " + name.encode() + rb" = )[^\n]*;$", re.MULTILINE
        )
        page, count = declaration.subn(
            lambda match: match.group(1) + empty + b";", page
        )
        if count != 1:
            raise ValueError(f"expected one declaration of {name}")
    return page


def omit_output_controller_art(page: bytes) -> bytes:
    if page.count(OUTPUT_ART_FLAG) != 1:
        raise ValueError("expected one RELEASE_OUTPUT_CONTROLLER_ART_ENABLED")
    if OUTPUT_ART_DISABLED not in page:
        return page  # The art is enabled, so the portal must carry it.
    if page.count(OUTPUT_ART_START) != 1 or page.count(OUTPUT_ART_END) != 1:
        raise ValueError("expected one output controller SVG section")
    start = page.index(OUTPUT_ART_START)
    end = page.index(OUTPUT_ART_END)
    if start > end:
        raise ValueError("output controller SVG section is out of order")
    span = page[start:end]
    defined = set(re.findall(rb"\bfunction\s+(\w+)\s*\(", span))
    if OUTPUT_ART_DISPATCHER not in defined or any(
        name != OUTPUT_ART_DISPATCHER and not OUTPUT_ART_BUILDER.fullmatch(name)
        for name in defined
    ):
        raise ValueError(
            "output controller SVG section defines more than its builders: "
            + ", ".join(sorted(name.decode() for name in defined))
        )
    if re.search(rb"\n    (?:const|let|var|class)\s", span):
        raise ValueError("output controller SVG section declares page state")
    remainder = page[:start] + page[end:]
    if OUTPUT_ART_BUILDER.search(remainder):
        raise ValueError("a controller SVG builder is used outside its section")
    return page[:start] + OUTPUT_ART_STUB + page[end:]


def bundle_adapt_html(source: Path) -> bytes:
    bundled = omit_output_controller_art(
        omit_classic2usb_tables(normalize_newlines(source.read_bytes()))
    )
    for stylesheet in LOCAL_STYLESHEETS:
        marker = f'<link rel="stylesheet" href="{stylesheet}">'.encode()
        if bundled.count(marker) != 1:
            raise ValueError(
                f"expected one local stylesheet reference for {stylesheet}"
            )
        css = normalize_newlines(source.with_name(stylesheet).read_bytes())
        replacement = (
            f'<style data-adapt-embedded="{stylesheet}">\n'.encode()
            + css
            + b"\n</style>"
        )
        bundled = bundled.replace(marker, replacement, 1)
    return bundled


def package_adapt_html(source: Path, output: Path) -> dict[str, object]:
    raw = bundle_adapt_html(source)
    compressed = zopfli.gzip.compress(raw, numiterations=ZOPFLI_ITERATIONS)
    source_sha256 = hashlib.sha256(raw).hexdigest()
    compressed_sha256 = hashlib.sha256(compressed).hexdigest()
    output.parent.mkdir(parents=True, exist_ok=True)
    if not output.exists() or output.read_bytes() != compressed:
        output.write_bytes(compressed)
    assembly = output.with_name("adapt_html_asset.cpp")
    assembly_text = (
        f"// Adapt.html sha256: {source_sha256}\n"
        f"// Adapt.html gzip sha256: {compressed_sha256}\n"
        "asm(\n"
        '    ".section .rodata.adapt_html,\\\"a\\\",@progbits\\n"\n'
        '    ".balign 4\\n"\n'
        '    ".global adapt_html_gzip_start\\n"\n'
        '    ".global adapt_html_gzip_end\\n"\n'
        '    "adapt_html_gzip_start:\\n"\n'
        f'    ".incbin \\"{output.resolve().as_posix()}\\"\\n"\n'
        '    "adapt_html_gzip_end:\\n"\n'
        '    ".previous\\n");\n'
    )
    if not assembly.exists() or assembly.read_text(encoding="utf-8") != assembly_text:
        assembly.write_text(assembly_text, encoding="utf-8", newline="\n")
    return {
        "source": str(source),
        "output": str(output),
        "assembly": str(assembly),
        "raw_bytes": len(raw),
        "gzip_bytes": len(compressed),
        "sha256": source_sha256,
        "gzip_sha256": compressed_sha256,
    }

def find_repository_root(project_dir: Path) -> Path:
    for candidate in (project_dir, *project_dir.parents):
        if (candidate / "web" / "Adapt.html").is_file():
            return candidate
    raise FileNotFoundError(
        f"could not locate repository root above ESP32 project: {project_dir}"
    )


def default_paths(project_dir: Path) -> tuple[Path, Path]:
    repository = find_repository_root(project_dir)
    return (
        repository / "web" / "Adapt.html",
        project_dir / "main" / "generated" / "adapt_html.gz",
    )


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--project-dir", type=Path, default=Path(__file__).parent)
    args = parser.parse_args()
    source, output = default_paths(args.project_dir.resolve())
    result = package_adapt_html(source, output)
    print(
        "Adapt portal asset: "
        f"{result['raw_bytes']} -> {result['gzip_bytes']} bytes "
        f"sha256={result['sha256']}"
    )


if __name__ == "__main__":
    main()
else:
    # PlatformIO evaluates this file as a SCons pre-script and injects Import.
    try:
        Import("env")  # type: ignore[name-defined]  # noqa: F821
    except NameError:
        pass
    else:
        project = Path(env["PROJECT_DIR"]).resolve()  # type: ignore[name-defined]  # noqa: F821
        source_path, output_path = default_paths(project)
        result = package_adapt_html(source_path, output_path)
        print(
            "Adapt portal asset: "
            f"{result['raw_bytes']} -> {result['gzip_bytes']} bytes"
        )
