#include "volume.hpp"
#include <algorithm>
#include "diagnostics.hpp"
#include "esp_log.h"
#include "esp_partition.h"
#include "nvs_flash.h"

namespace diag {
namespace {
constexpr char label[] = "speaker";
nvs_handle_t settings{};
uint8_t level = 12;
}

void load_volume() {
    // Separate NVS inside the verified gap. Never initialize factory NVS.
    const esp_partition_t* partition{};
    if (esp_partition_register_external(nullptr, 0x11000, 0x3000, label,
                                       ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_NVS,
                                       &partition) != ESP_OK ||
        nvs_flash_init_partition_ptr(partition) != ESP_OK ||
        nvs_open_from_partition(label, "audio", NVS_READWRITE, &settings) != ESP_OK) {
        ESP_LOGW(label, "volatile volume");
        return;
    }
    uint8_t stored{};
    if (nvs_get_u8(settings, "half_steps", &stored) == ESP_OK && stored >= 2 && stored <= 20)
        level = stored;
    ESP_LOGI(label, "level=%.1f", level / 2.0);
}

int apply_volume(VolumeAction action) {
    const char* spelling = nullptr;
    for (const auto& choice : volume_choices) {
        if (choice.action != action) continue;
        spelling = choice.text;
        break;
    }
    if (!spelling) return -1;

    int next = -1;
    switch (action.kind) {
        case VolumeAction::Kind::set: next = 2 * action.level; break;
        case VolumeAction::Kind::get: next = level; break;
        case VolumeAction::Kind::louder: next = std::min(int(level) + 1, 20); break;
        case VolumeAction::Kind::quieter: next = std::max(int(level) - 1, 2); break;
    }
    if (next < 2 || next > 20) return -1;
    trace::action(spelling, level, next);
    if (next != level) {
        level = next;
        if (settings && (nvs_set_u8(settings, "half_steps", level) != ESP_OK ||
                         nvs_commit(settings) != ESP_OK))
            ESP_LOGW(label, "volume not persisted");
    }
    return level;
}

float gain_db() {
    // Level 6 matches the tested -10 dB. ES8311 has 0.5 dB resolution.
    return level <= 12 ? -10.0f - (12-level)*1.5f : -10.0f + ((level-12)*5/2)*0.5f;
}
}
