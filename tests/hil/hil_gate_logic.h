#pragma once
#include <cstdint>

namespace hil {
// Values match the machine-readable selftest gate protocol.
// A plateau needs two samples separated by >=50ms, not a single TEC=128 crossing.
inline uint8_t mcp_echo_verdict(bool valid_spi, uint8_t tec_before, uint8_t tec, uint8_t eflg, uint8_t txctrl,
                                bool txbo_seen) {
  if (!valid_spi)
    return 3;
  if (txbo_seen || (eflg & 0x20))
    return 2;
  if (!(txctrl & 0x08) && tec == 0 && !(txctrl & 0x70) && !(eflg & 0x3F))
    return 1;
  if ((txctrl & 0x08) && tec_before == 128 && tec == 128 && (eflg & 0x10))
    return 1;
  if ((txctrl & 0x08) && tec == 0)
    return 2;
  return 3;
}
}  // namespace hil
