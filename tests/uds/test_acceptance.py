"""Spec acceptance (docs/uds-spec.md) through production validation, codegen and the fictional mini catalog."""

from dataclasses import replace
import re
import struct
import subprocess
import sys
import zlib

import pytest

from esphome.components.uds import sensor as uds_sensor
import esphome.config_validation as cv
from esphome.const import PlatformFramework

from .common import REPO_ROOT, _load, load_catalog_module
from .glue import (
    MINI_PATH,
    bind,
    catalog,
    hub,
    partition_catalog,
    run_entity_final_validate,
    run_hub_final_validate,
    sensor_entry,
    setup_c6,
    validate,
    validate_sensor,
)


def test_send_has_one_production_call_site():
    # Headers too: an isotp_->send in an inline function would bypass send_request_ as surely.
    uds = REPO_ROOT / "components/uds"
    sources = "\n".join(
        path.read_text() for path in sorted(uds.glob("*.cpp")) + sorted(uds.glob("*.h"))
    )
    sources = re.sub(r"/\*.*?\*/|//[^\n]*", "", sources, flags=re.DOTALL)
    assert len(re.findall(r"\bisotp_\s*->\s*send\s*\(", sources)) == 1
    choke = sources.split("UdsHub::SendResult UdsHub::send_request_(", 1)[1]
    choke = choke.split("UdsHub::SendResult UdsHub::send_group_(", 1)[0]
    assert len(re.findall(r"\bisotp_\s*->\s*send\s*\(", choke)) == 1


SESSION_SECURITY = re.compile(r"\b(?:GROUP_FLAG_NEEDS_\w+|\w*security_level\w*)")
# A bit test on any `...flags` value, and its right-hand operand, parentheses before it skipped.
FLAG_TEST = re.compile(r"\w*flags\s*(?:&(?!=)|>>)[\s(]*(\w+)")


def test_session_security_flags_enforced():
    # Inverted D3 pin: runtime must use both flags to refuse guarded groups.
    sources = sorted((REPO_ROOT / "components/uds").glob("*.cpp")) + sorted(
        (REPO_ROOT / "components/uds").glob("*.h")
    )
    runtime_uses = []
    for path in sources:
        source = re.sub(r"/\*.*?\*/|//[^\n]*", "", path.read_text(), flags=re.DOTALL)
        uses = SESSION_SECURITY.findall(source)
        if path.name == "uds_catalog.h":
            assert sorted(uses) == [
                "GROUP_FLAG_NEEDS_SECURITY",
                "GROUP_FLAG_NEEDS_SESSION",
                "group_security_level",
            ], uses
        else:
            runtime_uses.extend(uses)
        # Retain the original named-mask guard, including the reader's shift by 8.
        for operand in FLAG_TEST.findall(source):
            if path.name == "uds_catalog.h" and operand == "8":
                continue
            assert re.fullmatch(r"[A-Z]+_FLAG_[A-Z_]+", operand), (path.name, operand)
    assert "GROUP_FLAG_NEEDS_SESSION" in runtime_uses
    assert "GROUP_FLAG_NEEDS_SECURITY" in runtime_uses


def test_reader_refuses_sid_request_disagreement():
    dcat = load_catalog_module()
    blob = bytearray(MINI_PATH.read_bytes())
    (groups_off,) = struct.unpack_from("<I", blob, 0x1C)
    (req_off,) = struct.unpack_from("<I", blob, groups_off + 4)
    blob[req_off] = 0x2E
    struct.pack_into("<I", blob, 0x10, zlib.crc32(blob[64:]))
    with pytest.raises(dcat.FormatError, match="sid 0x22 != first request byte"):
        dcat.read_catalog(bytes(blob))


def expanded_mini(tmp_path, name_size):
    dcat = load_catalog_module()
    cat = dcat.read_catalog(MINI_PATH.read_bytes())
    ecu = replace(cat.ecus[0], name="MINI" + "x" * name_size)
    path = tmp_path / "mini-expanded.dcat"
    path.write_bytes(dcat.write_catalog(replace(cat, ecus=(ecu,))))
    return path


