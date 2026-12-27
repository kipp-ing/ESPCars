"""Coverage reports count production lines and keep component attribution intact."""

from collections import Counter
import json
import os
from pathlib import Path
import runpy
import shlex
import subprocess
import sys

import pytest

from script import coverage_summary

ROOT = Path(__file__).resolve().parents[2]
HOST = runpy.run_path(str(ROOT / "tests/host/coverage_report.py"))


@pytest.mark.parametrize(
    ("name", "included"),
    [
        ("components/can_gateway/gateway_core.h", True),
        ("tests/host/build-cov/rule_patch_extracted.h", True),
        ("tests/host/build-cov/gateway_rx.inc", True),
        ("tests/host/build-cov/portal_runtime.h", True),
        ("tests/host/build-cov/sd_logger_runtime.inc", True),
        ("tests/host/build-cov/transport_ccp_runtime.h", True),
        ("tests/host/build-cov/transport_isotp_runtime.h", True),
        ("tests/host/build-cov/transport_observe_drain.inc", True),
        ("tests/host/build-cov/transport_runtime.h", False),
        ("tests/host/build-cov/test_generated.cpp", False),
        ("tests/host/build/gateway_rx.inc", False),
        ("tests/host/harness.h", False),
        ("tests/host/linbus_stubs/esphome/core/component.h", False),
        ("tests/host/uds_stubs/esphome/core/component.h", False),
        ("tests/host/test_glue_ccp_spec.cpp", False),
    ],
)
def test_host_report_production_boundary(name, included):
    assert (
        HOST["production_source"](str(ROOT / name), ROOT / "tests/host/build-cov")
        is included
    )


def test_lcov_component_counts_use_da_lines(tmp_path):
    report = tmp_path / "coverage.lcov"
    report.write_text(
        "SF:components/ccp/ccp.h\nDA:5,2\nDA:6,2\nLH:2\nLF:2\nend_of_record\n"
        "SF:components/isotp/isotp.h\nDA:5,0\nLH:0\nLF:1\nend_of_record\n"
        "SF:components/can_gateway/can_gateway.cpp\nDA:7,1\nLH:1\nLF:1\nend_of_record\n",
        encoding="utf-8",
    )
    counts = coverage_summary.totals(coverage_summary.host_counts(report))
    assert counts == {
        "ccp": [2, 2],
        "isotp": [0, 1],
        "can_gateway": [1, 1],
        "TOTAL": [3, 4],
    }


def test_python_report_counts_uncovered_files_and_script(tmp_path):
    report = tmp_path / "coverage.xml"
    report.write_text(
        '<coverage><packages><package><classes><class filename="components/ccp/__init__.py">'
        '<lines><line number="1" hits="1"/><line number="2" hits="0"/></lines></class>'
        '<class filename="script/hil/example.py"><lines><line number="1" hits="0"/>'
        "</lines></class></classes></package></packages></coverage>",
        encoding="utf-8",
    )
    counts = coverage_summary.totals(coverage_summary.python_counts(report))
    assert counts == {"ccp": [1, 2], "script/": [0, 1], "TOTAL": [1, 3]}


def test_summary_rejects_nonproduction_input():
    with pytest.raises(ValueError, match="Unexpected source"):
        coverage_summary.component("tests/host/harness.h")


def test_python_xml_resolves_multiple_source_roots(tmp_path):
    report = tmp_path / "coverage.xml"
    report.write_text(
        "<coverage><sources><source>components</source><source>script</source></sources>"
        '<packages><package><classes><class filename="ccp/__init__.py">'
        '<lines><line number="1" hits="1"/></lines></class>'
        '<class filename="coverage_summary.py"><lines><line number="1" hits="0"/>'
        "</lines></class></classes></package></packages></coverage>",
        encoding="utf-8",
    )
    counts = coverage_summary.totals(coverage_summary.python_counts(report))
    assert counts == {"ccp": [1, 1], "script/": [0, 1], "TOTAL": [1, 2]}


