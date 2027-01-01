#include "board.hpp"
#include <algorithm>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "measurements.hpp"
#include "driver/i2s_std.h"
#include "esp_codec_dev_defaults.h"
#include "esp_check.h"
#include "esp_rom_crc.h"
#include <atomic>
#include <memory>
#include <new>

namespace diag {
namespace {
constexpr char tag[] = "audio";
i2s_chan_handle_t tx{}, rx{};
const audio_codec_if_t *adc{}, *dac{};
bool ready{};
constexpr unsigned dma_depth = 6;
std::atomic_uint tx_eof{};
std::atomic_bool silenced{};
std::atomic_uint confirmed_frames{};
SemaphoreHandle_t pa_lock{};
bool amplifier_may_be_on{}; // Protected by pa_lock; failed writes leave its state uncertain.
struct WriteReceipt { unsigned sequence, frames, checksum; };
std::array<std::atomic_uint, 32> checksums{};
unsigned matched{};
std::array<WriteReceipt, 16> receipts{};
unsigned head{}, tail{}, written_frames{};
bool tracking{};
std::atomic_bool output_fault{};

bool IRAM_ATTR on_sent(i2s_chan_handle_t, i2s_event_data_t* event, void*) {
    // IDF clears this descriptor immediately after the callback.
    const auto seq = tx_eof.load(std::memory_order_relaxed) + 1;
    checksums[seq % checksums.size()] = esp_rom_crc32_le(0, static_cast<const uint8_t*>(event->dma_buf), event->size);
    tx_eof.store(seq);
    return false;
}

// Only the writer touches the ledger. A successful write is credited after
// a full DMA revolution plus one EOF, never merely because time has passed.
void retire_writes() {
    const unsigned now = tx_eof.load();
    while (head != tail && tracking && !silenced.load()) {
        const auto& receipt = receipts[head % receipts.size()];
        if (now - receipt.sequence <= dma_depth) break;
        // A task can stall inside i2s_channel_write. Only advance through
        // ordered matches, excluding the newest EOF as a playout margin.
        if (now - matched >= checksums.size()) {
            tracking = false;
            ESP_LOGW(tag, "playback cursor history lost");
            break;
        }
        bool found = false;
        while (matched != now - 1) {
            ++matched;
            if (checksums[matched % checksums.size()] == receipt.checksum) {
                found = true;
                break;
            }
        }
        if (!found || tx_eof.load() - matched >= checksums.size()) {
            tracking = false;
            ESP_LOGW(tag, "playback cursor mismatch");
            break;
        }
        if (silenced.load()) break;
        confirmed_frames.store(receipt.frames);
        ++head;
    }
}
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
    pair.dma_desc_num = dma_depth;
    pa_lock = xSemaphoreCreateMutex();
    if (!pa_lock) return ESP_ERR_NO_MEM;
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
    callbacks = {};
    callbacks.on_sent = on_sent;
    ESP_RETURN_ON_ERROR(i2s_channel_register_event_callback(tx, &callbacks, nullptr), tag, "TX counters");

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
    struct ProbeBuffers {
        DmaBlock in{};
        std::array<int32_t, dma_frames * 2> out{};
    };
    // Keep both whole descriptors off the main task's stack during diagnostics.
    const std::unique_ptr<ProbeBuffers> buffers(new (std::nothrow) ProbeBuffers);
    if (!buffers) return ESP_ERR_NO_MEM;
    auto& [in, out] = *buffers;
    static_assert(sizeof(in) == sizeof(out));
    Levels levels;
    constexpr int block_ms = dma_frames * 1000 / sample_rate;
    constexpr int settle = 200 / block_ms;
    // Round PA lead time up to a full DMA block.
    constexpr int pa_lead = (50 + block_ms - 1) / block_ms;
    const int blocks = (with_tone ? 600 : 3000) / block_ms;
    for (int block = -settle; block < blocks; ++block) {
        if (with_tone) {
            if (block == -pa_lead) ESP_RETURN_ON_ERROR(amplifier(true), tag, "PA on");
            if (block == 0) {
                for (unsigned i = 0; i < dma_frames; ++i) out[i*2] = out[i*2+1] = tone(i);
            }
            if (block == 400 / block_ms) out.fill(0);
            size_t written{};
            ESP_RETURN_ON_ERROR(i2s_channel_write(tx, out.data(), sizeof(out), &written, 150), tag, "TX");
            if (written != sizeof(out)) return ESP_ERR_INVALID_SIZE;
        }
        ESP_RETURN_ON_ERROR(read_dma_block(in), tag, "RX");
        if (block >= 0) levels.observe(in);
    }
    for (unsigned i = 0; i < levels.slots.size(); ++i) {
        const auto& s = levels.slots[i];
        ESP_LOGI(tag, "slot=%u samples=%u rms=%.1f peak=%u clipped=%u", i, s.samples, s.rms(), s.peak, s.clipped);
    }
    return ESP_OK;
}
} // namespace

