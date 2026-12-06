# HIL rig v2 — specification

The binding hardware/topology decision is HANDOVER §1.11. The executable
bring-up, selftest and ring contract is [`tests/hil/HIL.md`](../tests/hil/HIL.md).
The superseded three-C6/future-sequencer proposal is available in git history.

| Node | Board | Responsibility |
|---|---|---|
| 0 | Mr. Cyan, C6 | 12V USB-PD sink powers the rig; bus0 token source, bus1 return; LIN master |
| 1 | Mr. Yellow, C5 OBDC5 sample 2 | can_gateway can1→can2, C5 v2 HAL under explicit bench-only opt-in |
| 3 | Mr. Purple, classic ESP32 | native TWAI receive→stock MCP2515 transmit; LIN0 slave |
| — | Mr. White, S3 | registered only; no CAN |

Three 125kbps two-node segments: Cyan.bus0↔Yellow.bus0,
Yellow.bus1↔Purple.bus0, Purple.bus1↔Cyan.bus1. Beacon IDs are
`0x0C0 + node*2 + bus`; node2 remains reserved. Beacons are segment-local.
CAN token return and the matching Purple LIN lap echo are both required to
advance. Level-state retransmission repairs a lost frame on the next cycle.

Identity is MAC-based. The front-hub boards are foreign and cannot be flash or
reset targets. Purple's CP2102 serial `0001` is only a candidate: the single
rear-hub bridge must pass a chip-MAC read before mutation. See ports.py.

Cyan's GPIO0/21/22 are exclusively FUSB302 interrupt/I2C, through the shared
`cyan_power.yaml` package. It requests a fixed 12V/2A ceiling. Its selftest
never probes SD. Yellow's GPIO9 AWAKE enables its CAN/SD domain before setup;
its console is USB-Serial-JTAG because CAN2 occupies UART0. The sample's CAN1
requires an external 120Ω termination; KL30 is disconnected, so rail is n/a.

Purple has no WS2812: LED is n/a and state is reported on the console. Cyan and
Yellow use identity hues, brightness for state and strictly less than 40%.
No phased STATUS/coordinator protocol is implemented by R1.

R1 is bench-pending. C1 supplies `allow_unverified_hal`, C2 validates bus-off
recovery/slot tracking on both Yellow ports, B1 establishes wiring/selftest,
and B2 establishes the first green ring baseline. C3 enables C5 only after
those gates. The old ring's 19.4 laps/s is not a rig-v2 requirement.

The native GPIO echo and bounded MCP2515 fault-confinement probe qualify
transceivers independently of topology. Failed/unproven transceiver gates
exclude the affected port and its peer references from any wiring verdict.
The report must retain reach failures, missing measurements and partial-run
scope rather than presenting them as PASS.

The earlier proposed rule-engine/isotp/negative-control sequence, dual-LIN
listener evidence, SD stress/collection and ISR-entry→forward-call measurement
remain separate unimplemented work. R1 does not close those P9 ledger items.