@pytest.mark.parametrize(
    "reader", [coverage_summary.host_counts, coverage_summary.python_counts]
)
def test_summary_rejects_empty_coverage(tmp_path, reader):
    report = tmp_path / "empty"
    report.write_text(
        "<coverage/>" if reader is coverage_summary.python_counts else "",
        encoding="utf-8",
    )
    with pytest.raises(ValueError, match="No line coverage"):
        reader(report)


def test_extract_maps_union_lines_and_ignore_synthetic_code(tmp_path):
    source = "components/can_gateway/can_gateway.cpp"
    report = tmp_path / "coverage.lcov"
    records = []
    for name, entries, origins in (
        (
            "gateway_subscribe.inc",
            "DA:1,0\nDA:2,1\n",
            {1: [source, 42], 2: [source, 43]},
        ),
        ("gateway_subscribe_qualified.inc", "DA:1,3\n", {1: [source, 42]}),
        # LF:0 must not hide these DA lines; the second line is synthetic.
        ("gateway_route_less.inc", "DA:1,0\nDA:2,1\n", {1: [source, 44]}),
    ):
        extract = tmp_path / name
        extract.with_name(name + ".map.json").write_text(json.dumps(origins))
        records.append(f"SF:{extract}\n{entries}LF:0\nLH:0\nend_of_record\n")
    # Also deduplicate direct source lines against their extracted counterparts.
    records.append(f"SF:{ROOT / source}\nDA:42,0\nLF:1\nLH:0\nend_of_record\n")
    report.write_text("".join(records))
    assert coverage_summary.host_counts(report) == {source: [2, 3]}


