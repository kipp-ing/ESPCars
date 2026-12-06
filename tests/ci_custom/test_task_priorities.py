"""Keep the cross-component task contract usable by standalone components."""

from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[2]
PRIORITIES = {
    "lin_uart_evt": "LIN_UART_EVT_PRIORITY",
    "sdlog_vcc": "SD_VCC_MONITOR_PRIORITY",
    "sdlog_tap": "SD_TAP_DRAIN_PRIORITY",
    "sdlog_wr": "SD_WRITER_PRIORITY",
}
LIN_PRIORITY = (
    "(configMAX_PRIORITIES > LIN_UART_EVT_PRIORITY + 1) ? LIN_UART_EVT_PRIORITY"
    " : (UBaseType_t) (configMAX_PRIORITIES - 2)"
)


def test_priority_header_copies_identical():
    linbus = ROOT / "components/linbus/espcars_task_priorities.h"
    sd_logger = ROOT / "components/sd_logger/espcars_task_priorities.h"
    source = linbus.read_text()
    sd_logger_source = sd_logger.read_text()
    assert (
        source.replace("namespace esphome::linbus", "namespace esphome::sd_logger")
        == sd_logger_source
    )
    for component, header in (("linbus", source), ("sd_logger", sd_logger_source)):
        assert header.startswith("#pragma once\n")
        assert f"namespace esphome::{component} {{" in header
    assert re.findall(r"^#include (.+)$", source, re.MULTILINE) == ["<cstdint>"]
    names = {
        *PRIORITIES.values(),
        "SD_COLLECTION_HTTPD_PRIORITY",
        "ESPHOME_LOOP_TASK_PRIORITY",
    }
    assert set(re.findall(r"inline constexpr uint8_t (\w+) = \d+;", source)) == names


def task_arguments(source, opening):
    """Split a complete call, preserving nested expressions in its arguments."""
    depth = 1
    start = opening + 1
    args = []
    for pos in range(start, len(source)):
        char = source[pos]
        if char == "(":
            depth += 1
        elif char == ")":
            depth -= 1
            if depth == 0:
                return [*args, source[start:pos].strip()]
        elif char == "," and depth == 1:
            args.append(source[start:pos].strip())
            start = pos + 1
    raise AssertionError("Unclosed xTaskCreate call")


def test_task_creation_sites_use_named_priorities():
    failures = []
    sites = 0
    for path in sorted((ROOT / "components").rglob("*")):
        if path.suffix not in (".cpp", ".h"):
            continue
        text = path.read_text()
        failures.extend(
            f"{path.relative_to(ROOT)}: stale comment {stale}"
            for stale in ("LIN (18)", "`lin_uart_evt` (18)")
            if stale in text
        )
        source = re.sub(r"/\*.*?\*/|//[^\n]*", "", text, flags=re.DOTALL)
        for call in re.finditer(r"\bxTaskCreate\w*\s*\(", source):
            args = task_arguments(source, call.end() - 1)
            task = args[1].strip('"')
            priority = args[4]
            if task == "lin_uart_evt" and priority == "task_prio":
                assignment = re.search(
                    r"\bUBaseType_t task_prio\s*=\s*(.*?);", source, re.DOTALL
                )
                priority = " ".join(assignment[1].split()) if assignment else ""
                expected = LIN_PRIORITY
            else:
                expected = PRIORITIES.get(task)
            if expected is None or priority != expected:
                failures.append(
                    f"{path.relative_to(ROOT)}: {task}: {priority!r}, expected {expected!r}"
                )
            sites += 1
        for assignment in re.finditer(r"\btask_priority\s*=\s*([^;]+);", source):
            if assignment[1].strip() != "SD_COLLECTION_HTTPD_PRIORITY":
                failures.append(
                    f"{path.relative_to(ROOT)}: task_priority = {assignment[1]}"
                )
            sites += 1
    assert sites > 0, "No task creation sites found"
    assert not failures, "\n".join(failures)
