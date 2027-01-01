#pragma once
#include <optional>
#include <iterator>
#include <string_view>

namespace diag {
// The wire spelling is also the bounded diagnostic label. The first ten
// choices are absolute levels; all stored levels are measured in half steps.
enum class VolumeAction { one, two, three, four, five, six, seven, eight, nine, ten,
                          louder, quieter, get };
inline constexpr const char* volume_actions[]{"1","2","3","4","5","6","7","8","9","10",
                                             "louder","quieter","get"};
static_assert(std::size(volume_actions) == int(VolumeAction::get) + 1);
constexpr std::optional<VolumeAction> parse_volume_action(std::string_view text) {
    for (size_t i = 0; i < std::size(volume_actions); ++i)
        if (volume_actions[i] == text) return static_cast<VolumeAction>(i);
    return std::nullopt;
}

void load_volume();
int apply_volume(VolumeAction action);
float gain_db();
}
