#include "board.hpp"
#include "maintenance.hpp"
#include "diagnostics.hpp"
#include "realtime.hpp"
#include "esp_afe_sr_models.h"
#include "esp_check.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "model_path.h"
#include <algorithm>
#include <atomic>
#include <new>

namespace diag {
namespace {
constexpr char tag[] = "voice";
constexpr float jarvis_threshold = 0.46f;
extern const uint8_t bundle[] asm("_binary_srmodels_bin_start");
const esp_afe_sr_iface_t* api{};
esp_afe_sr_data_t* pipeline{};
std::atomic_bool stopped{};
QueueHandle_t mic_blocks;
std::atomic_uint queue_drops{}, queued_samples{};
unsigned capture_drops() { return dropped_blocks() + queue_drops.load(); }

void capture(void* owner) {
    const int count = api->get_feed_chunksize(pipeline);
    auto* raw = new (std::nothrow) Frame[count];
    auto* mmr = new (std::nothrow) int16_t[count * 3];
    while (raw && mmr && !stopped.load()) {
        if (read_frames({raw, static_cast<size_t>(count)}) != ESP_OK) break;
        // ES7210 in 2 x 32-bit mode gives RMNM. AFE consumes MMR.
        for (int i = 0; i < count; ++i) {
            mmr[3*i] = raw[i][1];
            mmr[3*i+1] = raw[i][3];
            mmr[3*i+2] = raw[i][0];
        }
        queued_samples.fetch_add(count);
        if (xQueueSend(mic_blocks, mmr, 0) != pdTRUE) {
            queued_samples.fetch_sub(count);
            ++queue_drops;
        }
    }
    stopped = true;
    delete[] raw;
    delete[] mmr;
    xTaskNotifyGive(static_cast<TaskHandle_t>(owner));
    vTaskDelete(nullptr);
}

void feed(void* owner) {
    const int count = api->get_feed_chunksize(pipeline);
    auto* mmr = new (std::nothrow) int16_t[count * 3];
    while (mmr && !stopped.load()) {
        if (xQueueReceive(mic_blocks, mmr, pdMS_TO_TICKS(250)) != pdTRUE) continue;
        if (api->feed(pipeline, mmr) <= 0) break;
    }
    stopped = true;
    delete[] mmr;
    xTaskNotifyGive(static_cast<TaskHandle_t>(owner));
    vTaskDelete(nullptr);
}

enum class State { idle, armed, follow_up, speaking, done, waiting, playing, cancelling, error };
constexpr unsigned per_ms = sample_rate / 1000;

class Turn {
    State state = State::idle;
    unsigned elapsed = 0;
    unsigned quiet = 0;
    int64_t follow_up_deadline = 0;
    unsigned fetched = 0, pending_audio = 0;
    bool window_open = false;
    bool separated = false;
    bool interrupted = false;
    size_t saved = 0;
    unsigned dma_before = 0, queue_before = 0;

    esp_err_t transition(State next, uint32_t color, const char* event) {
        if (next != State::armed && next != State::follow_up && next != State::cancelling) trace::mark(event);
        if (next == State::idle) {
            saved = 0;
            maintenance::leave_dialogue();
        }
        state = next;
        elapsed = quiet = 0;
        const auto result = show(color);
        if (result == ESP_OK && next == State::speaking &&
            dropped_blocks() == dma_before && queue_drops == queue_before)
            publish_audio(saved);
        return result;
    }

    esp_err_t start_speech(const afe_fetch_result_t& frame, size_t history) {
        auto pcm = recording();
        if (frame.vad_cache && frame.vad_cache_size > 0) {
            const size_t n = frame.vad_cache_size / sizeof(int16_t);
            saved = std::min({n, size_t(256 * per_ms), history});
            std::copy_n(frame.vad_cache + n - saved, saved, pcm.data());
        }
        const auto keep = std::min(frame.data_size / sizeof(int16_t), pcm.size() - saved);
        std::copy_n(frame.data, keep, pcm.data() + saved);
        saved += keep;
        return transition(State::speaking, 0x001000, "speech_start");
    }

public:
    void abort_capture() {
        if (state != State::armed && state != State::follow_up && state != State::speaking) return;
        stop_upload();
        trace::fail(trace::Fault::capture_failed);
        finish_recording(saved, CaptureEnd::discard);
    }

