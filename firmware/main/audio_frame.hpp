#pragma once
#include <array>
#include <cstdint>

namespace diag {
constexpr unsigned sample_rate = 16000;
// One physical ES7210 frame: two 32-bit I²S slots read as four 16-bit lanes.
using Frame = std::array<int16_t, 4>;
}
