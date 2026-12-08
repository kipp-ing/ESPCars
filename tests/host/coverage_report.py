"""Run every instrumented host binary and report only production source coverage."""

import argparse
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[2]


def production_source(filename: str, build: Path) -> bool:
    path = Path(filename).resolve()
    if path.is_relative_to(ROOT / "components"):
        return True
    # These generators contain repository code, not host stubs. The combined
    # transport runtime uses separate extracts for components/{ccp,isotp}.
    if not path.is_relative_to(build):
        return False
    if path.parent == build and (
        path.name
        in {
            "rule_patch_extracted.h",
            "portal_runtime.h",
            "transport_observe_drain.inc",
            "transport_ccp_runtime.h",
            "transport_isotp_runtime.h",
        }
        or path.match("gateway_*.inc")
        or path.match("sd_logger_*.inc")
    ):
        return True
    # The transport dispatcher contains only includes; the generated harness
    # fixture is host-only. Every other build source needs classification.
    if path.parent == build and path.name in {
        "transport_runtime.h",
        "test_generated.cpp",
    }:
        return False
    raise RuntimeError(f"Unclassified generated extract: {path}")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, required=True)
    parser.add_argument("--llvm-profdata", required=True)
    parser.add_argument("--llvm-cov", required=True)
    parser.add_argument("binaries", type=Path, nargs="+")
    args = parser.parse_args()
    build = args.build.resolve()
    # No stale profiles or reports after a failed rerun.
    shutil.rmtree(build / "html", ignore_errors=True)
    for pattern in ("*.profraw", "*.profdata", "coverage.lcov", "report.txt"):
        for path in build.glob(pattern):
            path.unlink()
    # Check even extracts with no LLVM file record (e.g. uncompiled headers).
    for path in build.rglob("*"):
        if path.suffix in {".h", ".hpp", ".inc", ".c", ".cc", ".cpp", ".cxx"}:
            production_source(str(path), build)
    failed = False
    profiles = []
    for binary in args.binaries:
        print(f"== {binary} (coverage) ==", flush=True)
        profile = build / f"{binary.name}.profraw"
        result = subprocess.run(
            [str(binary.resolve())],
            env={**os.environ, "LLVM_PROFILE_FILE": str(profile)},
            check=False,
        )
        failed |= result.returncode != 0
        if not profile.is_file():
            raise RuntimeError(f"Missing profile from {binary}")
        profiles.append(str(profile))

    profile = build / "coverage.profdata"
    subprocess.run(
        [
            *shlex.split(args.llvm_profdata),
            "merge",
            "-sparse",
            *profiles,
            "-o",
            str(profile),
        ],
        check=True,
    )
    objects = [
        argument
        for binary in args.binaries
        for argument in ("-object", str(binary.resolve()))
    ]
    common = [f"-instr-profile={profile}", *objects]
    cov = shlex.split(args.llvm_cov)
    exported = subprocess.run(
        [*cov, "export", *common, "-summary-only"],
        text=True,
        capture_output=True,
        check=True,
    )
    # Hash-0 "mismatched data" warnings are unused-inline placeholders emitted
    # by clang. A non-zero hash mismatch can mean stale/incompatible profiles;
    # reject it rather than publishing an unreliable baseline.
    diagnostics = exported.stderr
    mismatch_warning = re.compile(r"(\d+) functions? (?:have|has) mismatched data")
    mismatch_counts = [
        sum(int(count) for count in mismatch_warning.findall(diagnostics))
    ]
    if "mismatched data" in diagnostics or "hash-mismatch:" in diagnostics:
        # -dump also writes debug groups to stdout, interleaved with JSON.
        # Keep the machine-readable export separate from this diagnostic pass.
        diagnostics = subprocess.run(
            [*cov, "export", *common, "-summary-only", "-dump"],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
            text=True,
            check=True,
        ).stderr
        mismatch_counts.append(
            sum(int(count) for count in mismatch_warning.findall(diagnostics))
        )
    parsed_hash_zero = 0
    for line in diagnostics.splitlines():
        if "hash-mismatch:" in line:
            match = re.search(r"hash = (0x[0-9a-fA-F]+)", line)
            if match is None or int(match[1], 16) != 0:
                raise RuntimeError(f"Invalid coverage profile: {line}")
            parsed_hash_zero += 1
    # Export and -dump repeat the same warning; do not count it twice. Every
    # warned-about function must be explained by a parsed unused-inline record.
    mismatched = max(mismatch_counts)
    if parsed_hash_zero < mismatched:
        raise RuntimeError(
            f"Invalid coverage profile: {mismatched} functions with mismatched data, "
            f"but only {parsed_hash_zero} parsed hash-0 records from llvm-cov -dump"
        )
    data = json.loads(exported.stdout)
    sources = sorted(
        {
            file["filename"]
            for unit in data["data"]
            for file in unit["files"]
            if production_source(file["filename"], build)
        }
    )
    if not sources:
        raise RuntimeError("No production sources in coverage mapping")
    common.extend(["-sources", *sources])
    report = subprocess.check_output(
        [*cov, "report", *common, "-use-color=0"], text=True
    )
    print(report, end="")
    (build / "report.txt").write_text(report, encoding="utf-8")
    with (build / "coverage.lcov").open("w", encoding="utf-8") as output:
        subprocess.run(
            [*cov, "export", *common, "-format=lcov"], stdout=output, check=True
        )
    subprocess.run(
        [*cov, "show", *common, "-format=html", f"-output-dir={build / 'html'}"],
        check=True,
    )
    # Report generation must never turn a failing binary into a passing target.
    return int(failed)


if __name__ == "__main__":
    raise SystemExit(main())
