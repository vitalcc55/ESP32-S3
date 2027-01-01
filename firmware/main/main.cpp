#include "board.hpp"
#include "network.hpp"
#include "voice.hpp"
#include "volume.hpp"
#include "maintenance.hpp"
#include "measurements.hpp"
#include "driver/gpio.h"
#include "driver/rmt_tx.h"
#include "esp_check.h"
#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_psram.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

namespace diag {
namespace {
constexpr char tag[] = "diag";
constexpr uint8_t expander_address = 0x20;
constexpr uint8_t input_port = 1, output_port = 3, direction_port = 7;
i2c_master_dev_handle_t expander{};

void status() {
    esp_chip_info_t chip{};
    esp_chip_info(&chip);
    uint32_t flash{};
    const auto rc = esp_flash_get_physical_size(nullptr, &flash);
    const size_t psram = esp_psram_get_size();
    ESP_LOGI(tag, "ESP32-S3 rev=%u.%u cores=%u IDF=%s reset=%d", chip.revision / 100,
             chip.revision % 100, chip.cores, esp_get_idf_version(), esp_reset_reason());
    ESP_LOGI(tag, "flash=%lu PSRAM=%zu internal_free=%zu largest=%zu", (unsigned long)flash,
             psram, heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (rc != ESP_OK || flash != (16u << 20) || psram != (8u << 20)) {
        ESP_LOGE(tag, "unexpected memory configuration, flash read=%s", esp_err_to_name(rc));
    }
}

esp_err_t read_port(uint8_t reg, uint8_t& value) {
    return i2c_master_transmit_receive(expander, &reg, 1, &value, 1, 50);
}

esp_err_t change_bits(uint8_t reg, uint8_t mask, uint8_t bits) {
    uint8_t current{};
    ESP_RETURN_ON_ERROR(read_port(reg, current), tag, "expander read");
    const uint8_t update[] = {reg, static_cast<uint8_t>((current & ~mask) | (bits & mask))};
    return i2c_master_transmit(expander, update, sizeof(update), 50);
}

esp_err_t setup_bus(i2c_master_bus_handle_t& bus, bool& audio_present) {
    i2c_master_bus_config_t cfg{};
    cfg.i2c_port = I2C_NUM_0;
    cfg.sda_io_num = GPIO_NUM_11;
    cfg.scl_io_num = GPIO_NUM_10;
    cfg.clk_source = I2C_CLK_SRC_DEFAULT;
    cfg.glitch_ignore_cnt = 7;
    cfg.flags.enable_internal_pullup = true;
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&cfg, &bus), tag, "I2C bus");
    const auto probe = [bus](uint8_t addr, const char* name) {
        const auto err = i2c_master_probe(bus, addr, 50);
        ESP_LOGI(tag, "I2C 0x%02x %s: %s", addr, name, esp_err_to_name(err));
        return err == ESP_OK;
    };
    const bool adc = probe(0x40, "ES7210");
    const bool dac = probe(0x18, "ES8311");
    audio_present = adc && dac;
    probe(0x51, "RTC");
    if (!probe(expander_address, "TCA9555")) return ESP_ERR_NOT_FOUND;
    i2c_device_config_t dev{};
    dev.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    dev.device_address = expander_address;
    dev.scl_speed_hz = 100000;
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(bus, &dev, &expander), tag, "TCA9555");
    // Load the inactive latch before switching EXIO8 to output. Leave EXIO0..7 untouched.
    ESP_RETURN_ON_ERROR(amplifier(false), tag, "PA latch");
    return change_bits(direction_port, 0x0f, 0x0e);
}

rmt_channel_handle_t ring{};
rmt_encoder_handle_t encoder{};
esp_err_t setup_ring() {
    rmt_tx_channel_config_t cfg{};
    cfg.gpio_num = GPIO_NUM_38;
    cfg.clk_src = RMT_CLK_SRC_DEFAULT;
    cfg.resolution_hz = 10000000;
    cfg.mem_block_symbols = 48;
    cfg.trans_queue_depth = 1;
    ESP_RETURN_ON_ERROR(rmt_new_tx_channel(&cfg, &ring), tag, "RMT");
    rmt_copy_encoder_config_t copy{};
    ESP_RETURN_ON_ERROR(rmt_new_copy_encoder(&copy, &encoder), tag, "RMT encoder");
    return rmt_enable(ring);
}

void wait_ms(unsigned ms) { vTaskDelay(pdMS_TO_TICKS(ms)); }
} // namespace

