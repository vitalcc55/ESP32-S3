#pragma once
#include "esp_err.h"

namespace diag {
struct WifiCredentials {
    char ssid[33], password[65];
};
struct SpeakerSettings {
    WifiCredentials wifi;
    char realtime_key[256];
};
esp_err_t read_settings(SpeakerSettings& settings);
esp_err_t start_network(const WifiCredentials& wifi);
bool online();
void set_interactive_wifi(bool active);
void on_network_loss(void (*notify)());
}