@pytest.mark.parametrize("missing", ["host", "python", "both"])
def test_missing_reports_are_explicit_and_fail(tmp_path, missing):
    host = tmp_path / "coverage.lcov"
    python = tmp_path / "coverage.xml"
    if missing == "python":
        host.write_text("SF:components/ccp/ccp.h\nDA:1,1\nLF:1\nLH:1\nend_of_record\n")
    if missing == "host":
        python.write_text(
            '<coverage><class filename="components/ccp/__init__.py">'
            '<lines><line number="1" hits="1"/></lines></class></coverage>'
        )
    result = subprocess.run(
        [
            sys.executable,
            str(ROOT / "script/coverage_summary.py"),
            "--host",
            str(host),
            "--python",
            str(python),
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    assert result.returncode == 1
    for label, absent in (
        ("Host C++", missing != "python"),
        ("Python", missing != "host"),
    ):
        assert (f"{label} report unavailable:" in result.stdout) is absent
    if missing != "both":
        assert "100.00% (1/1)" in result.stdout


@pytest.fixture
def fake_coverage_tools(tmp_path):
    binary = tmp_path / "failing_binary"
    binary.write_text(
        f"#!{sys.executable}\n"
        "import os\nfrom pathlib import Path\n"
        "Path(os.environ['LLVM_PROFILE_FILE']).write_text('profile')\n"
        "raise SystemExit(1)\n"
    )
    binary.chmod(0o755)
    llvm = tmp_path / "llvm.py"
    llvm.write_text(
        "import json, os, sys\nfrom pathlib import Path\n"
        "args = sys.argv[1:]\n"
        "if args[0] == 'merge':\n"
        " Path(args[args.index('-o') + 1]).write_text('merged')\n"
        "elif args[0] == 'report':\n"
        " print('production report')\n"
        "elif '-summary-only' in args:\n"
        " print(json.dumps({'data': [{'files': [{'filename': "
        f"{str(ROOT / 'components/can_gateway/gateway_core.h')!r}"
        "}]}]}))\n"
        " print(\"hash-mismatch: No profile record found for 'inline' with hash = \" "
        "+ os.environ.get('TEST_HASH', '0x0'), file=sys.stderr)\n"
        "elif args[0] == 'export':\n"
        " print('LCOV')\n"
        "elif args[0] == 'show':\n"
        " Path(next(a.split('=', 1)[1] for a in args if a.startswith('-output-dir='))).mkdir()\n"
    )
    build = tmp_path / "build"
    build.mkdir()
    command = [
        sys.executable,
        str(ROOT / "tests/host/coverage_report.py"),
        "--build",
        str(build),
        "--llvm-profdata",
        f"{sys.executable} {llvm}",
        "--llvm-cov",
        f"{sys.executable} {llvm}",
        str(binary),
    ]
    return command, build


def test_failed_binary_still_writes_report_and_fails(fake_coverage_tools):
    command, build = fake_coverage_tools
    result = subprocess.run(command, capture_output=True, text=True, check=False)
    assert result.returncode == 1
    assert (build / "failing_binary.profraw").read_text() == "profile"
    assert (build / "report.txt").read_text() == "production report\n"
    assert (build / "coverage.lcov").is_file()


def test_nonzero_profile_hash_mismatch_fails(fake_coverage_tools):
    command, build = fake_coverage_tools
    result = subprocess.run(
        command,
        env={**os.environ, "TEST_HASH": "0x123"},
        capture_output=True,
        text=True,
        check=False,
    )
    assert result.returncode != 0
    assert "Invalid coverage profile" in result.stderr
    assert not (build / "report.txt").exists()


def test_python_coverage_rejects_missing_subprocess_hook(tmp_path):
    venv = tmp_path / "venv"
    subprocess.run(
        [sys.executable, "-m", "venv", "--without-pip", str(venv)], check=True
    )
    result = subprocess.run(
        [str(ROOT / "script/coverage_py.sh")],
        env={**os.environ, "PYTHON": str(venv / "bin/python")},
        capture_output=True,
        text=True,
        check=False,
    )
    assert result.returncode == 1
    assert "subprocess coverage cannot work" in result.stderr
    assert ".pth startup hook is missing" in result.stderr
    assert "-m pip install --force-reinstall --no-deps coverage" in result.stderr
    assert "No module named pytest" not in result.stderr


def test_extractor_maps_preserve_real_origins_and_exclude_sd_logger_scaffolding(
    tmp_path,
):
    for script in (
        "extract_gateway_runtime.py",
        "extract_sd_logger_runtime.py",
        "generate_transport_runtime.py",
        "generate_portal_runtime.py",
    ):
        subprocess.run(
            [sys.executable, str(ROOT / "tests/host" / script), str(tmp_path)],
            check=True,
        )
    subprocess.run(
        [
            sys.executable,
            str(ROOT / "tests/host/extract_rule_patch.py"),
            str(tmp_path / "rule_patch_extracted.h"),
        ],
        check=True,
    )
    sources = {}
    maps = {}
    for sidecar in tmp_path.glob("*.map.json"):
        extract = sidecar.with_name(sidecar.name.removesuffix(".map.json"))
        text = extract.read_text().splitlines()
        origins = json.loads(sidecar.read_text())
        maps[extract.name] = origins
        if extract.name == "transport_runtime.h":
            continue  # Entirely synthetic include dispatcher.
        assert origins, extract.name
        for number, (filename, line) in origins.items():
            production = sources.setdefault(
                filename, (ROOT / filename).read_text().splitlines()
            )
            actual = text[int(number) - 1].strip()
            expected = production[line - 1].strip()
            # Only line-preserving qualification/default-argument adjustments are allowed.
            assert (
                actual.replace("SdLogger::", "")
                == expected.replace("SdLogger::", "")
                .replace(' = "emergency"', "")
                .replace("GatewayPort::", "")
                or actual == expected
            )
    sd_lines = (tmp_path / "sd_logger_runtime.inc").read_text().splitlines()
    for number, line in enumerate(sd_lines, 1):
        if any(
            marker in line
            for marker in (
                "void SdLogger::setup_mount()",
                "void SdLogger::setup_writer()",
                "void SdLogger::format_remount()",
                "reached_writer_start_ = true",
                "bool SdLogger::teardown() { return true; }",
            )
        ):
            assert str(number) not in maps["sd_logger_runtime.inc"]
    subscribe = set(map(tuple, maps["gateway_subscribe.inc"].values()))
    qualified = set(map(tuple, maps["gateway_subscribe_qualified.inc"].values()))
    assert subscribe == qualified
    drain = set(map(tuple, maps["gateway_drain_observations_.inc"].values()))
    assert drain == set(map(tuple, maps["transport_observe_drain.inc"].values()))


def test_make_regenerates_deleted_transport_side_headers(tmp_path):
    build = tmp_path / "build"
    targets = [build / f"transport_{name}_runtime.h" for name in ("ccp", "isotp")]
    command = ["make", "-C", str(ROOT / "tests/host"), f"BUILD={build}"]
    subprocess.run([*command, *map(str, targets)], check=True)
    for target in targets:
        target.unlink()
        subprocess.run([*command, str(target)], check=True)
        assert target.is_file()
        assert target.with_name(target.name + ".map.json").is_file()


def test_every_extract_line_has_an_origin_or_explicit_synthetic_allowance(tmp_path):
    for script in (
        "extract_gateway_runtime.py",
        "extract_sd_logger_runtime.py",
        "generate_transport_runtime.py",
        "generate_portal_runtime.py",
        "extract_rule_patch.py",
    ):
        output = (
            tmp_path / "rule_patch_extracted.h"
            if script == "extract_rule_patch.py"
            else tmp_path
        )
        subprocess.run(
            [sys.executable, str(ROOT / "tests/host" / script), str(output)],
            check=True,
        )

    # Exact text and bounded counts, scoped to each extract: even losing the
    # origin of a production closing brace must exceed the allowance and fail.
    synthetic = {
        "portal_runtime.h": Counter(
            ["#pragma once", '#include "portal_stubs.h"', '#include "portal_core.h"']
        ),
        "rule_patch_extracted.h": Counter(
            [
                "// GENERATED by tests/host/Makefile — do not edit, do not commit.",
                "// RulePatch extracted verbatim from components/can_gateway/can_gateway.h,",
                "// which cannot be included on the host (ESPHome + ESP-IDF headers).",
                "#pragma once",
                '#include "gateway_core.h"',
                "namespace esphome::can_gateway {",
                "class GatewayRoute;  // friend target; never defined on the host",
                "}  // namespace esphome::can_gateway",
            ]
        ),
        # Entirely synthetic dispatcher; production lives in the two subheaders.
        "transport_runtime.h": Counter(
            f'#include "{name}.h"'
            for name in (
                "transport_stubs",
                "ccp_proto",
                "isotp_core",
                "transport_ccp_runtime",
                "transport_isotp_runtime",
            )
        ),
        "sd_logger_fat_bpb.inc": Counter(["using esphome::encode_value_le;"]),
        "sd_logger_runtime.inc": Counter(
            {
                '#include "espcars_task_priorities.h"': 1,
                "using esphome::sd_logger::SD_WRITER_PRIORITY;": 1,
                "using esphome::sd_logger::SD_VCC_MONITOR_PRIORITY;": 1,
                # Alias the two real card paths behind the fixture's canned paths.
                "#define open_next_file_ open_next_file_on_card_": 1,
                "#undef open_next_file_": 1,
                "#define discard_reserved_chunk_ discard_reserved_chunk_on_card_": 1,
                "#undef discard_reserved_chunk_": 1,
                # Ten wrapper heads, with one synthetic closing brace each, plus the stats excerpt.
                "void SdLogger::setup_stats() {": 1,
                "void SdLogger::setup_writer() {": 1,
                "void SdLogger::format_remount() {": 1,
                "void SdLogger::setup_mount() {": 1,
                "void SdLogger::start_monitor() {": 1,
                "void SdLogger::open_log(const char *path) {": 1,
                "void SdLogger::header_baselines() {": 1,
                "void SdLogger::loop() {": 1,
                "bool SdLogger::seed_size(const char *path) {": 1,
                "void SdLogger::mount_fill() {": 1,
                "}": 11,
                # seed_size's success exit; the production code goes on to the header write.
                "return true;": 1,
                "size_t allocation_unit() { MountConfig mount_cfg;": 1,
                "return mount_cfg.allocation_unit_size; }": 1,
                # Test-only sentinel and optional fallback when teardown is absent.
                "this->reached_writer_start_ = true;": 1,
                "bool SdLogger::teardown() { return true; }": 1,
            }
        ),
    }
    extracts = sorted(
        path for path in tmp_path.iterdir() if path.suffix in {".h", ".inc"}
    )
    assert extracts
    for extract in extracts:
        # Also keep report classification in sync with all generated extracts,
        # including ones LLVM might omit because they contain no functions.
        assert HOST["production_source"](str(extract), tmp_path) is (
            extract.name != "transport_runtime.h"
        )
        origins = json.loads(extract.with_name(extract.name + ".map.json").read_text())
        for filename, _ in origins.values():
            assert (ROOT / filename).resolve().is_relative_to(ROOT / "components")
        allowance = synthetic.get(extract.name, Counter()).copy()
        for number, line in enumerate(extract.read_text().splitlines(), 1):
            line = line.strip()
            if not line or str(number) in origins:
                continue
            assert allowance[line] > 0, (
                f"{extract.name}:{number}: missing origin: {line}"
            )
            allowance[line] -= 1


@pytest.mark.parametrize("parsed", [0, 1, 2])
@pytest.mark.parametrize("warning_pass", ["export", "both"])
def test_mismatch_warning_requires_enough_hash_zero_records(
    fake_coverage_tools, parsed, warning_pass
):
    command, build = fake_coverage_tools
    llvm = Path(shlex.split(command[command.index("--llvm-cov") + 1])[1])
    # Simulate another LLVM version omitting or changing some -dump diagnostics.
    llvm.write_text(
        llvm.read_text(encoding="utf-8").replace(
            ' print("hash-mismatch:',
            f" if {warning_pass!r} == 'both' or ('-dump' in args) == ({warning_pass!r} == 'dump'):\n"
            '  print("warning: 2 functions have mismatched data", file=sys.stderr)\n'
            f" for _ in range({parsed} if '-dump' in args else 0):\n"
            '  print("hash-mismatch:',
        ),
        encoding="utf-8",
    )
    result = subprocess.run(command, capture_output=True, text=True, check=False)
    if parsed < 2:
        assert result.returncode != 0
        assert "2 functions with mismatched data" in result.stderr
        assert f"only {parsed} parsed hash-0 records" in result.stderr
        assert not (build / "report.txt").exists()
    else:
        # A complete explanation permits reporting, retaining the binary failure.
        assert result.returncode == 1
        assert (build / "report.txt").is_file()


@pytest.mark.parametrize(
    "name", ["new_runtime.h", "new_runtime.inc", "new_extract.cpp"]
)
def test_unknown_build_extract_is_rejected(tmp_path, name):
    with pytest.raises(RuntimeError, match="Unclassified generated extract"):
        HOST["production_source"](str(tmp_path / name), tmp_path)


@pytest.mark.parametrize(
    "name", ["new_runtime.h", "new_runtime.inc", "new_extract.cpp"]
)
def test_uncompiled_unknown_extract_fails_report(fake_coverage_tools, name):
    command, build = fake_coverage_tools
    (build / name).write_text("// No LLVM file record: this is not compiled.\n")
    result = subprocess.run(command, capture_output=True, text=True, check=False)
    assert result.returncode != 0
    assert f"Unclassified generated extract: {build / name}" in result.stderr
    assert not (build / "report.txt").exists()
