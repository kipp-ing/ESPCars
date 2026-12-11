"""Small disassemblies with transitive flash calls and unresolved calls."""

import sys

import pytest

from script import isr_flash_calls
from script.isr_flash_calls import check_calls

# Deliberately give flash the lower address. The section, not the address
# prefix, determines whether a target can run with the cache disabled.
HEADERS = """
Sections:
Idx Name          Size      VMA       LMA       File off  Algn
  0 .iram0.text   00000100  00002000  00002000  00001000  2**2
  1 .flash.text   00000100  00001000  00001000  00002000  2**2
"""

RISCV = """
Disassembly of section .iram0.text:

00002000 <esphome::can_gateway::on_rx_done_cb(void*)>:
    2000: 040000ef    jal 2040 <driver_helper()>
    2004: 00008067    ret

00002040 <driver_helper()>:
    2040: fffff097    auipc ra,0xfffff
    2044: fc0080e7    jalr -64(ra) # {target} <std::atomic<bool>::load(std::memory_order) const>
    2048: 9782        jalr a5
    204a: 8082        ret

00002060 <esphome::can_gateway::GatewayPort::inject()>:
    2060: 00051463    bnez a0,2068 <esphome::can_gateway::GatewayPort::inject()+0x8>
    2064: 0000006f    j 1010 <esphome::can_gateway::GatewayPort::inject_task_()>
    2068: 8082        ret
"""

XTENSA = """
Disassembly of section .iram0.text:

00002000 <esphome::can_gateway::GatewayPort::inject()>:
    2000: 000405    call8 2040 <driver_helper()>
    2003: f01d      retw.n

00002040 <driver_helper()>:
    2040: 000005    call0 {target} <std::atomic<bool>::load(std::memory_order) const>
    2043: 000ae0    callx8 a10
    2046: 000006    j 2040 <driver_helper()>
"""


@pytest.mark.parametrize(
    ("disassembly", "root", "site", "unresolved_site"),
    [
        (RISCV, "esphome::can_gateway::on_rx_done_cb(void*)", 0x2044, 0x2048),
        (XTENSA, "esphome::can_gateway::GatewayPort::inject()", 0x2040, 0x2043),
    ],
    ids=["riscv", "xtensa"],
)
@pytest.mark.parametrize("target", [0x2080, 0x1000], ids=["pass", "fail"])
def test_flash_call_graph(disassembly, root, site, unresolved_site, target):
    findings, rom_calls, unresolved = check_calls(
        HEADERS, disassembly.format(target=f"{target:x}")
    )
    assert rom_calls == []
    assert unresolved == [("driver_helper()", unresolved_site)]
    if target == 0x2080:
        assert findings == []
    else:
        (finding,) = findings
        assert finding.site == site
        assert finding.address == target
        assert finding.chain == (
            root,
            "driver_helper()",
            "std::atomic<bool>::load(std::memory_order) const",
        )


XTENSA_LITERAL_HEADERS = """
Sections:
Idx Name          Size      VMA       LMA       File off  Algn
  0 .iram0.text   00000100  40082000  40082000  00001000  2**2
  1 .flash.text   00000100  400d0000  400d0000  00002000  2**2
"""

XTENSA_LITERAL = """
Disassembly of section .iram0.text:

40082000 <esphome::can_gateway::on_rx_done_cb(void*)>:
    40082000: fce881  l32r a8, 40082080 <literal_pool+0x4> ({target:x} <callee()>)
    40082003: 0008e0  callx8 a8
    40082006: fce881  l32r a8, 40082080 <literal_pool+0x4> (400d0000 <callee()>)
    40082009: 0888    l32i.n a8, a8, 0
    4008200b: 0008e0  callx8 a8
    4008200e: f01d    retw.n
"""


@pytest.mark.parametrize(
    ("target", "flash"),
    [(0x400D0000, True), (0x4000C44C, False), (0x40070000, False)],
    ids=["flash", "esp32-rom", "sectionless-below-iram"],
)
def test_xtensa_literal_call(target, flash, monkeypatch, capsys):
    disassembly = XTENSA_LITERAL.format(target=target)
    findings, rom_calls, unresolved = check_calls(XTENSA_LITERAL_HEADERS, disassembly)
    monkeypatch.setattr(
        sys,
        "argv",
        ["isr_flash_calls.py", "--verbose", "--objdump", "objdump", "fixture.elf"],
    )
    monkeypatch.setattr(
        isr_flash_calls.subprocess,
        "check_output",
        lambda command, **kwargs: (
            XTENSA_LITERAL_HEADERS if "-h" in command else disassembly
        ),
    )
    assert isr_flash_calls.main() == int(flash)
    output = capsys.readouterr().out
    category = "Flash" if flash else "ROM"
    assert f"{category} call at 0x40082003 to {target:#x}" in output
    assert (
        "Unresolved indirect call at 0x4008200b: esphome::can_gateway::on_rx_done_cb(void*)"
        in output
    )
    assert "Note: 1 unresolved indirect call(s)" in output
    assert unresolved == [("esphome::can_gateway::on_rx_done_cb(void*)", 0x4008200B)]
    if flash:
        (call,) = findings
        assert rom_calls == []
    else:
        (call,) = rom_calls
        assert findings == []
    assert call.site == 0x40082003
    assert call.address == target
    assert call.chain == ("esphome::can_gateway::on_rx_done_cb(void*)", "callee()")
