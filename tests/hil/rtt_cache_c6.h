#pragma once
// See rtt_cache_c6.yaml. ESP32-C6 only.
#include "ring_rtt.h"
#include "soc/extmem_reg.h"
#include "soc/soc.h"

namespace hil {

inline uint32_t rtt_cache_c6_ifill() { return REG_READ(EXTMEM_L1_IBUS_ACS_NXTLVL_CNT_REG); }
inline uint32_t rtt_cache_c6_dfill() { return REG_READ(EXTMEM_L1_DBUS_ACS_NXTLVL_CNT_REG); }

// Free-running: enabled once, never cleared; RingRtt takes 32-bit modular deltas.
inline void rtt_cache_c6_install() {
  REG_SET_BIT(EXTMEM_L1_CACHE_ACS_CNT_CTRL_REG, EXTMEM_L1_IBUS_CNT_ENA | EXTMEM_L1_DBUS_CNT_ENA);
  ring_rtt.probe[0] = rtt_cache_c6_ifill;
  ring_rtt.probe[1] = rtt_cache_c6_dfill;
}

}  // namespace hil
