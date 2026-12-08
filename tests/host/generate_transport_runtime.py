"""Compile the real transport glue with host substitutes for ESPHome and CAN IO.

Like RulePatch's extraction in Makefile, only platform includes are removed;
the hub declarations and every runtime method are copied verbatim, never reimplemented.
"""

from pathlib import Path
import sys

from coverage_mapping import MappedText, write_mapped


def generate() -> None:
    root = Path(__file__).resolve().parents[2]
    build = Path(sys.argv[1]) if len(sys.argv) > 1 else root / "tests/host/build"
    output = build / "transport_runtime.h"
    parts = [
        '#include "transport_stubs.h"',
        '#include "ccp_proto.h"',
        '#include "isotp_core.h"',
    ]
    for name in ("ccp", "isotp"):
        folder = root / "components" / name
        header = MappedText.read(folder / f"{name}.h")
        # Keep the real automation classes so payload size conversions are exercised too.
        source = MappedText.read(folder / f"{name}.cpp")
        # LLVM coverage uses physical files (not #line). Separate extracts let
        # the report attribute CCP and ISO-TP to their respective components.
        extracted = MappedText("\n").join(
            MappedText().join(
                line
                for line in text.splitlines(keepends=True)
                if not line.startswith('#include "')
            )
            for text in (header, source)
        )
        name = f"transport_{name}_runtime.h"
        write_mapped(output.parent / name, extracted)
        parts.append(f'#include "{name}"')
    write_mapped(output, "\n".join(parts))
    # Exercise callback context through the production gateway observe drain.
    source = MappedText.read(root / "components/can_gateway/can_gateway.cpp")
    marker = "void GatewayPort::drain_observations_() {"
    if source.count(marker) != 1:
        raise ValueError("Expected one production observation drain")
    begin = source.index(marker)
    end = source.index("\n}", begin) + 2
    write_mapped(
        output.parent / "transport_observe_drain.inc", source[begin:end] + "\n"
    )


if __name__ == "__main__":
    generate()
