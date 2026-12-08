"""Extract repository-owned SD logger glue verbatim for the isolated host binary."""

from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parents[2]
SOURCE = (ROOT / "components/sd_logger/sd_logger.cpp").read_text()
HEADER = (ROOT / "components/sd_logger/sd_logger.h").read_text()
BUILD = Path(sys.argv[1]) if len(sys.argv) > 1 else ROOT / "tests/host/build"


def function(marker, source=SOURCE):
    start = source.index(marker)
    opening = source.index("{", start)
    depth = 1
    end = opening + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end] + "\n"


parts = [
    function(marker)
    for marker in (
        "uint16_t read_le16(",
        "uint32_t read_le32(",
        "bool fat_bpb_cluster_bytes(",
        "bool mounted_volume_bounds(",
        "void log_fat_geometry(",
        "bool raw_read_sector(",
        "bool parse_raw_fat32_bpb(",
        "bool load_raw_fat32_geometry(",
        "void SdLogger::unmount_card_()",
        "bool SdLogger::close_file_(",
        "void SdLogger::sync_file_()",
        "bool SdLogger::flush_block_(",
        "bool SdLogger::ensure_room_(",
        "void SdLogger::commit_line_(",
        "void SdLogger::write_record_(",
        "void SdLogger::write_text_(",
        "void SdLogger::write_drop_markers_(",
        "void SdLogger::owe_gap_(",
        "void SdLogger::retire_gap_if_durable_()",
        "void SdLogger::drop_unflushed_gap_()",
        "void SdLogger::emergency_close_()",
        "void SdLogger::monitor_loop_()",
        "float SdLogger::vcc_rail_volts_(",
        "bool SdLogger::try_recover_()",
        "esp_err_t SdLogger::init_card_with_latched_idle_recovery_(",
        "void SdLogger::maybe_rotate_(",
        "void SdLogger::rotate_file_()",
        "void SdLogger::retention_pass_()",
        "void SdLogger::writer_loop_()",
        "bool SdLogger::collection_begin_serve(",
        "esp_err_t sd_forced_do_transaction(",
        "void SdLogger::publish_debug_writer_frozen_(",
        "void SdLogger::debug_freeze_writer_()",
        "void SdLogger::on_shutdown()",
        "void SdLogger::notify_writer_()",
        "void SdLogger::finish_writer_()",
        "void SdLogger::drain_confirms_()",
        "SdLogger::ConfirmResult SdLogger::collection_confirm(",
        "bool SdLogger::push_record(",
        "bool SdLogger::pop_record_(",
        "bool SdLogger::pop_text_(",
        "void SdLogger::capture_write_failure_(",
        "void SdLogger::enter_failed_(",
        "bool SdLogger::collection_raw_read_sector(",
        "void SdLogger::tap_drain_loop_()",
        "void SdLogger::report_tap_health_()",
    )
]
# These are real setup/restart branches, with every return preserved in a void wrapper.
for label, start in (
    ("setup_writer", SOURCE.index("void SdLogger::setup()")),
    ("restart_writer", SOURCE.index("void SdLogger::confine_format(")),
):
    begin = SOURCE.index(
        "  if (xTaskCreatePinnedToCore(&SdLogger::writer_trampoline", start
    )
    begin = SOURCE.rfind("  this->publish_runtime_status_();", start, begin)
    closing = "  portEXIT_CRITICAL(&this->writer_mux_);"
    end = SOURCE.index(closing, begin) + len(closing)
    parts.append(f"void SdLogger::{label}() {{\n{SOURCE[begin:end]}\n}}\n")
