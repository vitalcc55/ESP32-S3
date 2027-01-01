#include "maintenance.hpp"
#include "network.hpp"
#include "esp_check.h"
#include "esp_flash.h"
#include "esp_rom_crc.h"
#include "esp_sntp.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/timers.h"
#include <atomic>
#include <cstring>
#include <ctime>

namespace diag {
namespace {
constexpr char tag[] = "network";
constexpr std::time_t earliest_valid_time = 1735689600; // 2025-01-01 UTC
std::atomic_bool connected{};
TimerHandle_t retry{};
std::atomic<void (*)()> notify_loss{};

void connect_station(TimerHandle_t) {
    if (!connected && esp_wifi_connect() != ESP_OK) ESP_LOGW(tag, "connect pending");
}

void changed(void*, esp_event_base_t base, int32_t id, void*) {
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        if (!esp_sntp_enabled()) esp_sntp_init();
        else esp_sntp_restart();
        connected = true;
        maintenance::event(tag, "online");
        ESP_LOGI(tag, "online");
    } else {
        connected = false;
        if (const auto notify = notify_loss.load()) notify();
        maintenance::event(tag, "offline retry");
        ESP_LOGW(tag, "offline; retry");
    }
}
} // namespace

void on_network_loss(void (*notify)()) { notify_loss.store(notify); }

bool online() { return connected.load(); }

bool clock_ready() { return std::time(nullptr) >= earliest_valid_time; }

void set_wifi_power_save(bool enabled) {
    if (esp_wifi_set_ps(enabled ? WIFI_PS_MIN_MODEM : WIFI_PS_NONE) != ESP_OK)
        ESP_LOGW(tag, "power mode unchanged");
}

esp_err_t read_settings(SpeakerSettings& settings) {
    // Match the existing single-sector provision.py wire format.
    struct StoredSettings {
        char magic[8];
        SpeakerSettings values;
        uint8_t checksum[4];
    } stored{};
    static_assert(sizeof(StoredSettings) == 366);
    ESP_RETURN_ON_ERROR(esp_flash_read(nullptr, &stored, 0x10000, sizeof(stored)), tag, "settings");
    const auto crc = esp_rom_crc32_le(0, reinterpret_cast<const uint8_t*>(&stored),
                                      sizeof(stored) - sizeof(stored.checksum));
    if (memcmp(stored.magic, "SPKR_CFG", 8) || memcmp(stored.checksum, &crc, 4) || !stored.values.wifi.ssid[0])
        return ESP_ERR_INVALID_CRC;
    settings = stored.values;
    // A missing cloud credential does not disable LAN maintenance.
    if (settings.realtime_key[255] || strncmp(settings.realtime_key, "sk-", 3))
        settings.realtime_key[0] = 0;
    return ESP_OK;
}

esp_err_t start_network(const WifiCredentials& wifi) {
    wifi_config_t station{};
    memcpy(station.sta.ssid, wifi.ssid, sizeof(station.sta.ssid));
    memcpy(station.sta.password, wifi.password, sizeof(station.sta.password));
    station.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    esp_log_level_set("wifi", ESP_LOG_NONE);
    esp_log_level_set("esp_netif_handlers", ESP_LOG_NONE);
    ESP_RETURN_ON_ERROR(esp_netif_init(), tag, "netif");
    ESP_RETURN_ON_ERROR(esp_event_loop_create_default(), tag, "events");
    if (!esp_netif_create_default_wifi_sta()) return ESP_ERR_NO_MEM;
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    cfg.nvs_enable = false;
    ESP_RETURN_ON_ERROR(esp_wifi_init(&cfg), tag, "wifi");
    retry = xTimerCreate("reconnect", pdMS_TO_TICKS(10000), pdTRUE, nullptr, connect_station);
    if (!retry) return ESP_ERR_NO_MEM;
    ESP_RETURN_ON_ERROR(esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, changed, nullptr), tag, "wifi event");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, changed, nullptr), tag, "IP event");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_LOST_IP, changed, nullptr), tag, "lost IP");
    ESP_RETURN_ON_ERROR(esp_wifi_set_storage(WIFI_STORAGE_RAM), tag, "storage");
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), tag, "mode");
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_STA, &station), tag, "station");
    esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "time.cloudflare.com");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), tag, "start");
    connect_station(nullptr);
    if (xTimerStart(retry, pdMS_TO_TICKS(200)) != pdPASS) return ESP_FAIL;
    return ESP_OK;
}
}
