#include "maintenance.hpp"
#include "esp_check.h"
#include "esp_flash.h"
#include "esp_rom_crc.h"
#include "esp_sntp.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/timers.h"
#include <atomic>
#include <cstring>

namespace diag {
void connection_lost();
namespace {
constexpr char tag[] = "network";
std::atomic_bool connected{};
TimerHandle_t retry{};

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
        connection_lost();
        maintenance::event(tag, "offline retry");
        ESP_LOGW(tag, "offline; retry");
    }
}
} // namespace

bool online() { return connected.load(); }

void set_interactive_wifi(bool active) {
    if (esp_wifi_set_ps(active ? WIFI_PS_NONE : WIFI_PS_MIN_MODEM) != ESP_OK)
        ESP_LOGW(tag, "power mode unchanged");
}

esp_err_t start_network(char (&key)[256]) {
    // tools/provision.py reserves one sector in the gap before ota_0.
    struct Settings {
        char magic[8], ssid[33], password[65], token[256];
        uint8_t checksum[4];
    } settings{};
    static_assert(sizeof(Settings) == 366);
    ESP_RETURN_ON_ERROR(esp_flash_read(nullptr, &settings, 0x10000, sizeof(settings)), tag, "settings");
    const auto crc = esp_rom_crc32_le(0, reinterpret_cast<const uint8_t*>(&settings), 362);
    if (memcmp(settings.magic, "SPKR_CFG", 8) || memcmp(settings.checksum, &crc, 4) ||
        settings.token[255] || strncmp(settings.token, "sk-", 3) || !settings.ssid[0]) {
        return ESP_ERR_INVALID_CRC;
    }
    memcpy(key, settings.token, sizeof(key));
    wifi_config_t station{};
    memcpy(station.sta.ssid, settings.ssid, sizeof(station.sta.ssid));
    memcpy(station.sta.password, settings.password, sizeof(station.sta.password));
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