def test_partition_smaller_than_mini_blob_rejected(set_core_config, tmp_path):
    setup_c6(set_core_config)
    path = expanded_mini(tmp_path, 5000)
    assert path.stat().st_size > 4096
    with pytest.raises(
        cv.Invalid, match=r"does not fit a 4096-byte partition.*Raise 'size:'"
    ):
        validate(hub(catalog=partition_catalog(str(path), size=4096)))


@pytest.mark.parametrize("name_size, warns", [(1, False), (70000, True)])
def test_large_mini_embed_warning(set_core_config, tmp_path, caplog, name_size, warns):
    setup_c6(set_core_config)
    path = expanded_mini(tmp_path, name_size)
    assert (path.stat().st_size > 65536) == warns
    validate(hub(catalog=catalog(str(path))))
    messages = [r.message for r in caplog.records if "embedding a" in r.message]
    assert len(messages) == int(warns)
    if warns:
        assert str(path.stat().st_size) in messages[0]
        assert "Prefer 'partition:'" in messages[0]


def test_multi_mini_requires_ecu(set_core_config):
    setup_c6(set_core_config)
    config = validate(hub(catalog=catalog("fixtures/mini-multi.dcat")))
    with pytest.raises(cv.Invalid, match="ecu:") as error:
        run_hub_final_validate(config)
    assert "MINI" in str(error.value)
    assert "MINI_SECOND" in str(error.value)


def test_ambiguous_mini_field_names_both_groups(set_core_config, tmp_path):
    setup_c6(set_core_config)
    dcat = load_catalog_module()
    cat = dcat.read_catalog(MINI_PATH.read_bytes())
    ecu = cat.ecus[0]
    first, second, *rest = ecu.groups
    duplicate = first.fields[0].name
    second = replace(
        second, fields=(replace(second.fields[0], name=duplicate), *second.fields[1:])
    )
    path = tmp_path / "mini-ambiguous.dcat"
    path.write_bytes(
        dcat.write_catalog(
            replace(cat, ecus=(replace(ecu, groups=(first, second, *rest)),))
        )
    )
    with pytest.raises(cv.Invalid, match="service:") as error:
        bind(duplicate, hub_file=str(path), update_interval="never")
    for name in (first.name, second.name, "0x0101", "0x0102"):
        assert name in str(error.value)


@pytest.mark.parametrize(
    "service, reason",
    [
        (0xFFFF, r"at most 65534"),
        # the DID string is looked up, and NO_INDEX (0xFFFF, the routine's "not a DID") never matches
        ("0xFFFF", r"no group in ECU 'MINI' reads DID 0xFFFF"),
    ],
)
def test_reserved_did_refused(set_core_config, service, reason):
    setup_c6(set_core_config)
    with pytest.raises(cv.Invalid, match=reason):
        bind("DT_Mini_Voltage_Maximum_Cell", service=service)


def test_group_request_thirty_three_bytes_refused(set_core_config, tmp_path):
    setup_c6(set_core_config)
    dcat = load_catalog_module()
    cat = dcat.read_catalog(MINI_PATH.read_bytes())
    ecu = cat.ecus[0]
    first = replace(ecu.groups[0], request=b"\x22" + b"\x01" * 32)
    path = tmp_path / "mini-request-33.dcat"
    path.write_bytes(
        dcat.write_catalog(
            replace(cat, ecus=(replace(ecu, groups=(first, *ecu.groups[1:])),))
        )
    )
    config = validate(hub(catalog=catalog(str(path))))
    entity = validate_sensor(
        sensor_entry(field=first.fields[0].name, update_interval="never")
    )
    with pytest.raises(cv.Invalid, match="33-byte request.*at most 32"):
        run_entity_final_validate(entity, config)


def test_static_raw_thirty_three_bytes_refused(set_core_config):
    setup_c6(set_core_config)
    from esphome.automation import ACTION_REGISTRY

    schema = ACTION_REGISTRY["uds.raw"].schema
    schema({"id": "bms", "data": [0x22] * 32})
    with pytest.raises(cv.Invalid, match="length of value must be at most 32"):
        schema({"id": "bms", "data": [0x22] * 33})


