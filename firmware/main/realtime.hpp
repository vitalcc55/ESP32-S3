#pragma once
#include "esp_err.h"
#include <cstdint>
#include <span>

namespace diag {
enum class Reply { waiting, playing, failed, finished };
esp_err_t start_dialogue();
std::span<int16_t> recording();
void submit(size_t samples);
Reply reply_state();
esp_err_t play(std::span<const int16_t> pcm);
}