# The boot mount branch of setup(), verbatim up to the writer-task start. Its early return (no card,
# recovery off) is preserved; the appended sentinel line is reached only when setup() would go on to
# start the writer task, so a test can tell the two exits apart.
begin = SOURCE.index(
    "  if (this->mount_card_(this->format_if_mount_failed_)) {",
    SOURCE.index("void SdLogger::setup()"),
)
end = SOURCE.index("\n  // Writer task at SD_WRITER_PRIORITY", begin)
parts.append(
    f"void SdLogger::setup_mount() {{\n{SOURCE[begin:end]}\n"
    "  this->reached_writer_start_ = true;\n}\n"
)
# Preserve the complete ADC setup branch, including both initialization refusals.
begin = SOURCE.index(
    "  if (this->vcc_adc_gpio_ >= 0) {", SOURCE.index("void SdLogger::setup()")
)
end = SOURCE.index("\n  // S4 last:", begin)
parts.append(f"void SdLogger::start_monitor() {{\n{SOURCE[begin:end]}\n}}\n")
# Driver declarations execute on the host without reproducing their values in fakes.
begin = SOURCE.index("  this->fd_ = open(path.c_str(),")
end = SOURCE.index("\n", begin)
parts.append(
    f"void SdLogger::open_log(const std::string &path) {{\n{SOURCE[begin:end]}\n}}\n"
)
begin = SOURCE.index("  mount_cfg.allocation_unit_size =")
end = SOURCE.index("\n", begin)
parts.append(
    f"size_t allocation_unit() {{ MountConfig mount_cfg;\n{SOURCE[begin:end]}\nreturn mount_cfg.allocation_unit_size; }}\n"
)
server = (ROOT / "components/sd_logger/collection_server.cpp").read_text()
parts.append(function("void CollectionServer::backpressure_()", server))
constants = []
for source, names in (
    (
        SOURCE,
        (
            "WRITER_POLL_MS",
            "MONITOR_POLL_MS",
            "VCC_TRIP_SAMPLES",
            "CARD_POWER_OFF_MS",
            "CARD_POWER_SETTLE_MS",
            "RETENTION_POLL_MS",
            "STALL_WARN_US",
        ),
    ),
    (
        (ROOT / "components/sd_logger/collection_server.h").read_text(),
        (
            "SD_LOG_BACKPRESSURE_PERCENT",
            "SD_LOG_BACKPRESSURE_SLEEP_MS",
            "SD_LOG_BACKPRESSURE_MAX_SLEEPS",
        ),
    ),
):
    for name in names:
        line = next(line for line in source.splitlines() if f" {name} =" in line)
        constants.append(line)
parts.insert(0, "\n".join(constants))
begin = HEADER.index("static const size_t SD_LOGGER_TEXT_SLOT")
end = HEADER.index("\n};", begin) + 3
(BUILD / "sd_logger_text.inc").write_text(HEADER[begin:end])
# Execute header accounting and loop delivery without unrelated formatters/server/stats.
begin = SOURCE.index(
    "  // Never spend loss baselines", SOURCE.index("void SdLogger::write_file_header_")
)
end = SOURCE.index("\n}", begin)
parts.append(f"void SdLogger::header_baselines() {{\n{SOURCE[begin:end]}\n}}\n")
begin = SOURCE.index("void SdLogger::loop() {") + len("void SdLogger::loop() {")
end = SOURCE.index("  if (this->stats_log_interval_ms_", begin)
parts.append(f"void SdLogger::loop() {{\n{SOURCE[begin:end]}\n}}\n")
for marker in ("bool SdLogger::teardown()", "void SdLogger::publish_runtime_status_()"):
    if marker in SOURCE:
        parts.append(function(marker))
    elif "teardown" in marker:
        parts.append("bool SdLogger::teardown() { return true; }\n")
begin = HEADER.index("  void request_emergency_close(")
end = HEADER.index("\n  }", begin) + 4
request = (
    HEADER[begin:end]
    .replace(' = "emergency"', "")
    .replace("void request_emergency_close", "void SdLogger::request_emergency_close")
)
parts.append(request + "\n")
begin = HEADER.index("  uint8_t ring_fill_percent()")
end = HEADER.index("\n  }", begin) + 4
ring_fill = HEADER[begin:end]
# Production getters and nested facts type, preserving their synchronization.
begin = HEADER.index("  uint32_t get_write_failures()")
end = HEADER.index("  // Retention's lifetime losses", begin)
getters = HEADER[begin:end]
facts = HEADER[HEADER.index("  struct LastWriteFailure {") : begin]
(BUILD / "sd_logger_getters.inc").write_text(facts + "\n" + getters + "\n" + ring_fill)
(BUILD / "sd_logger_runtime.inc").write_text(
    '#include "espcars_task_priorities.h"\n'
    "using esphome::sd_logger::SD_WRITER_PRIORITY;\n"
    "using esphome::sd_logger::SD_VCC_MONITOR_PRIORITY;\n" + "\n".join(parts)
)
