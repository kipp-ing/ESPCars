"""Compile the real transport glue with host substitutes for ESPHome and CAN IO.

Like RulePatch's extraction in Makefile, only platform includes and optional diagnostics are removed;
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
        if name == "isotp":
            header = (
                header.split("#ifdef USE_SENSOR\n/// Optional diagnostic")[0]
                + "/// `isotp.send` action."
                + header.split("/// `isotp.send` action.")[1]
            )
        # Keep the real automation classes so payload size conversions are exercised too.
        source = (folder / f"{name}.cpp").read_text()
        parts.extend(
            re.sub(r'^#include "[^"\n]+"\n', "", text, flags=re.MULTILINE)
            for text in (header, source)
        )
    output.write_text("\n".join(parts))
    # Exercise callback context through the production gateway observe drain.
    source = (root / "components/can_gateway/can_gateway.cpp").read_text()
    marker = "void GatewayPort::drain_observations_() {"
    if source.count(marker) != 1:
        raise ValueError("Expected one production observation drain")
    method = source.split(marker, 1)[1].split("\n}", 1)[0]
    (output.parent / "transport_observe_drain.inc").write_text(
        marker + method + "\n}\n"
    )


if __name__ == "__main__":
    generate()
