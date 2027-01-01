#pragma once

#include <array>
#include <cmath>
#include <cstdint>
#include <span>

namespace diag {
constexpr unsigned sample_rate = 16000;
constexpr unsigned block_frames = 160;
using Frame = std::array<int16_t, 4>;

struct Level {
    uint64_t energy{};
    unsigned peak{};
    unsigned clipped{};
    unsigned samples{};

    void add(int16_t value) {
        const unsigned amp = value < 0 ? -int(value) : int(value);
        if (amp > peak) peak = amp;
        clipped += value == INT16_MAX || value == INT16_MIN;
        energy += amp * amp;
        ++samples;
    }

    double rms() const { return samples ? std::sqrt(double(energy) / samples) : 0; }
};

struct Levels {
    std::array<Level, 4> slots{};
    void observe(std::span<const Frame> frames) {
        for (const auto& frame : frames) {
            for (unsigned i = 0; i < slots.size(); ++i) slots[i].add(frame[i]);
        }
    }
};

// 1 kHz at 16 kHz, -18 dBFS before DAC attenuation. Both 32-bit slots carry mono.
constexpr int32_t tone(unsigned index) {
    constexpr int wave[] = {0, 1567, 2896, 3784, 4096, 3784, 2896, 1567,
                            0, -1567, -2896, -3784, -4096, -3784, -2896, -1567};
    return wave[index % 16] * 65536;
}

class Buttons {
    unsigned stable_ = 0;
    unsigned candidate_ = 0;
    unsigned count_ = 0;
    bool armed_ = false;
public:
    unsigned press(unsigned mask) {
        if (mask != candidate_) {
            candidate_ = mask;
            count_ = 0;
        }
        if (count_ == 3 || ++count_ < 3) return 0;
        const unsigned previous = stable_;
        stable_ = mask;
        if (!mask) armed_ = true;
        if (!armed_ || previous || (mask & (mask - 1))) return 0;
        return mask;
    }
};
} // namespace diag
