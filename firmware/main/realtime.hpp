#pragma once
#include "esp_err.h"
#include <cstdint>
#include <span>

namespace diag {
enum class Reply { waiting, playing, failed, finished };
esp_err_t start_dialogue();
std::span<int16_t> recording();
void prepare_turn();
void submit(size_t samples);
Reply reply_state();
esp_err_t begin_playback(float gain_db);
esp_err_t write_playback(std::span<const int16_t> pcm);
esp_err_t end_playback();
}
