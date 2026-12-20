"""Point uv at PlatformIO's own Python environment before the platform builds.

pioarduino 55.03.30 checks its Python dependencies with `uv pip list` and no
--python, so uv reads whichever Python it finds first, not the penv. Finding
none of them, the platform reinstalls them into the penv with --upgrade, which
lifts click to its newest release. The esptool of the reflex and bluedroid
targets (pioarduino 54.03.21) needs click < 8.2.
"""

import importlib
import os
import sys
from pathlib import Path

if sys.prefix != sys.base_prefix:
    os.environ["VIRTUAL_ENV"] = sys.prefix

# pioarduino 55.03.30 platform.py removes packages/tool-scons during package
# resolution whenever platform_packages pins a newer upstream SCons version.
# Restore platformio/tool-scons before SCons imports its tool modules.
try:
    from platformio.package.manager.tool import ToolPackageManager

    packages_dir = Path(sys.prefix).parent / "packages"
    scons_tool_dir = packages_dir / "tool-scons"
    if not (scons_tool_dir / "scons-local-4.8.1" / "SCons").exists() and not any(
        scons_tool_dir.glob("scons-local-*/SCons")
    ):
        ToolPackageManager().install("platformio/tool-scons @ ~4.41101.0")
except Exception:
    pass

# Clear FileFinder's cached directory entries before SCons loads tool modules.
importlib.invalidate_caches()
