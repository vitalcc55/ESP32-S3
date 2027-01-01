#include "board.hpp"
#include "realtime.hpp"
#include <algorithm>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "measurements.hpp"
#include "driver/i2s_std.h"
#include "esp_codec_dev_defaults.h"
#include "esp_check.h"
#include <atomic>

namespace diag {
namespace {
constexpr char tag[] = "audio";
i2s_chan_handle_t tx{}, rx{};
const audio_codec_if_t *adc{}, *dac{};
bool ready{};
constexpr size_t dma_frames = 320;
std::atomic_uint overruns{};

bool IRAM_ATTR on_overflow(i2s_chan_handle_t, i2s_event_data_t*, void*) {
    overruns.fetch_add(1, std::memory_order_relaxed);
    return false;
}

// One owner of both I2S directions. Use only the codec control interfaces so
// neither driver can change shared clocks or restart the other DMA channel.
esp_err_t prepare(i2c_master_bus_handle_t bus) {
    if (ready) return ESP_OK;
    if (tx || rx) return ESP_ERR_INVALID_STATE; // Partial init requires a reset.
    i2s_chan_config_t pair = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_1, I2S_ROLE_MASTER);
    pair.dma_frame_num = dma_frames;
    pair.auto_clear_after_cb = true;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&pair, &tx, &rx), tag, "allocate I2S");
    i2s_std_config_t fmt{};
    fmt.clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(sample_rate);
    fmt.slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO);
    fmt.gpio_cfg.mclk = GPIO_NUM_12;
    fmt.gpio_cfg.bclk = GPIO_NUM_13;
    fmt.gpio_cfg.ws = GPIO_NUM_14;
    fmt.gpio_cfg.din = GPIO_NUM_15;
    fmt.gpio_cfg.dout = GPIO_NUM_16;
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(tx, &fmt), tag, "TX init");
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(rx, &fmt), tag, "RX init");
    i2s_event_callbacks_t callbacks{};
    callbacks.on_recv_q_ovf = on_overflow;
    ESP_RETURN_ON_ERROR(i2s_channel_register_event_callback(rx, &callbacks, nullptr), tag, "RX counters");

    audio_codec_i2c_cfg_t ctrl{};
    ctrl.bus_handle = bus;
    ctrl.addr = ES7210_CODEC_DEFAULT_ADDR;
    es7210_codec_cfg_t input{};
    input.ctrl_if = audio_codec_new_i2c_ctrl(&ctrl);
    input.mic_selected = ES7210_SEL_MIC1 | ES7210_SEL_MIC2 | ES7210_SEL_MIC3 | ES7210_SEL_MIC4;
    if (!input.ctrl_if || !(adc = es7210_codec_new(&input))) return ESP_FAIL;

    ctrl.addr = ES8311_CODEC_DEFAULT_ADDR;
    es8311_codec_cfg_t output{};
    output.ctrl_if = audio_codec_new_i2c_ctrl(&ctrl);
    output.gpio_if = audio_codec_new_gpio();
    output.codec_mode = ESP_CODEC_DEV_WORK_MODE_DAC;
    output.pa_pin = -1; // TCA9555 controls the amplifier.
    output.use_mclk = true;
    if (!output.ctrl_if || !output.gpio_if || !(dac = es8311_codec_new(&output))) return ESP_FAIL;
    ready = true;
    return ESP_OK;
}

esp_err_t configure_output(float gain) {
    esp_codec_dev_sample_info_t format{};
    format.sample_rate = sample_rate;
    format.channel = 2;
    format.bits_per_sample = 32;
    ESP_RETURN_ON_ERROR(dac->set_fs(dac, &format), tag, "DAC format");
    ESP_RETURN_ON_ERROR(dac->enable(dac, true), tag, "DAC enable");
    return dac->set_vol(dac, gain);
}

esp_err_t configure_codecs(bool with_tone) {
    esp_codec_dev_sample_info_t format{};
    format.sample_rate = sample_rate;
    format.channel = 2;
    format.bits_per_sample = 32;
    ESP_RETURN_ON_ERROR(adc->set_fs(adc, &format), tag, "ADC format");
    ESP_RETURN_ON_ERROR(adc->enable(adc, true), tag, "ADC enable");
    ESP_RETURN_ON_ERROR(adc->set_mic_gain(adc, 24), tag, "ADC gain");
    ESP_RETURN_ON_ERROR(adc->mute_mic(adc, false), tag, "ADC unmute");
    return with_tone ? configure_output(-18) : ESP_OK;
}

