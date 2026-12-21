"""S3 structural acceptance checks over production ISO-TP declarations and calls."""

from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[2] / "components/isotp"


def _code(path):
    return re.sub(r"/\*.*?\*/|//[^\n]*", "", path.read_text(), flags=re.DOTALL)


def _body(source, signature):
    start = source.index("{", source.index(signature))
    depth = 1
    end = start + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start + 1 : end - 1]


def test_inject_has_one_choke_point_and_three_callers():
    source = _code(ROOT / "isotp.cpp")
    all_code = "\n".join(_code(p) for p in ROOT.iterdir() if p.suffix in {".cpp", ".h"})
    assert len(re.findall(r"\binject\s*\(", all_code)) == 1
    choke = _body(source, "bool IsoTpProtocol::inject_frame_(")
    assert re.search(
        r"return\s+this->port_->tx_ready\(\)\s*&&\s*"
        r"this->port_->inject\(this->tx_id_,\s*this->extended_,\s*false,\s*frame.data,\s*frame.dlc\);",
        choke,
    )
    assert len(re.findall(r"this->inject_frame_\s*\(", all_code)) == 3
    assert (
        _body(source, "void IsoTpProtocol::handle_frame_(").count(
            "this->inject_frame_(out)"
        )
        == 1
    )
    loop = _body(source, "void IsoTpProtocol::process_(")
    assert loop.count("this->inject_frame_(this->pending_fc_)") == 1
    assert loop.count("this->inject_frame_(frame)") == 1


def test_no_cancel_call_or_aborted_report_as_is():
    # D1, kept and documented (#184): a behavior change must invert this assertion, do not delete
    header = _code(ROOT / "isotp.h")
    source = _code(ROOT / "isotp.cpp")
    core = _code(ROOT / "isotp_core.h")
    all_code = header + source + core
    assert not re.search(r"(?:\.|->)\s*(?:abort|reset)\s*\(\s*\)", all_code)
    protocol = _body(header, "class IsoTpProtocol :")
    assert not re.search(r"\b(?:abort|cancel|reset)\s*\(", protocol)
    # Only the unused no-argument core abort assigns ABORTED. Its string label is harmless.
    no_arg_abort = _body(core, "void abort()")
    assert "this->error_ = IsoTpError::ABORTED;" in no_arg_abort
    assert "IsoTpError::ABORTED" not in core.replace(no_arg_abort, "")
    assert "IsoTpError::ABORTED" not in header
    assert source.count("IsoTpError::ABORTED") == 1
    assert "case IsoTpError::ABORTED:" in source


def test_receiver_never_encodes_wait():
    core = _code(ROOT / "isotp_core.h")
    source = _code(ROOT / "isotp.cpp")
    rx = _body(core, "class RxTransfer")
    assert "FlowStatus::FLOW_STATUS_WAIT" not in rx
    assert "FlowStatus::FLOW_STATUS_WAIT" not in source
    # All actual receiver encoder calls request CTS or OVFLW; no forwarding arbitrary status.
    calls = re.findall(r"encode_flow_control\(cfg,\s*FlowStatus::(\w+),", rx)
    assert sorted(calls) == [
        "FLOW_STATUS_BUFFER_OVERFLOW",
        "FLOW_STATUS_CONTINUE",
        "FLOW_STATUS_CONTINUE",
    ]
    assert len(re.findall(r"\bencode_flow_control\s*\(", rx)) == 3
