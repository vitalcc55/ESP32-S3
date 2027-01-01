#include "maintenance.hpp"
#include "network.hpp"
#include "esp_check.h"
#include "esp_event.h"
#include "esp_flash.h"
#include "esp_rom_crc.h"
#include "esp_sntp.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include <atomic>
#include <cstring>
#include <ctime>

namespace diag {
namespace {
constexpr char tag[] = "network";
constexpr std::time_t earliest_valid_time = 1735689600; // 2025-01-01 UTC
std::atomic_bool connected{};
std::atomic<void (*)()> notify_loss{};

// The default event loop owns every connection attempt. The one-shot timer
// only posts an event; it never calls the Wi-Fi driver.
enum class Station { starting, connecting, established, waiting_retry };
Station station_state = Station::starting;
ESP_EVENT_DEFINE_BASE(RECONNECT_EVENT);
constexpr int32_t retry_elapsed = 0;
constexpr int64_t retry_delay_us = 10000000;
esp_timer_handle_t retry{};
std::atomic<int64_t> retry_at{};

void arm_retry(uint64_t delay_us) {
    const auto err = esp_timer_start_once(retry, delay_us);
    // A racing callback may have armed an earlier wake. That callback
    // will observe the current deadline and defer if necessary.
    if (err != ESP_ERR_INVALID_STATE) ESP_ERROR_CHECK(err);
}

void retry_timer(void*) {
    const auto deadline = retry_at.load();
    if (!deadline) return;
    const auto remaining = deadline - esp_timer_get_time();
    if (remaining > 0) arm_retry(remaining);
    // Don't lose the only retry when the event queue is full or block the
    // timer task. A stale rearm after cancellation produces a harmless wake.
    else if (esp_event_post(RECONNECT_EVENT, retry_elapsed, nullptr, 0, 0) != ESP_OK)
        arm_retry(100000);
}

void cancel_retry() {
    retry_at = 0;
    esp_timer_stop(retry); // May already have expired.
}

void wait_retry() {
    if (station_state == Station::waiting_retry) return;
    station_state = Station::waiting_retry;
    retry_at = esp_timer_get_time() + retry_delay_us;
    arm_retry(retry_delay_us);
}

void connect_station() {
    station_state = Station::connecting;
    maintenance::event(tag, "connect attempt");
    const auto err = esp_wifi_connect();
    if (err != ESP_OK) {
        ESP_LOGW(tag, "connect pending: %s", esp_err_to_name(err));
        wait_retry();
    }
}

void offline() {
    if (connected.exchange(false)) {
        if (const auto notify = notify_loss.load()) notify();
    }
}

void changed(void*, esp_event_base_t base, int32_t id, void*) {
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (station_state == Station::starting) connect_station();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        offline();
        maintenance::event(tag, "offline retry");
        ESP_LOGW(tag, "offline; retry");
        if (station_state == Station::established) connect_station();
        else if (station_state == Station::connecting) wait_retry();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        cancel_retry();
        station_state = Station::established;
        if (!esp_sntp_enabled()) esp_sntp_init();
        else esp_sntp_restart();
        connected = true;
        maintenance::event(tag, "online");
        ESP_LOGI(tag, "online");
    } else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP) {
        // DHCP loss is not a failed Wi-Fi association. The delayed IP event
        // can also arrive during a new connection attempt.
        offline();
    } else if (base == RECONNECT_EVENT && id == retry_elapsed &&
               station_state == Station::waiting_retry) {
        // A queued expiry from an older attempt must not consume the
        // deadline of a newly failed attempt.
        const auto deadline = retry_at.load();
        if (!deadline || esp_timer_get_time() < deadline) return;
        cancel_retry();
        connect_station();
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
    esp_timer_create_args_t timer{};
    timer.callback = retry_timer;
    timer.name = "reconnect";
    ESP_RETURN_ON_ERROR(esp_timer_create(&timer, &retry), tag, "retry timer");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(RECONNECT_EVENT, retry_elapsed, changed, nullptr), tag, "retry event");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_START, changed, nullptr), tag, "start event");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, changed, nullptr), tag, "wifi event");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, changed, nullptr), tag, "IP event");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_LOST_IP, changed, nullptr), tag, "lost IP");
    ESP_RETURN_ON_ERROR(esp_wifi_set_storage(WIFI_STORAGE_RAM), tag, "storage");
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), tag, "mode");
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_STA, &station), tag, "station");
    esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "time.cloudflare.com");
    return esp_wifi_start();
}
}