// The ring on this board expects RGB, unlike GRB-ordered WS2812 variants.
esp_err_t show(uint32_t rgb) {
    static std::array<rmt_symbol_word_t, 7 * 24> pulse{};
    for (unsigned i = 0; i < pulse.size(); ++i) {
        const bool bit = rgb & (1u << (23 - i % 24));
        pulse[i].level0 = 1;
        pulse[i].duration0 = bit ? 8 : 4;
        pulse[i].level1 = 0;
        pulse[i].duration1 = bit ? 5 : 9;
    }
    rmt_transmit_config_t cfg{};
    ESP_RETURN_ON_ERROR(rmt_transmit(ring, encoder, pulse.data(), sizeof(pulse), &cfg), tag, "RGB");
    return rmt_tx_wait_all_done(ring, 100);
}

esp_err_t amplifier(bool enabled) {
    return change_bits(output_port, 1, enabled ? 1 : 0);
}

void run() {
    maintenance::boot();
    status();
    i2c_master_bus_handle_t bus{};
    bool audio_present{};
    const auto bus_result = setup_bus(bus, audio_present);
    if (bus_result != ESP_OK) ESP_LOGE(tag, "keys/audio unavailable: %s", esp_err_to_name(bus_result));
    const bool leds = setup_ring() == ESP_OK;
    if (leds) ESP_ERROR_CHECK_WITHOUT_ABORT(show(0));
    ESP_ERROR_CHECK(gpio_set_direction(GPIO_NUM_0, GPIO_MODE_INPUT));
    ESP_ERROR_CHECK(gpio_set_pull_mode(GPIO_NUM_0, GPIO_PULLUP_ONLY));
    uint8_t startup = 0xff;
    if (bus_result == ESP_OK && read_port(input_port, startup) == ESP_OK && (startup & 8)) {
        const bool voice_ready = audio_present && leds && initialize_voice_frontend() == ESP_OK;
        const char* realtime_key = nullptr;
#ifndef SPEAKER_WAKE_TEST
        SpeakerSettings settings{};
        load_volume();
        auto lan = read_settings(settings);
        if (lan == ESP_OK) lan = start_network(settings.wifi);
        if (lan == ESP_OK) {
            const auto service = maintenance::start();
            if (service != ESP_OK) ESP_LOGW(tag, "maintenance unavailable: %s", esp_err_to_name(service));
            if (settings.realtime_key[0]) realtime_key = settings.realtime_key;
        }
        if (!realtime_key) ESP_LOGW(tag, "local mode; check provisioning or network setup");
#endif
        if (voice_ready && listen(bus, realtime_key) == ESP_OK) return;
        ESP_LOGE(tag, "voice stopped; reset with KEY3 held for diagnostics");
        if (leds) ESP_ERROR_CHECK_WITHOUT_ABORT(show(0x100000));
        return;
    }
    if (leds && bus_result != ESP_OK) ESP_ERROR_CHECK_WITHOUT_ABORT(show(0x100000));
    ESP_LOGI(tag, "BOOT=levels KEY1=RGB KEY2=tone+levels KEY3=status");
    Buttons buttons;
    while (true) {
        wait_ms(20);
        uint8_t port = 0xff;
        if (bus_result == ESP_OK && read_port(input_port, port) != ESP_OK) {
            ESP_LOGE(tag, "key read failed");
            wait_ms(1000);
            continue;
        }
        const auto key = buttons.press((~port & 0x0e) | (gpio_get_level(GPIO_NUM_0) == 0));
        if (!key) continue;
        if (key == 8) {
            ESP_LOGI(tag, "KEY3");
            status();
        } else if (key == 2) {
            ESP_LOGI(tag, "KEY1: expected red, green, blue, off");
            if (!leds) ESP_LOGE(tag, "ring unavailable");
            else for (auto color : {0x080000u, 0x000800u, 0x000008u, 0u}) {
                ESP_ERROR_CHECK_WITHOUT_ABORT(show(color));
                wait_ms(500);
            }
        } else {
            const bool tone_test = key == 4;
            ESP_LOGI(tag, "%s", tone_test ? "KEY2: tone + levels" : "BOOT: levels");
            if (bus_result != ESP_OK || !audio_present) {
                ESP_LOGE(tag, "audio disabled: check I2C probes");
                continue;
            }
            if (leds) ESP_ERROR_CHECK_WITHOUT_ABORT(show(0x080800));
            const auto result = run_audio(bus, tone_test);
            if (leds) ESP_ERROR_CHECK_WITHOUT_ABORT(show(0));
            ESP_LOGI(tag, "audio transfer: %s", esp_err_to_name(result));
        }
    }
}
} // namespace diag

extern "C" void app_main() { diag::run(); }