esp_err_t measure(bool with_tone) {
    ESP_RETURN_ON_ERROR(configure_codecs(with_tone), tag, "codec setup");
    std::array<Frame, block_frames> in{};
    std::array<int32_t, block_frames * 2> out{};
    static_assert(sizeof(in) == sizeof(out));
    Levels levels;
    constexpr int settle = 20;
    const int blocks = with_tone ? 60 : 300;
    for (int block = -settle; block < blocks; ++block) {
        if (with_tone) {
            if (block == -5) ESP_RETURN_ON_ERROR(amplifier(true), tag, "PA on");
            if (block == 0) {
                for (unsigned i = 0; i < block_frames; ++i) out[i*2] = out[i*2+1] = tone(i);
            }
            if (block == 40) out.fill(0);
            size_t written{};
            ESP_RETURN_ON_ERROR(i2s_channel_write(tx, out.data(), sizeof(out), &written, 150), tag, "TX");
            if (written != sizeof(out)) return ESP_ERR_INVALID_SIZE;
        }
        ESP_RETURN_ON_ERROR(read_frames(in), tag, "RX");
        if (block >= 0) levels.observe(in);
    }
    for (unsigned i = 0; i < levels.slots.size(); ++i) {
        const auto& s = levels.slots[i];
        ESP_LOGI(tag, "slot=%u samples=%u rms=%.1f peak=%u clipped=%u", i, s.samples, s.rms(), s.peak, s.clipped);
    }
    return ESP_OK;
}
} // namespace

esp_err_t begin_playback(float gain_db) {
    ESP_RETURN_ON_ERROR(configure_output(gain_db), tag, "speaker");
    return amplifier(true);
}

esp_err_t write_playback(std::span<const int16_t> pcm) {
    auto result = ESP_OK;
    std::array<int32_t, dma_frames * 2> stereo{};
    while (result == ESP_OK && !pcm.empty()) {
        const auto count = std::min(pcm.size(), dma_frames);
        if (count < dma_frames) stereo.fill(0);
        for (size_t i = 0; i < count; ++i)
            stereo[2*i] = stereo[2*i+1] = int32_t(pcm[i]) * 65536;
        size_t written{};
        const size_t bytes = sizeof(stereo);
        result = i2s_channel_write(tx, stereo.data(), bytes, &written, 250);
        if (written != bytes) result = ESP_FAIL;
        pcm = pcm.subspan(count);
    }
    return result;
}

esp_err_t end_playback() {
    vTaskDelay(pdMS_TO_TICKS(160)); // Drain the six DMA descriptors.
    const auto off = amplifier(false);
    const auto muted = dac->enable(dac, false);
    return off == ESP_OK && muted == ESP_OK ? ESP_OK : ESP_FAIL;
}

esp_err_t start_capture(i2c_master_bus_handle_t bus) {
    ESP_RETURN_ON_ERROR(amplifier(false), tag, "PA off");
    ESP_RETURN_ON_ERROR(prepare(bus), tag, "prepare");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(tx), tag, "start clocks");
    auto result = i2s_channel_enable(rx);
    if (result != ESP_OK) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(i2s_channel_disable(tx));
        return result;
    }
    result = configure_codecs(false);
    if (result != ESP_OK) stop_capture();
    return result;
}

void stop_capture() {
    ESP_ERROR_CHECK_WITHOUT_ABORT(adc->mute_mic(adc, true));
    ESP_ERROR_CHECK_WITHOUT_ABORT(adc->enable(adc, false));
    ESP_ERROR_CHECK_WITHOUT_ABORT(i2s_channel_disable(rx));
    ESP_ERROR_CHECK_WITHOUT_ABORT(i2s_channel_disable(tx));
}

esp_err_t read_frames(std::span<Frame> frames) {
    size_t received{};
    ESP_RETURN_ON_ERROR(i2s_channel_read(rx, frames.data(), frames.size_bytes(), &received, 150), tag, "RX");
    return received == frames.size_bytes() ? ESP_OK : ESP_ERR_INVALID_SIZE;
}

unsigned dropped_blocks() { return overruns.load(std::memory_order_relaxed); }

esp_err_t run_audio(i2c_master_bus_handle_t bus, bool with_tone) {
    ESP_RETURN_ON_ERROR(amplifier(false), tag, "PA off");
    ESP_RETURN_ON_ERROR(prepare(bus), tag, "codec setup");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(tx), tag, "start clocks");
    esp_err_t result = i2s_channel_enable(rx);
    const bool running = result == ESP_OK;
    if (running) result = measure(with_tone);
    // Always attempt every shutdown step, including on partial start and timeout.
    const auto finish = [&result](esp_err_t status, const char* step) {
        if (status != ESP_OK) {
            ESP_LOGE(tag, "shutdown %s failed: %d", step, status);
            if (result == ESP_OK) result = status;
        }
    };
    finish(amplifier(false), "PA");
    if (with_tone) finish(dac->enable(dac, false), "DAC");
    finish(adc->mute_mic(adc, true), "ADC mute");
    finish(adc->enable(adc, false), "ADC");
    if (running) finish(i2s_channel_disable(rx), "RX");
    finish(i2s_channel_disable(tx), "TX");
    return result;
}
} // namespace diag
