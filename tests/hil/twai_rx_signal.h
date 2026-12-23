#pragma once
// Bench only: the GPIO matrix input of a TWAI controller; ESP-IDF 6 moved the table.
#include "esp_idf_version.h"
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
#include "hal/twai_periph.h"
#define TWAI_RX_SIGNAL(controller) (twai_periph_signals[controller].rx_sig)
#else
#include "soc/twai_periph.h"
#define TWAI_RX_SIGNAL(controller) (twai_controller_periph_signals.controllers[controller].rx_sig)
#endif
