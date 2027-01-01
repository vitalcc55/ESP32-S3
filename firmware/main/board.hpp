#pragma once
#include "driver/i2c_master.h"
#include "measurements.hpp"

namespace diag {
esp_err_t amplifier(bool enabled);
esp_err_t run_audio(i2c_master_bus_handle_t bus, bool with_tone);
esp_err_t start_capture(i2c_master_bus_handle_t bus);
void stop_capture();
unsigned dropped_blocks();
esp_err_t read_frames(std::span<Frame> frames);
esp_err_t show(uint32_t rgb);
esp_err_t listen(i2c_master_bus_handle_t bus);
}
