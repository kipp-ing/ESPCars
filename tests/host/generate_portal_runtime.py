"""Extract the complete portal binding, verbatim except hardware includes, for host glue."""

from pathlib import Path
import sys

HERE = Path(__file__).parent
PORTAL = HERE.parent.parent / "components" / "portal"
BUILD = Path(sys.argv[1]) if len(sys.argv) > 1 else HERE / "build"
parts = ['#pragma once\n#include "portal_stubs.h"\n#include "portal_core.h"\n']
parts.extend(
    "\n".join(
        line
        for line in (PORTAL / name).read_text().splitlines()
        if not line.startswith("#include ") and line != "#pragma once"
    )
    for name in ("portal.h", "portal.cpp")
)
(BUILD / "portal_runtime.h").write_text("\n".join(parts) + "\n")
