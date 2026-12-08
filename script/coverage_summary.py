"""Combine production LCOV and coverage.py XML into a report-only Markdown table."""

import argparse
from collections import defaultdict
from pathlib import Path
import xml.etree.ElementTree as ET

ROOT = Path(__file__).resolve().parents[1]


def component(filename: str) -> str:
    path = Path(filename)
    if path.is_absolute():
        path = path.relative_to(ROOT)
    if path.parts[0] == "components":
        return path.parts[1]
    if path.parts[0] == "script":
        return "script/"
    # The host report's allowlist excludes tests and stubs. Only these
    # generated production extracts live outside components/.
    name = path.name
    if name == "rule_patch_extracted.h" or name.startswith(
        ("gateway_", "transport_observe_")
    ):
        return "can_gateway"
    if name.startswith("sd_logger_"):
        return "sd_logger"
    if name == "portal_runtime.h":
        return "portal"
    if name == "transport_ccp_runtime.h":
        return "ccp"
    if name == "transport_isotp_runtime.h":
        return "isotp"
    raise ValueError(f"Unexpected source in coverage report: {filename}")


def host_counts(path: Path) -> dict:
    counts = {}
    filename = None
    found = hit = None
    for line in path.read_text(encoding="utf-8").splitlines():
        if line.startswith("SF:"):
            filename = line[3:]
            found = hit = None
        elif line.startswith("LF:"):
            found = int(line[3:])
        elif line.startswith("LH:"):
            hit = int(line[3:])
        elif line == "end_of_record":
            if filename is None or found is None or hit is None:
                raise ValueError(f"Incomplete LCOV record in {path}")
            # LLVM's LF/LH match llvm-cov report. Recounting DA records can
            # disagree for macro expansions and functions split across files.
            counts[filename] = [hit, found]
    if not counts:
        raise ValueError(f"No line coverage in {path}")
    return counts


def python_counts(path: Path) -> dict:
    tree = ET.parse(path)
    sources = [ROOT / source.text for source in tree.findall("./sources/source")]
    lines = defaultdict(dict)
    for file in tree.findall(".//class"):
        filename = file.attrib["filename"]
        # Cobertura filenames are relative to one of <sources>, not
        # necessarily to the repo (e.g. can_gateway/__init__.py, sdlog.py).
        if Path(filename).parts[0] not in {"components", "script"}:
            matches = [
                source / filename for source in sources if (source / filename).is_file()
            ]
            if len(matches) != 1:
                raise ValueError(f"Cannot resolve coverage XML source: {filename}")
            filename = str(matches[0].relative_to(ROOT))
        for line in file.findall("./lines/line"):
            lines[filename][int(line.attrib["number"])] = int(line.attrib["hits"]) > 0
    if not lines:
        raise ValueError(f"No line coverage in {path}")
    return {
        filename: [sum(covered.values()), len(covered)]
        for filename, covered in lines.items()
    }


def totals(files: dict) -> dict:
    counts = defaultdict(lambda: [0, 0])
    for filename, (covered, total) in files.items():
        group = component(filename)
        counts[group][0] += covered
        counts[group][1] += total
    counts["TOTAL"] = [sum(pair[index] for pair in counts.values()) for index in (0, 1)]
    return counts


def cell(counts: dict, group: str) -> str:
    if group not in counts:
        return "—"
    covered, total = counts[group]
    return f"{100 * covered / total:.2f}% ({covered}/{total})" if total else "—"


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--host", type=Path, default=ROOT / "tests/host/build-cov/coverage.lcov"
    )
    parser.add_argument(
        "--python", type=Path, default=ROOT / "coverage/python/coverage.xml"
    )
    args = parser.parse_args()
    host = totals(host_counts(args.host))
    python = totals(python_counts(args.python))
    print("## Coverage (report-only)\n")
    print(
        f"Host C++ total: **{cell(host, 'TOTAL')}**; Python total: **{cell(python, 'TOTAL')}**.\n"
    )
    print("| Component | Host C++ lines | Python lines |")
    print("|---|---:|---:|")
    for group in sorted((host.keys() | python.keys()) - {"TOTAL"}):
        print(f"| {group} | {cell(host, group)} | {cell(python, group)} |")
    print(
        "\nHost denominator: compiled production sources and extracts only; — means no measured lines."
    )
    print(
        "Python denominator: all Python under components/ and script/, including unexecuted files."
    )
    print("No percentage threshold is enforced.")


if __name__ == "__main__":
    main()