esp_err_t begin_playback(float gain_db, bool (*permit)()) {
    if (output_fault.load()) return ESP_ERR_INVALID_STATE;
    head = tail = written_frames = 0;
    confirmed_frames = 0;
    matched = tx_eof.load();
    tracking = true;
    ESP_RETURN_ON_ERROR(configure_output(gain_db), tag, "speaker");
    xSemaphoreTake(pa_lock, portMAX_DELAY);
    auto result = ESP_ERR_INVALID_STATE;
    if (!output_fault.load() && permit()) {
        silenced = false;
        amplifier_may_be_on = true;
        result = amplifier(true);
    }
    xSemaphoreGive(pa_lock);
    return result;
}

unsigned playback_position_ms() { return confirmed_frames.load() / (sample_rate / 1000); }

PlaybackMute silence_playback(bool (*admit)()) {
    xSemaphoreTake(pa_lock, portMAX_DELAY);
    auto result = PlaybackMute::rejected;
    if (admit()) {
        silenced = true;
        result = PlaybackMute::already_silent;
        if (amplifier_may_be_on) {
            if (amplifier(false) == ESP_OK) {
                amplifier_may_be_on = false;
                result = PlaybackMute::amplifier_off;
            } else {
                output_fault = true;
                dac->mute(dac, true);
                result = PlaybackMute::failed;
            }
        }
    }
    xSemaphoreGive(pa_lock);
    return result;
}

esp_err_t write_playback(std::span<const int16_t> pcm, size_t& accepted) {
    accepted = 0;
    auto result = ESP_OK;
    std::array<int32_t, dma_frames * 2> stereo{};
    while (result == ESP_OK && !pcm.empty() && !silenced.load()) {
        retire_writes();
        const auto count = std::min(pcm.size(), dma_frames);
        if (count < dma_frames) stereo.fill(0);
        for (size_t i = 0; i < count; ++i)
            stereo[2*i] = stereo[2*i+1] = int32_t(pcm[i]) * 65536;
        size_t written{};
        const size_t bytes = sizeof(stereo);
        const auto checksum = esp_rom_crc32_le(0, reinterpret_cast<const uint8_t*>(stereo.data()), bytes);
        if (silenced.load()) break;
        result = i2s_channel_write(tx, stereo.data(), bytes, &written, 250);
        accepted += std::min(count, written / (2 * sizeof(int32_t)));
        if (written != bytes) result = ESP_FAIL;
        const unsigned after = tx_eof.load();
        if (result != ESP_OK || tail - head >= receipts.size()) tracking = false;
        if (tracking && !silenced.load()) {
            written_frames += count;
            receipts[tail++ % receipts.size()] = {after, written_frames, checksum};
        }
        pcm = pcm.subspan(count);
    }
    return result;
}

esp_err_t end_playback() {
    const unsigned last = tx_eof.load();
    const auto deadline = xTaskGetTickCount();
    while (tx_eof.load() - last <= dma_depth &&
           xTaskGetTickCount() - deadline < pdMS_TO_TICKS(300)) {
        retire_writes();
        vTaskDelay(1);
    }
    const bool drained = tx_eof.load() - last > dma_depth;
    xSemaphoreTake(pa_lock, portMAX_DELAY);
    // The final EOF may make the last receipt eligible only after the loop exits.
    if (drained) retire_writes();
    const auto off = amplifier_may_be_on ? amplifier(false) : ESP_OK;
    if (off == ESP_OK) amplifier_may_be_on = false;
    const auto muted = dac->enable(dac, false);
    xSemaphoreGive(pa_lock);
    if (!drained || off != ESP_OK || muted != ESP_OK) output_fault = true;
    return output_fault.load() ? ESP_FAIL : ESP_OK;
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

esp_err_t read_dma_block(DmaBlock& block) {
    // IDF may discard an unread descriptor tail when its RX queue is nearly full.
    // Consume every descriptor completely; callers assemble their own DSP chunks.
    size_t received{};
    ESP_RETURN_ON_ERROR(i2s_channel_read(rx, block.data(), sizeof(block), &received, 150), tag, "RX");
    return received == sizeof(block) ? ESP_OK : ESP_ERR_INVALID_SIZE;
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
