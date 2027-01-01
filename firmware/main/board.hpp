#pragma once
#include "driver/i2c_master.h"
#include "audio_frame.hpp"
#include <span>

namespace diag {
esp_err_t amplifier(bool enabled);
esp_err_t run_audio(i2c_master_bus_handle_t bus, bool with_tone);
esp_err_t start_capture(i2c_master_bus_handle_t bus);
void stop_capture();
unsigned dropped_blocks();
esp_err_t read_frames(std::span<Frame> frames);
esp_err_t show(uint32_t rgb);
// The permit and interrupt callbacks arbitrate locally under the PA lock.
esp_err_t begin_playback(float gain_db, bool (*permit)());
esp_err_t write_playback(std::span<const int16_t> pcm, size_t& accepted);
esp_err_t end_playback();
enum class PlaybackMute { rejected, already_silent, amplifier_off, failed };
PlaybackMute silence_playback(bool (*admit)());
unsigned playback_position_ms();
}
