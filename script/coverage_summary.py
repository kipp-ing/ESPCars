"""Combine production LCOV and coverage.py XML into a report-only Markdown table."""

import argparse
from collections import defaultdict
import json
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
    # Kept for callers attributing the raw LLVM extract reports. host_counts
    # maps these files to production origins before computing summary totals.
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
    lines = defaultdict(dict)
    filename = None
    origins = None
    for line in path.read_text(encoding="utf-8").splitlines():
        if line.startswith("SF:"):
            filename = line[3:]
            source = Path(filename)
            if not source.is_absolute():
                source = ROOT / source
            source = source.resolve()
            if source.is_relative_to(ROOT / "components"):
                filename = str(source.relative_to(ROOT))
                origins = None
            else:
                # Missing maps are tooling failures, never silently weighted extracts.
                origins = json.loads(
                    source.with_name(source.name + ".map.json").read_text()
                )
        elif line.startswith("DA:"):
            if filename is None:
                raise ValueError(f"Incomplete LCOV record in {path}")
            number, hits, *_ = line[3:].split(",")
            if origins is None:
                origin = (filename, int(number))
            elif number in origins:
                origin = origins[number]
            else:
                continue  # Synthetic wrapper, sentinel, include or teardown stub.
            source, number = origin
            if not (ROOT / source).is_relative_to(ROOT / "components"):
                raise ValueError(f"Nonproduction line origin: {origin}")
            lines[source][int(number)] = (
                lines[source].get(int(number), False) or int(hits) > 0
            )
        elif line == "end_of_record":
            filename = None
    # DA is the source of truth, including LLVM records with DA lines but LF:0.
    # A line hit in any binary or overlapping extract counts once, as covered.
    if not lines:
        raise ValueError(f"No line coverage in {path}")
    return {
        filename: [sum(covered.values()), len(covered)]
        for filename, covered in lines.items()
    }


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


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--host", type=Path, default=ROOT / "tests/host/build-cov/coverage.lcov"
    )
    parser.add_argument(
        "--python", type=Path, default=ROOT / "coverage/python/coverage.xml"
    )
    args = parser.parse_args()
    print("## Coverage (report-only)\n")
    reports = []
    failed = False
    for label, reader, path in (
        ("Host C++", host_counts, args.host),
        ("Python", python_counts, args.python),
    ):
        try:
            reports.append(totals(reader(path)))
        except (OSError, ValueError, ET.ParseError) as error:
            print(f"**{label} report unavailable:** {error}\n")
            reports.append({})
            failed = True
    host, python = reports
    print(
        f"Host C++ total: **{cell(host, 'TOTAL')}**; Python total: **{cell(python, 'TOTAL')}**.\n"
    )
    print("| Component | Host C++ lines | Python lines |")
    print("|---|---:|---:|")
    for group in sorted((host.keys() | python.keys()) - {"TOTAL"}):
        print(f"| {group} | {cell(host, group)} | {cell(python, group)} |")
    print(
        "\nHost denominator: union of compiled production lines; extracts map back to their "
        "original .h/.cpp lines, excluding synthetic code. DA records count even with LF:0. "
        "LLVM text/HTML reports show raw extract counts. — means no measured lines."
    )
    print(
        "Python denominator: all Python under components/ and script/, including unexecuted files."
    )
    print("No percentage threshold is enforced.")
    return int(failed)


if __name__ == "__main__":
    raise SystemExit(main())
