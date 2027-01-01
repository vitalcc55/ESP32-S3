#pragma once
#include "driver/i2c_master.h"

namespace diag {
esp_err_t initialize_voice_frontend();
// A null key selects local capture without a cloud session.
esp_err_t listen(i2c_master_bus_handle_t bus, const char* realtime_key);
}
