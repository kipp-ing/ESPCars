"""Extract only repository-owned runtime code, following the RulePatch pattern."""

from pathlib import Path
import re
import sys

from coverage_mapping import MappedText, write_mapped

ROOT = Path(__file__).resolve().parents[2]
BUILD = Path(sys.argv[1]) if len(sys.argv) > 1 else ROOT / "tests/host/build"
HEADER = MappedText.read(ROOT / "components/can_gateway/can_gateway.h")
SOURCE = MappedText.read(ROOT / "components/can_gateway/can_gateway.cpp")


def extract(text: str, start: str, end: str) -> str:
    """Fail loudly if a block's unique opening or closing marker has drifted."""
    if text.count(start) != 1:
        raise ValueError(f"Expected one production block starting with {start!r}")
    begin = text.index(start)
    closing = re.search(end, text[begin:], re.MULTILINE)
    if closing is None:
        raise ValueError(f"Unclosed production block: {start!r}")
    return text[begin : begin + closing.end()] + "\n"


for filename, marker in (
    ("gateway_switch.inc", "class CanGatewaySwitch :"),
    ("gateway_frame_data.inc", "struct CanGatewayFrameData {"),
    ("gateway_inject_action.inc", "template<typename... Ts>\nclass InjectAction :"),
    ("gateway_data_payload.inc", "template<typename... Ts> class DataPayload {"),
):
    write_mapped(BUILD / filename, extract(HEADER, marker, r"^};"))

cyclic = extract(HEADER, "class CyclicSend {", r"^};")
for method in ("setup", "start", "stop", "arm_timer_", "on_timer_"):
    cyclic += extract(SOURCE, f"void CyclicSend::{method}(", r"^}")
write_mapped(BUILD / "gateway_cyclic.inc", cyclic)

write_mapped(
    BUILD / "gateway_mark_observed.inc",
    extract(HEADER, "  void mark_observed() {", r"\}"),
)

for name, signature in (
    ("tx_pending", "uint8_t tx_pending_() const {"),
    ("tx_submit", "bool submit_to_driver_(TxSlot *slot) {"),
    ("tx_admit", "bool submit_or_hold_(TxSlot *slot) {"),
    ("owns_slot_", "bool owns_slot_(const TxSlot *slot) const {"),
    ("release_slot", "void release_slot_(TxSlot *slot) {"),
    ("rx_taps_active_", "bool rx_taps_active_() const {"),
    ("run_rx_taps_", "void run_rx_taps_(uint32_t can_id,"),
):
    marker = f"  CAN_GATEWAY_CORE_INLINE {signature}"
    write_mapped(BUILD / f"gateway_{name}.inc", extract(HEADER, marker, r"^  }"))

write_mapped(
    BUILD / "gateway_route_less.inc",
    extract(
        SOURCE,
        "  GatewayRoute *route = this->route_out_;",
        r"(?=^  // These three gates)",
    ),
)

for name, marker in (
    ("tx_kick", "void IRAM_ATTR GatewayPort::kick_held_("),
    ("tx_drop", "void GatewayPort::drop_held_("),
    ("patch_context", "bool RulePatch::writer_context_()"),
    ("switch_write", "void CanGatewaySwitch::write_state("),
    ("offload", "void GatewayPort::try_hw_filter_offload_("),
    ("port_loop", "void GatewayPort::loop_("),
    ("tx_done", "void IRAM_ATTR GatewayPort::handle_tx_done_isr("),
    ("rx", "void IRAM_ATTR GatewayPort::handle_rx_isr()"),
    ("observe_frame", "void IRAM_ATTR GatewayPort::observe_frame_("),
    ("observe_tx_frame", "void IRAM_ATTR GatewayPort::observe_tx_frame_("),
    ("tx_done_cb", "static bool IRAM_ATTR on_tx_done_cb("),
    ("subscribe_tx", "void GatewayPort::subscribe_tx("),
    ("drain_tx_observations", "void GatewayPort::drain_tx_observations_("),
    ("receive_staging", "void IRAM_ATTR GatewayPort::receive_into_staging_("),
    ("tap_shed", "void IRAM_ATTR GatewayPort::tap_shed_frame_()"),
    ("state_change", "void IRAM_ATTR GatewayPort::handle_state_change_isr("),
    ("reclaim", "void IRAM_ATTR GatewayPort::reclaim_orphan_("),
    ("rec_clear", "static void restart_bus_off("),
    ("decode_sensor", "void CanGatewayDecodeSensor::on_frame("),
    ("decode_binary", "void CanGatewayDecodeBinarySensor::on_frame("),
    ("decode_text", "void CanGatewayDecodeTextSensor::on_frame("),
):
    write_mapped(BUILD / f"gateway_{name}.inc", extract(SOURCE, marker, r"^}"))

