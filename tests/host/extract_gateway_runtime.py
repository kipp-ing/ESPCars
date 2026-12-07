"""Extract only repository-owned runtime code, following the RulePatch pattern."""

from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[2]
BUILD = ROOT / "tests/host/build"
HEADER = (ROOT / "components/can_gateway/can_gateway.h").read_text()
SOURCE = (ROOT / "components/can_gateway/can_gateway.cpp").read_text()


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
    ("gateway_cyclic.inc", "class CyclicSend {"),
    ("gateway_inject_action.inc", "template<typename... Ts>\nclass InjectAction :"),
    ("gateway_data_payload.inc", "template<typename... Ts> class DataPayload {"),
):
    (BUILD / filename).write_text(extract(HEADER, marker, r"^};"))

(BUILD / "gateway_mark_observed.inc").write_text(
    extract(HEADER, "  void mark_observed() {", r"\}")
)

for name, signature in (
    ("owns_slot_", "bool owns_slot_(const TxSlot *slot) const {"),
    ("release_slot", "void release_slot_(TxSlot *slot) {"),
    ("rx_taps_active_", "bool rx_taps_active_() const {"),
    ("run_rx_taps_", "void run_rx_taps_(uint32_t can_id,"),
):
    marker = f"  CAN_GATEWAY_CORE_INLINE {signature}"
    (BUILD / f"gateway_{name}.inc").write_text(extract(HEADER, marker, r"^  }"))

(BUILD / "gateway_route_less.inc").write_text(
    extract(
        SOURCE,
        "  GatewayRoute *route = this->route_out_;",
        r"(?=^  // These three gates)",
    )
)

for name, marker in (
    ("switch_write", "void CanGatewaySwitch::write_state("),
    ("port_start", "bool GatewayPort::start_("),
    ("offload", "void GatewayPort::try_hw_filter_offload_("),
    ("inject", "bool GatewayPort::inject("),
    ("port_loop", "void GatewayPort::loop_("),
    ("setup", "void CanGateway::setup()"),
    ("tx_done", "void IRAM_ATTR GatewayPort::handle_tx_done_isr("),
    ("rx", "void IRAM_ATTR GatewayPort::handle_rx_isr()"),
    ("observe_frame", "void IRAM_ATTR GatewayPort::observe_frame_("),
    ("receive_staging", "void IRAM_ATTR GatewayPort::receive_into_staging_("),
    ("tap_shed", "void IRAM_ATTR GatewayPort::tap_shed_frame_()"),
    ("state_change", "void IRAM_ATTR GatewayPort::handle_state_change_isr("),
    ("reclaim", "void IRAM_ATTR GatewayPort::reclaim_orphan_("),
    ("decode_sensor", "void CanGatewayDecodeSensor::on_frame("),
    ("decode_binary", "void CanGatewayDecodeBinarySensor::on_frame("),
    ("decode_text", "void CanGatewayDecodeTextSensor::on_frame("),
):
    (BUILD / f"gateway_{name}.inc").write_text(extract(SOURCE, marker, r"^}"))

for name in (
    "CanGatewayDecodeSensor",
    "CanGatewayDecodeBinarySensor",
    "CanGatewayDecodeTextSensor",
):
    (BUILD / f"gateway_{name}.inc").write_text(
        extract(HEADER, f"class {name} :", r"^};")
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
    (BUILD / f"gateway_{name}.inc").write_text(method)

(BUILD / "gateway_observation_state.inc").write_text(
    extract(HEADER, "  std::vector<FrameSubscriber> subscribers_;", r"(?=^#endif)")
)
for name in ("build_observation_", "drain_observations_"):
    (BUILD / f"gateway_{name}.inc").write_text(
        extract(SOURCE, f"void GatewayPort::{name}(", r"^}")
    )
(BUILD / "gateway_consumer.inc").write_text(
    extract(HEADER, "class CanGatewayFrameConsumer {", r"^};")
    + extract(HEADER, "inline void can_gateway_consumer_trampoline(", r"^}")
)

# Compile production health/TX accessors alongside setup/inject in the port harness.
(BUILD / "gateway_health.inc").write_text(
    extract(HEADER, "  PortHealth health() const {", r"(?=^  uint8_t index\(\))")
)

# S1 diagnostics fixture compiles the complete repository-owned entity/port
# declarations so setters, counter accessors and observation flags stay real.
(BUILD / "gateway_diagnostics_declarations.inc").write_text(
    extract(
        HEADER, "struct TxSlot {", r"(?=^template<typename\.\.\. Ts> class DataPayload)"
    )
)

for name, marker in (
    ("subscribe_qualified", "void GatewayPort::subscribe("),
    ("subscribe_all_qualified", "void GatewayPort::subscribe_all("),
    ("route_constructor", "GatewayRoute::GatewayRoute("),
    ("rx", "void IRAM_ATTR GatewayPort::handle_rx_isr()"),
    ("observe_frame", "void IRAM_ATTR GatewayPort::observe_frame_("),
    ("receive_staging", "void IRAM_ATTR GatewayPort::receive_into_staging_("),
    ("tap_shed", "void IRAM_ATTR GatewayPort::tap_shed_frame_()"),
    ("sensor_update", "void CanGatewaySensorHub::update()"),
    ("log_statistics", "void GatewayPort::log_statistics_("),
    ("log_id_step", "void GatewayPort::log_id_timings_step_()"),
    ("gateway_loop", "void CanGateway::loop()"),
):
    (BUILD / f"gateway_{name}.inc").write_text(extract(SOURCE, marker, r"^}"))
(BUILD / "gateway_setup_priority.inc").write_text(
    extract(HEADER, "  static constexpr float SETUP_PRIORITY =", r";")
)
