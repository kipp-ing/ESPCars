"""Extract repository-owned SD logger glue verbatim for the isolated host binary."""

from pathlib import Path
import re
import sys

from coverage_mapping import MappedText, write_mapped

ROOT = Path(__file__).resolve().parents[2]
SOURCE = MappedText.read(ROOT / "components/sd_logger/sd_logger.cpp")
HEADER = MappedText.read(ROOT / "components/sd_logger/sd_logger.h")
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
        "bool SdLogger::start_writer_()",
        "bool SdLogger::collection_snapshot(",
        "bool SdLogger::collection_status(",
        "bool fat_bpb_cluster_bytes(",
        "bool mounted_volume_bounds(",
        "void log_fat_geometry(",
        "bool raw_read_sector(",
        "bool parse_raw_fat32_bpb(",
        "bool load_raw_fat32_geometry(",
        "bool SdLogger::read_card_fill_(",
        "void SdLogger::publish_uncollected_()",
        "void SdLogger::publish_state_entities_()",
        "void SdLogger::publish_number_entities_()",
        "static void service_mount_io(",
        "template<typename Visit>\nstatic FRESULT walk_card_root(",
        "bool SdLogger::scan_next_seq_()",
        "void SdLogger::finish_mount_()",
        "void SdLogger::restart_after_format_(",
        "void SdLogger::discard_block_()",
        "void SdLogger::unmount_card_()",
        "bool SdLogger::close_file_(",
        "int SdLogger::sync_fd_()",
        "void SdLogger::sync_file_()",
        "void SdLogger::sync_existing_file_()",
        "bool SdLogger::flush_block_(",
        "void SdLogger::finish_card_full_hold_()",
        "void SdLogger::flush_batch_if_due_()",
        "uint32_t SdLogger::get_tap_high_water() const",
        "uint32_t SdLogger::get_tap_dropped_records() const",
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
        "void SdLogger::open_rotated_file_()",
        "void SdLogger::retention_pass_()",
        "void SdLogger::retention_at_mount_()",
        "void SdLogger::prune_surplus_at_mount_()",
        "bool SdLogger::reclaim_index_pressure_slot_(",
        "bool SdLogger::discard_retention_victim_(",
        "void SdLogger::writer_loop_()",
        "bool SdLogger::collection_begin_serve(",
        "void SdLogger::collection_end_serve(",
        "esp_err_t sd_forced_do_transaction(",
        "void SdLogger::publish_debug_writer_frozen_(",
        "void SdLogger::debug_freeze_writer_()",
        "void SdLogger::on_shutdown()",
        "void SdLogger::notify_writer_()",
        "void SdLogger::finish_writer_()",
        "void SdLogger::drain_confirms_()",
        "SdLogger::ConfirmResult SdLogger::collection_confirm(",
        "bool SdLogger::push_record(",
        "bool SdLogger::try_push_record_(",
        "bool SdLogger::pop_record_(",
        "bool SdLogger::pop_text_(",
        "void SdLogger::capture_write_failure_(",
        "void SdLogger::enter_failed_(",
        "bool SdLogger::collection_raw_read_sector(",
        "void SdLogger::tap_drain_loop_()",
        "void SdLogger::report_tap_health_()",
    )
]
# The fake card exercises these bodies behind the canned paths used by other tests.
parts.extend(
    f"#define {method} {method[:-1]}_on_card_\n"
    + function(f"bool SdLogger::{method}(")
    + f"#undef {method}\n"
    for method in ("open_next_file_", "discard_reserved_chunk_")
)
# The primary stats line. The hardware-specific warning lines are outside this fixture.
begin = SOURCE.index("void SdLogger::log_stats_()")
end = SOURCE.index("\n#endif", begin) + len("\n#endif")
parts.append(SOURCE[begin:end] + "\n}\n")
# The size check after open(), up to the header write, and the mount-time fill read.
begin = SOURCE.index("  const off_t pos = lseek(this->fd_, 0, SEEK_END);")
end = SOURCE.index("  // Settled at the top", begin)
parts.append(
    "bool SdLogger::seed_size(const char *path) {\n"
    + SOURCE[begin:end]
    + "  return true;\n}\n"
)
begin = SOURCE.index("  // Read the fill once, here")
end = SOURCE.index("\n#endif\n  return true;", begin)
parts.append("void SdLogger::mount_fill() {\n" + SOURCE[begin:end] + "\n}\n")
# Preserve the setup writer creation branch, including its failure return.
start = SOURCE.index("void SdLogger::setup()")
stats_begin = SOURCE.index("  if (this->stats_log_interval_ms_ != 0)", start)
stats_end = SOURCE.index("\n#ifdef ESPT_MEMORY_GAUGE", stats_begin)
parts.append(
    "void SdLogger::setup_stats() {\n" + SOURCE[stats_begin:stats_end] + "\n}\n"
)
begin = SOURCE.index("  this->publish_runtime_status_();", start)
end = SOURCE.index("\n#ifdef USE_SD_LOGGER_CAN_TAP", begin)
parts.append("void SdLogger::setup_writer() {\n" + SOURCE[begin:end] + "\n}\n")
# Resume the action after the raw FatFs work, including the remount failure exits.
begin = SOURCE.index('  ESP_LOGI(TAG, "confine format: remounting")')
end = SOURCE.index("\n#endif", begin)
parts.append("void SdLogger::format_remount() {\n" + SOURCE[begin:end] + "\n}\n")
# The boot mount branch of setup(), verbatim up to the writer-task start. Its early return (no card,
# recovery off) is preserved; the appended sentinel line is reached only when setup() would go on to
# start the writer task, so a test can tell the two exits apart.
begin = SOURCE.index(
    "  if (this->mount_card_(this->format_if_mount_failed_) && this->scan_next_seq_()) {",
    SOURCE.index("void SdLogger::setup()"),
)
end = SOURCE.index("\n  this->publish_runtime_status_();", begin)
parts.append(
    "void SdLogger::setup_mount() {\n" + SOURCE[begin:end] + "\n"
    "  this->reached_writer_start_ = true;\n}\n"
)
# Preserve the complete ADC setup branch, including both initialization refusals.
begin = SOURCE.index(
    "  if (this->vcc_adc_gpio_ >= 0) {", SOURCE.index("void SdLogger::setup()")
)
end = SOURCE.index("\n  // S4 last:", begin)
parts.append("void SdLogger::start_monitor() {\n" + SOURCE[begin:end] + "\n}\n")
# Driver declarations execute on the host without reproducing their values in fakes.
begin = SOURCE.index("  this->fd_ = open(path,")
end = SOURCE.index("\n", begin)
parts.append(
    "void SdLogger::open_log(const char *path) {\n" + SOURCE[begin:end] + "\n}\n"
)
begin = SOURCE.index("  mount_cfg.allocation_unit_size =")
end = SOURCE.index("\n", begin)
parts.append(
    "size_t allocation_unit() { MountConfig mount_cfg;\n"
    + SOURCE[begin:end]
    + "\nreturn mount_cfg.allocation_unit_size; }\n"
)
server = MappedText.read(ROOT / "components/sd_logger/collection_server.cpp")
parts.append(function("static size_t free_dma_heap()", server))
parts.append(function("void CollectionServer::backpressure_()", server))
parts.append(function("bool CollectionServer::wait_for_heap_()", server))
parts.append(function("esp_err_t reply_json(", server))
parts.append(function("esp_err_t CollectionServer::serve_index_(", server))
server_header = MappedText.read(ROOT / "components/sd_logger/collection_server.h")
write_mapped(
    BUILD / "sd_logger_collection_page.inc",
    server_header[
        server_header.index("struct CollectionChunk {") : server_header.index(
            "/// The IDF HTTP"
        )
    ],
)
# The collection server's untrusted-input parsers (anonymous namespace there) and the URI
# prefixes they are called with, for fuzz_collection.
write_mapped(
    BUILD / "sd_logger_collection_http.inc",
    MappedText("\n").join(
        [
            next(
                line for line in server.splitlines() if re.search(rf"\b{name} =", line)
            )
            for name in ("PREFIX_CHUNK", "PREFIX_DONE")
        ]
        + [
            function(marker, server)
            for marker in (
                "int hex_value(",
                "bool decode_chunk_name(",
                "bool parse_range(",
            )
        ]
    ),
)
# The raw FAT32 boot-sector parsers (anonymous namespace there) and the geometry struct they
# fill, for fuzz_sdlog.
geometry = SOURCE.index("struct RawFat32Geometry {")
write_mapped(
    BUILD / "sd_logger_fat_bpb.inc",
    MappedText("\n").join(
        [
            "using esphome::encode_value_le;\n",
            SOURCE[geometry : SOURCE.index("\n};\n", geometry) + 3] + "\n",
        ]
        + [
            function(marker)
            for marker in (
                "bool fat_bpb_cluster_bytes(",
                "bool parse_raw_fat32_bpb(",
            )
        ]
    ),
)
constants = []
for source, names in (
    (
        SOURCE,
        (
            "WRITER_POLL_MS",
            "BLOCK_BATCH_MAX_AGE_US",
            "MONITOR_POLL_MS",
            "VCC_TRIP_SAMPLES",
            "VCC_READ_FAIL_LIMIT",
            "COLLECTION_RETRY_FIRST_MS",
            "COLLECTION_RETRY_MAX_MS",
            "CARD_POWER_OFF_MS",
            "CARD_POWER_SETTLE_MS",
            "RETENTION_POLL_MS",
            "STALL_WARN_US",
        ),
    ),
    (
        MappedText.read(ROOT / "components/sd_logger/collection_server.h"),
        (
            "SD_LOG_BACKPRESSURE_PERCENT",
            "SD_LOG_BACKPRESSURE_SLEEP_MS",
            "SD_LOG_BACKPRESSURE_MAX_SLEEPS",
            "SD_LOG_SEND_MIN_HEAP",
            "SD_LOG_LOW_HEAP_SLEEP_MS",
            "SD_LOG_LOW_HEAP_MAX_SLEEPS",
        ),
    ),
):
    for name in names:
        line = next(line for line in source.splitlines() if f" {name} =" in line)
        constants.append(line)
