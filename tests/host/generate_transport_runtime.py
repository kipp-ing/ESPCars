"""Compile the real transport glue with host substitutes for ESPHome and CAN IO.

Like RulePatch's extraction in Makefile, only platform includes are removed;
the hub declarations and every runtime method are copied verbatim, never reimplemented.
"""

from pathlib import Path
import re


def generate() -> None:
    root = Path(__file__).resolve().parents[2]
    output = root / "tests/host/build/transport_runtime.h"
    parts = [
        '#include "transport_stubs.h"',
        '#include "ccp_proto.h"',
        '#include "isotp_core.h"',
    ]
    for name in ("ccp", "isotp"):
        folder = root / "components" / name
        header = (folder / f"{name}.h").read_text()
        # Keep the real automation classes so payload size conversions are exercised too.
        source = (folder / f"{name}.cpp").read_text()
        parts.extend(
            re.sub(r'^#include "[^"\n]+"\n', "", text, flags=re.MULTILINE)
            for text in (header, source)
        )
    output.write_text("\n".join(parts))


if __name__ == "__main__":
    generate()
