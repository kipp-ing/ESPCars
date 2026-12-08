"""Check real ELF section accounting, deltas and unavailable-build handling."""

import struct

import pytest

from script import size_delta


def elf32(directory, *, machine=243, extra=0, array_kind=14):
    """Minimal ELF32 with code/data, BSS, RTC, padding and a heap-end marker."""
    directory.mkdir(parents=True, exist_ok=True)
    sections = [
        ("", 0, 0, 0),
        (".dram0.data", 1, 3, 12 + extra),
        (".dram0.bss", 8, 3, 48),
        (".noinit", 8, 3, 4),
        (".iram0.vectors", 1, 6, 8),
        (".iram0.text", 1, 6, 32),
        (".flash.text", 1, 6, 64),
        (".flash.rodata", 1, 2, 16),
        (".flash.init_array", array_kind, 3, 8),
        (".rtc.data", 1, 3, 4),
        (".dram0.heap_start", 8, 3, 8000),
        (".iram0.text_end", 8, 3, 4),
        (".flash_rodata_dummy", 8, 3, 65536),
        (".debug_info", 1, 0, 200),
        (".shstrtab", 3, 0, 0),
    ]
    names = bytearray(b"\0")
    offsets = {}
    for name, *_ in sections:
        offsets[name] = len(names)
        names.extend(name.encode() + b"\0")
    data = bytearray(52)
    headers = bytearray()
    for name, kind, flags, size in sections:
        offset = len(data)
        if name == ".shstrtab":
            size = len(names)
            data.extend(names)
        elif kind != 8:
            data.extend(bytes(size))
        headers.extend(
            struct.pack("<10I", offsets[name], kind, flags, 0, offset, size, 0, 0, 1, 0)
        )
    start = len(data)
    data.extend(headers)
    struct.pack_into(
        "<16sHHIIIIIHHHHHH",
        data,
        0,
        b"\x7fELF\x01\x01\x01" + bytes(9),
        2,
        machine,
        1,
        0,
        0,
        start,
        0,
        52,
        0,
        0,
        40,
        len(sections),
        len(sections) - 1,
    )
    (directory / "firmware.elf").write_bytes(data)
    return directory


@pytest.mark.parametrize("machine", [94, 243])
@pytest.mark.parametrize("array_kind", [14, 15, 16])
def test_static_ram_excludes_rtc_padding_and_heap_but_flash_includes_initialized_ram(
    tmp_path, machine, array_kind
):
    size = size_delta.read_sizes(
        elf32(tmp_path, machine=machine, array_kind=array_kind)
    )
    assert (size.dram, size.iram, size.flash) == (64, 40, 144)


@pytest.mark.parametrize("extra", [-8, 0, 100000])
def test_cli_growth_shrinkage_and_summary_are_measurements_not_failures(
    tmp_path, monkeypatch, capsys, extra
):
    base = elf32(tmp_path / "base/build")
    head = elf32(tmp_path / "head/.pioenvs/node", extra=extra)
    summary = tmp_path / "summary.md"
    summary.write_text("Existing summary\n")
    monkeypatch.setenv("GITHUB_STEP_SUMMARY", str(summary))
    assert (
        size_delta.main([str(base.parent), str(head.parent.parent), "--label", "demo"])
        == 0
    )
    output = capsys.readouterr().out
    assert f"| demo | DRAM | 64 | {64 + extra} | {extra:+d} |" in output
    assert f"| demo | FLASH | 144 | {144 + extra} | {extra:+d} |" in output
    assert "| demo | IRAM | 40 | 40 | +0 |" in output
    assert summary.read_text() == "Existing summary\n\n" + output


@pytest.mark.parametrize("state", ["missing", "ambiguous", "corrupt", "wrong-machine"])
def test_unavailable_build_is_an_error_not_zero(tmp_path, capsys, state):
    base = elf32(tmp_path / "base")
    head = tmp_path / "head"
    if state == "ambiguous":
        elf32(head / "one")
        elf32(head / "two")
    elif state == "corrupt":
        head.mkdir()
        (head / "firmware.elf").write_bytes(b"not an ELF")
    elif state == "wrong-machine":
        elf32(head, machine=62)
    with pytest.raises(SystemExit) as error:
        size_delta.main([str(base), str(head)])
    assert error.value.code == 2
    assert "size-delta:" in capsys.readouterr().err


def test_incompatible_architectures_are_not_compared(tmp_path):
    with pytest.raises(ValueError, match="architectures differ"):
        size_delta.table(
            size_delta.read_sizes(elf32(tmp_path / "base")),
            size_delta.read_sizes(elf32(tmp_path / "head", machine=94)),
            "demo",
        )