parts.insert(0, MappedText("\n").join(constants))
begin = HEADER.index("template<typename... Ts> class LogAction final")
end = HEADER.index("\n};", begin) + 3
write_mapped(BUILD / "sd_logger_action.inc", HEADER[begin:end])
begin = HEADER.index("static constexpr size_t SD_LOGGER_TEXT_SLOT")
end = HEADER.index("\n};", begin) + 3
write_mapped(BUILD / "sd_logger_text.inc", HEADER[begin:end])
# Execute header accounting and loop delivery without unrelated formatters/server/stats.
begin = SOURCE.index(
    "  // Never spend loss baselines", SOURCE.index("void SdLogger::write_file_header_")
)
end = SOURCE.index("\n}", begin)
parts.append("void SdLogger::header_baselines() {\n" + SOURCE[begin:end] + "\n}\n")
parts.append(function("void SdLogger::loop()"))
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
block_constants = HEADER[
    HEADER.index("  static constexpr size_t BLOCK_BATCH_SIZE") : HEADER.index(
        ";", HEADER.index("  static constexpr size_t BLOCK_BUF_SIZE")
    )
    + 1
]
write_mapped(
    BUILD / "sd_logger_getters.inc",
    facts
    + "\n"
    + getters
    + "\n"
    + ring_fill
    + "\n"
    + block_constants
    + "\n"
    + function("uint32_t get_ring_high_water()", HEADER),
)
gateway_header = MappedText.read(ROOT / "components/can_gateway/can_gateway.h")
write_mapped(
    BUILD / "sd_logger_tap_port.inc",
    function("void sample_log_tap_fill()", gateway_header)
    + function("uint32_t log_tap_high_water()", gateway_header),
)
write_mapped(
    BUILD / "sd_logger_runtime.inc",
    '#include "espcars_task_priorities.h"\n'
    "using esphome::sd_logger::SD_WRITER_PRIORITY;\n"
    "using esphome::sd_logger::SD_VCC_MONITOR_PRIORITY;\n"
    + HEADER[
        HEADER.index("void report_index_lock_stall();") : HEADER.index(
            "class SdLogger final"
        )
    ]
    + MappedText("\n").join(parts),
)
