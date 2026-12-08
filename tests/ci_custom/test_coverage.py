"""Coverage reports count production lines and keep component attribution intact."""

from pathlib import Path
import runpy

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


def test_lcov_component_counts_use_llvm_totals_for_macro_expansions(tmp_path):
    report = tmp_path / "coverage.lcov"
    report.write_text(
        "SF:tests/host/build-cov/transport_ccp_runtime.h\nDA:5,2\nLH:2\nLF:2\nend_of_record\n"
        "SF:tests/host/build-cov/transport_isotp_runtime.h\nDA:5,0\nLH:0\nLF:1\nend_of_record\n"
        "SF:tests/host/build-cov/transport_observe_drain.inc\nDA:7,1\nLH:1\nLF:1\nend_of_record\n",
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