# Bring-up is split over a few methods; the port harness needs all of them.
write_mapped(
    BUILD / "gateway_port_start.inc",
    extract(SOURCE, "bool GatewayPort::start_(", r"^}")
    + extract(SOURCE, "bool GatewayPort::enable_(", r"^}"),
)
write_mapped(
    BUILD / "gateway_port_join.inc",
    extract(SOURCE, "bool GatewayPort::join_bus_(", r"^}")
    + extract(SOURCE, "bool GatewayPort::retry_start_(", r"^}"),
)
write_mapped(
    BUILD / "gateway_join_limits.inc",
    extract(HEADER, "  static constexpr uint32_t JOIN_LIMIT_BITS =", r";\n")
    + extract(HEADER, "  static constexpr uint32_t JOIN_RETRY_MS =", r";\n"),
)
write_mapped(
    BUILD / "gateway_setup.inc",
    extract(SOURCE, "void CanGateway::setup()", r"^}")
    + extract(SOURCE, "void CanGateway::publish_ports_()", r"^}"),
)
write_mapped(
    BUILD / "gateway_retry_waiting.inc",
    extract(SOURCE, "void CanGateway::retry_waiting_ports_(", r"^}"),
)

# inject() is an IRAM ISR guard plus the flash-resident task body; one harness file holds both.
write_mapped(
    BUILD / "gateway_inject.inc",
    extract(SOURCE, "bool IRAM_ATTR GatewayPort::inject(", r"^}")
    + extract(SOURCE, "bool GatewayPort::inject_task_(", r"^}"),
)

for name in (
    "CanGatewayDecodeSensor",
    "CanGatewayDecodeBinarySensor",
    "CanGatewayDecodeTextSensor",
):
    write_mapped(
        BUILD / f"gateway_{name}.inc", extract(HEADER, f"class {name} :", r"^};")
    )

# Registration methods may be inline or out-of-line; exercise their production
# bodies in the observe-only RX glue variant, including pre-start state.
for name, signature in (
    ("subscribe", "void subscribe(uint32_t can_id,"),
    ("subscribe_all", "void subscribe_all(FrameCallbackFn fn,"),
    ("subscribe_consumer", "void subscribe_consumer(uint32_t can_id,"),
):
    if (
        f"  {signature}" in HEADER
        and "{" in HEADER.split(f"  {signature}", 1)[1].split("\n", 1)[0]
    ):
        method = extract(HEADER, f"  {signature}", r"^  }")
    else:
        method = extract(SOURCE, f"void GatewayPort::{name}(", r"^}").replace(
            "GatewayPort::", "", 1
        )
    write_mapped(BUILD / f"gateway_{name}.inc", method)

write_mapped(
    BUILD / "gateway_observation_state.inc",
    extract(
        HEADER,
        "  std::vector<FrameSubscriber> subscribers_;",
        r"^  bool observe_all_\{false\};",
    ),
)
for name in ("build_observation_", "drain_observations_"):
    write_mapped(
        BUILD / f"gateway_{name}.inc",
        extract(SOURCE, f"void GatewayPort::{name}(", r"^}"),
    )
write_mapped(
    BUILD / "gateway_consumer.inc",
    extract(HEADER, "class CanGatewayFrameConsumer {", r"^};")
    + extract(HEADER, "inline void can_gateway_consumer_trampoline(", r"^}"),
)

# Compile production health/TX accessors alongside setup/inject in the port harness.
write_mapped(
    BUILD / "gateway_health.inc",
    extract(HEADER, "  PortHealth health() const {", r"(?=^  uint8_t index\(\))"),
)

# S1 diagnostics fixture compiles the complete repository-owned entity/port
# declarations so setters, counter accessors and observation flags stay real.
write_mapped(
    BUILD / "gateway_diagnostics_declarations.inc",
    extract(
        HEADER, "struct TxSlot {", r"(?=^template<typename\.\.\. Ts> class DataPayload)"
    ),
)

for name, marker in (
    ("subscribe_qualified", "void GatewayPort::subscribe("),
    ("subscribe_all_qualified", "void GatewayPort::subscribe_all("),
    ("route_constructor", "GatewayRoute::GatewayRoute("),
    ("sensor_update", "void CanGatewaySensorHub::update()"),
    ("log_statistics", "void GatewayPort::log_statistics_("),
    ("log_id_arm", "void GatewayPort::arm_id_timings_log_()"),
    ("log_id_step", "void GatewayPort::log_id_timings_step_()"),
    ("gateway_loop", "void CanGateway::loop()"),
):
    write_mapped(BUILD / f"gateway_{name}.inc", extract(SOURCE, marker, r"^}"))
write_mapped(
    BUILD / "gateway_setup_priority.inc",
    extract(HEADER, "  static constexpr float SETUP_PRIORITY =", r";"),
)