    esp_err_t advance(const afe_fetch_result_t& frame) {
        const unsigned samples = frame.data_size / sizeof(int16_t);
        fetched += samples;
        const bool speech = frame.vad_state == VAD_SPEECH;
        const bool answering = state == State::playing || state == State::waiting || state == State::done;
        if (frame.wakeup_state == WAKENET_DETECTED && (state == State::idle || answering)) {
            if (state == State::idle && !maintenance::enter_dialogue()) return ESP_OK;
            const unsigned dma_at_wake = dropped_blocks();
            const unsigned queue_at_wake = queue_drops;
            // The fetched frame remains valid until the next AFE fetch.
            interrupted = answering && interrupt_reply();
            if (answering && !interrupted && reply_state() != Reply::finished) return ESP_OK;
            trace::begin();
            dma_before = dma_at_wake;
            queue_before = queue_at_wake;
            prepare_turn();
            separated = !speech;
            saved = 0;
            if (speech) {
                saved = std::min<size_t>(samples, recording().size());
                std::copy_n(frame.data, saved, recording().data());
            }
            return transition(State::armed, 0x001010, "wake");
        }
        auto pcm = recording();
        elapsed += samples;
        switch (state) {
        case State::idle:
            break;
        case State::follow_up:
            if (session_failed()) {
                trace::fail(trace::Fault::transport);
                finish_recording(0, CaptureEnd::discard);
                return transition(State::error, 0x100000, "failed");
            }
            if (esp_timer_get_time() >= follow_up_deadline) {
                trace::mark(window_open ? "window_timeout" : "no_quiet_gap");
                trace::fail(trace::Fault::no_command);
                finish_recording(0, CaptureEnd::discard);
                return transition(State::cancelling, 0x000004, "no_command");
            }
            // Drain pre-existing mic and AFE backlog before showing turquoise.
            if (!window_open) {
                if (elapsed <= pending_audio || speech) {
                    quiet = 0;
                    break;
                }
                quiet += samples;
                if (quiet < 96 * per_ms) break;
                window_open = true;
                quiet = 0;
                // Allow the 128 ms speech detector to confirm an onset at the edge.
                follow_up_deadline = esp_timer_get_time() + 8128000;
                trace::mark("window_open");
                return show(0x001010);
            }
            if (!speech) {
                quiet += samples;
                break;
            }
            return start_speech(frame, quiet);
        case State::armed:
            // A short VAD tail belongs to the wake phrase. Longer continuous
            // speech can already contain the command, so keep it from detection.
            if (!separated && speech) {
                auto keep = std::min<size_t>(samples, pcm.size() - saved);
                std::copy_n(frame.data, keep, pcm.data() + saved);
                saved += keep;
                // After a loud reply the wake tail plus VAD hangover lasted
                // up to 928 ms on this board. Keep the entire prefix locally.
                if (elapsed >= (interrupted ? 992u : 544u) * per_ms)
                    return transition(State::speaking, 0x001000, "continuous_speech");
            }
            if (!speech && !separated) {
                std::fill_n(pcm.data(), saved, 0);
                saved = 0;
                separated = true;
            }
            if (speech && separated) return start_speech(frame, elapsed - samples);
            if (elapsed >= 6500 * per_ms) {
                trace::fail(trace::Fault::no_command);
                finish_recording(saved, CaptureEnd::discard);
                return transition(State::cancelling, 0x000004, "no_command");
            }
            break;
        case State::speaking: {
            const auto keep = std::min<size_t>(samples, pcm.size() - saved);
            std::copy_n(frame.data, keep, pcm.data() + saved);
            saved += keep;
            quiet = speech ? 0 : quiet + samples;
            const auto dma = dropped_blocks() - dma_before;
            const auto queue = queue_drops.load() - queue_before;
            if (dma || queue || quiet >= 288 * per_ms || elapsed >= 15000 * per_ms) {
                if (dma || queue) stop_upload();
                trace::capture(pcm.first(saved), dma, queue, uxQueueMessagesWaiting(mic_blocks));
                if (dma || queue) {
                    trace::fail(trace::Fault::overrun);
                    finish_recording(saved, CaptureEnd::discard);
                    return transition(State::error, 0x100000, "capture_overrun");
                }
                finish_recording(saved, CaptureEnd::commit);
                return transition(State::done, 0x101010, quiet ? "speech_end" : "speech_limit");
            }
            publish_audio(saved);
            break;
        }
        case State::done:
            if (elapsed >= 240 * per_ms) return transition(State::waiting, 0x090010, "waiting");
            break;
        case State::waiting:
        case State::playing:
            switch (reply_state()) {
            case Reply::follow_up:
                saved = 0;
                dma_before = dropped_blocks();
                queue_before = queue_drops;
                trace::begin(true);
                prepare_turn();
                window_open = false;
                pending_audio = queued_samples.load() - fetched;
                // Abort if the pipeline cannot settle, e.g. sustained speech.
                follow_up_deadline = esp_timer_get_time() + 2000000;
                return transition(State::follow_up, 0x090010, "follow_up");
            case Reply::interrupted:
            case Reply::interruptible_operation:
            case Reply::waiting: break;
            case Reply::playing:
                if (state != State::playing) return transition(State::playing, 0x001020, "playing");
                break;
            case Reply::finished: return transition(State::idle, 0x000004, "idle");
            case Reply::failed: return transition(State::error, 0x100000, "failed");
            }
            break;
        case State::cancelling:
        case State::error:
            if (reply_state() != Reply::waiting && (state == State::cancelling || elapsed >= 1500 * per_ms))
                return transition(State::idle, 0x000004, "idle");
            break;
        }
        return ESP_OK;
    }
};
} // namespace

esp_err_t listen(i2c_master_bus_handle_t bus) {
    auto* models = srmodel_load(bundle);
    if (!models) return ESP_ERR_NOT_FOUND;
    auto* wake = esp_srmodel_filter(models, "wn9_jarvis_tts", nullptr);
    auto* vad = esp_srmodel_filter(models, "vadnet", nullptr);
    if (!wake || !vad) {
        ESP_LOGE(tag, "missing wake or VAD model");
        return ESP_ERR_NOT_FOUND;
    }
    ESP_LOGI(tag, "models=%s,%s", wake, vad);
    // Nominal spacing for the Waveshare board, in metres.
    static const plane_coord_t coords[] = {{-0.0175f, 0, 0}, {0.0175f, 0, 0}};
    const afe_input_layout_t layout{"MMR", coords};
    auto* cfg = afe_config_init_with_layout(&layout, models, AFE_TYPE_FAR_FIELD, AFE_MODE_HIGH_PERF);
    if (!cfg) return ESP_ERR_NO_MEM;
    cfg->wakenet_init = true;
    cfg->wakenet_model_name = wake;
    cfg->vad_init = true;
    cfg->vad_model_name = vad;
    cfg->vad_min_speech_ms = 128;
    cfg->vad_min_noise_ms = 256;
    cfg->vad_delay_ms = 224;
    cfg->ns_init = true;
    cfg->afe_ns_mode = AFE_NS_MODE_WEBRTC;
    cfg->aec_init = true;
    cfg->se_init = true;
    cfg->afe_perferred_core = 1;
    // Reserve internal DMA-capable memory for I2S and task stacks.
    cfg->memory_alloc_mode = AFE_MEMORY_ALLOC_MORE_PSRAM;
    api = esp_afe_handle_from_config(cfg);
    if (api) pipeline = api->create_from_config(cfg);
    afe_config_free(cfg);
    if (!pipeline) return ESP_FAIL;
    if (api->set_wakenet_threshold(pipeline, 1, jarvis_threshold) != 1) {
        ESP_LOGE(tag, "WakeNet threshold rejected");
        api->destroy(pipeline);
        pipeline = nullptr;
        return ESP_FAIL;
    }
    ESP_LOGI(tag, "wake threshold=%.2f", jarvis_threshold);
    api->print_pipeline(pipeline);
    const int chunk = api->get_feed_chunksize(pipeline);
    if (chunk <= 0 || chunk > 1600 || api->get_feed_channel_num(pipeline) != 3 ||
        api->get_samp_rate(pipeline) != 16000) return ESP_ERR_INVALID_SIZE;
#ifndef SPEAKER_WAKE_TEST
    ESP_RETURN_ON_ERROR(start_dialogue(), tag, "dialogue");
#else
    ESP_LOGI(tag, "local wake test, network disabled");
#endif
    // Keep draining AFE while TLS and resampling compete for CPU time.
    vTaskPrioritySet(nullptr, 6);
    // Keep draining DMA when AFE stalls during TLS. The queue stays empty
    // in steady state and holds up to 1.5 s at the current 1024-frame chunk.
    static StaticQueue_t control;
    constexpr unsigned depth = 24;
    const size_t bytes = chunk * 3 * sizeof(int16_t);
    auto* storage = static_cast<uint8_t*>(heap_caps_malloc(depth * bytes, MALLOC_CAP_SPIRAM));
    if (!storage) return ESP_ERR_NO_MEM;
    mic_blocks = xQueueCreateStatic(depth, bytes, storage, &control);
    if (!mic_blocks) return ESP_ERR_NO_MEM;
    ESP_RETURN_ON_ERROR(start_capture(bus), tag, "capture");
    // Both feed and fetch perform DSP. Keep feed off the main task's core.
    if (xTaskCreatePinnedToCore(capture, "mic", 4096, xTaskGetCurrentTaskHandle(), 15, nullptr, 1) != pdPASS) {
        stop_capture();
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreatePinnedToCore(feed, "afe_feed", 8192, xTaskGetCurrentTaskHandle(), 8, nullptr, 1) != pdPASS) {
        stopped = true;
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        stop_capture();
        return ESP_ERR_NO_MEM;
    }
#ifdef SPEAKER_WAKE_TEST
    unsigned detections = 0, speech_starts = 0;
    bool speaking = false;
    int64_t clear_at = 0;
    esp_err_t result = show(0x080008);
#else
    static Turn turn;
    esp_err_t result = show(0x000004);
#endif
    ESP_LOGI(tag, "ready MMR feed=%d fetch=%d", chunk, api->get_fetch_chunksize(pipeline));
    unsigned processed = 0;
    while (result == ESP_OK && !stopped.load()) {
        const auto* frame = api->fetch(pipeline);
        if (!frame || frame->ret_value != ESP_OK || !frame->data || frame->data_size <= 0) break;
        processed += frame->data_size / sizeof(int16_t);
#ifdef SPEAKER_WAKE_TEST
        const auto now = esp_timer_get_time();
        if (!speaking && frame->vad_state == VAD_SPEECH)
            ESP_LOGI(tag, "local speech=%u", ++speech_starts);
        speaking = frame->vad_state == VAD_SPEECH;
        if (frame->wakeup_state == WAKENET_DETECTED) {
            ESP_LOGI(tag, "local hits=%u", ++detections);
            clear_at = now + 350000;
            result = show(0x001000);
        } else if (clear_at && now >= clear_at) {
            clear_at = 0;
            result = show(0x080008);
        }
#else
        maintenance::heartbeat(capture_drops());
        result = turn.advance(*frame);
#endif
        if (processed >= sample_rate * 15) {
            processed -= sample_rate * 15;
            maintenance::event(tag, "alive drops=%u queued=%u internal=%u psram=%u", capture_drops(),
                               unsigned(uxQueueMessagesWaiting(mic_blocks)),
                               unsigned(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
                               unsigned(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
            ESP_LOGI(tag, "alive drops=%u queued=%u internal=%zu psram=%zu stack=%u", capture_drops(),
                     unsigned(uxQueueMessagesWaiting(mic_blocks)),
                     heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                     heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                     unsigned(uxTaskGetStackHighWaterMark(nullptr)));
        }
    }
#ifndef SPEAKER_WAKE_TEST
    turn.abort_capture();
    stop_dialogue_input();
#endif
    stopped = true;
    ulTaskNotifyTake(pdFALSE, portMAX_DELAY);
    ulTaskNotifyTake(pdFALSE, portMAX_DELAY);
    stop_capture();
    api->destroy(pipeline);
    esp_srmodel_deinit(models);
    return ESP_FAIL;
}
} // namespace diag