@pytest.mark.parametrize(
    "platform, reason",
    [
        (
            PlatformFramework.ESP32_ARDUINO,
            r"only available with framework\(s\) esp-idf",
        ),
        (PlatformFramework.ESP8266_ARDUINO, r"only available on .*esp32"),
    ],
)
def test_unsupported_platform_refused(set_core_config, platform, reason):
    set_core_config(platform)
    with pytest.raises(cv.Invalid, match=reason):
        validate(hub())


@pytest.fixture(scope="module")
def generated_uds(tmp_path_factory):
    """Generate both compile fixtures under a private root, never the repo's .esphome/build.

    The repo's build directories are the ones a real compile of these fixtures uses; generating
    into them from pytest would race such a compile. The private root links the repo's
    `components/` and `tests/` and is otherwise empty, so no git checkout is needed either.
    """
    builder = _load(
        "uds_test_build_components", REPO_ROOT / "script/test_build_components.py"
    )
    root = tmp_path_factory.mktemp("uds_codegen")
    for name in ("components", "tests"):
        (root / name).symlink_to(REPO_ROOT / name, target_is_directory=True)
    for target in (
        "tests/components/uds/test.esp32-c6-idf.yaml",
        "tests/components/uds/test-partition.esp32-c6-idf.yaml",
    ):
        wrapper = builder.compose(target, root=root)
        result = subprocess.run(
            [
                sys.executable,
                "-m",
                "esphome",
                "compile",
                str(wrapper),
                "--only-generate",
            ],
            cwd=root,
            capture_output=True,
            text=True,
            check=False,
        )
        assert result.returncode == 0, result.stdout + result.stderr
        assert builder.build_path(target, root=root).is_relative_to(root)
    return root / ".esphome/build"


def test_codegen_uses_canonical_names(generated_uds):
    source = (generated_uds / "uds-esp32-c6/src/main.cpp").read_text()
    assert re.search(
        r'add_sensor_binding\("DT_Mini_Voltage", "DT_Mini_Voltage_Maximum_Cell", 0, 10000,',
        source,
    )
    assert re.search(
        r'add_text_binding\("DT_Mini_VIN", "PRES_Mini_VIN_4Byte", 0, 0,', source
    )
    for name in ("DT_Mini_Voltage", "DT_Mini_Serial", "RT_Mini_Routine_Start"):
        assert f'set_group("{name}")' in source
    crc = struct.unpack_from("<I", MINI_PATH.read_bytes(), 0x10)[0]
    assert f"mini->set_expected_crc({crc});" in source
    # File-scope buffers are sized per hub and installed before either binding platform runs.
    for name, element, length, count in (
        ("binding", "uds::UdsBinding", r"12", 12),
        ("text", "char", r"5 \* uds::UDS_TEXT_SLOT_CAP", 5),
        ("poll", "uds::PollEntry", r"5", 5),
    ):
        storage = re.search(rf"static {element} (\w+)\[{length}\];", source)
        assert storage
        init = source.index(f"mini->set_{name}_storage({storage[1]}, {count});")
        assert init < source.index("mini->add_sensor_binding(")
        assert init < source.index("mini->add_text_binding(")
    assert re.search(r"-> uds::UdsRawPayload\s*\{", source)
    for counter in (*uds_sensor.COUNTERS, uds_sensor.CONF_LAST_NRC):
        assert f"->set_{counter}_sensor(" in source


def test_codegen_wires_polling_action_and_raw_response(generated_uds):
    source = (generated_uds / "uds-esp32-c6/src/main.cpp").read_text()
    assert "::mini->set_polling(false);" in source
    assert "::mini->set_polling(static_cast<bool>(true));" in source
    assert "mini_active->add_on_raw_response_callback(" in source
    assert "[](isotp::MessageView x)" in source


def test_shared_partition_emitted_once(generated_uds):
    path = generated_uds / "uds-partition-esp32-c6/partitions.csv"
    rows = [
        line.split(",")
        for line in path.read_text().splitlines()
        if not line.startswith("#")
    ]
    diag = [[cell.strip() for cell in row] for row in rows if row[0].strip() == "diag"]
    assert len(diag) == 1
    assert diag[0][1] == "data"
    assert diag[0][2] in ("0x06", "0x6", "6")
    assert int(diag[0][4], 0) == 0x40000
