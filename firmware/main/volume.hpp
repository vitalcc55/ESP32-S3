#pragma once
#include <optional>
#include <string_view>

namespace diag {
struct VolumeAction {
    enum class Kind { set, louder, quieter, get };
    Kind kind{Kind::get};
    int level{}; // Absolute level 1–10, only for set.
    friend constexpr bool operator==(const VolumeAction&, const VolumeAction&) = default;
};

// Advertised choices, parser and diagnostic spelling use the same contract.
struct VolumeChoice { const char* text; VolumeAction action; };
inline constexpr VolumeChoice volume_choices[]{
    {"1", {VolumeAction::Kind::set, 1}}, {"2", {VolumeAction::Kind::set, 2}},
    {"3", {VolumeAction::Kind::set, 3}}, {"4", {VolumeAction::Kind::set, 4}},
    {"5", {VolumeAction::Kind::set, 5}}, {"6", {VolumeAction::Kind::set, 6}},
    {"7", {VolumeAction::Kind::set, 7}}, {"8", {VolumeAction::Kind::set, 8}},
    {"9", {VolumeAction::Kind::set, 9}}, {"10", {VolumeAction::Kind::set, 10}},
    {"louder", {VolumeAction::Kind::louder}}, {"quieter", {VolumeAction::Kind::quieter}},
    {"get", {VolumeAction::Kind::get}}
};

constexpr std::optional<VolumeAction> parse_volume_action(std::string_view text) {
    for (const auto& choice : volume_choices)
        if (choice.text == text) return choice.action;
    return std::nullopt;
}

void load_volume();
int apply_volume(VolumeAction action);
float gain_db();
}
