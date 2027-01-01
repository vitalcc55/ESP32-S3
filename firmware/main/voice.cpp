#include "voice.hpp"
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
#include <memory>

namespace diag {
namespace {
constexpr char tag[] = "voice";
constexpr float jarvis_threshold = 0.46f;
extern const uint8_t bundle[] asm("_binary_srmodels_bin_start");
const esp_afe_sr_iface_t* api{};
esp_afe_sr_data_t* pipeline{};
srmodel_list_t* models{};
std::atomic_bool stopped{};
QueueHandle_t mic_blocks;
std::atomic_uint queue_drops{}, queued_samples{};
unsigned capture_drops() { return dropped_blocks() + queue_drops.load(); }

void mark_frontend_stopped() {
    maintenance::audio_stopped();
#ifndef SPEAKER_WAKE_TEST
    // Close cloud admission immediately, even while the owner waits in AFE fetch.
    request_dialogue_stop();
#endif
    stopped = true;
}

void capture(void* owner) {
    const int count = api->get_feed_chunksize(pipeline);
    auto* raw = new (std::nothrow) DmaBlock;
    auto* mmr = new (std::nothrow) int16_t[count * 3];
    int filled = 0;
    while (raw && mmr && !stopped.load()) {
        if (read_dma_block(*raw) != ESP_OK) break;
        // ES7210 in 2 x 32-bit mode gives RMNM. AFE consumes MMR.
        for (const auto& frame : *raw) {
            mmr[3*filled] = frame[1];
            mmr[3*filled+1] = frame[3];
            mmr[3*filled+2] = frame[0];
            if (++filled != count) continue;
            queued_samples.fetch_add(count);
            if (xQueueSend(mic_blocks, mmr, 0) != pdTRUE) {
                queued_samples.fetch_sub(count);
                ++queue_drops;
            }
            filled = 0;
        }
    }
    mark_frontend_stopped();
    delete raw;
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
    mark_frontend_stopped();
    delete[] mmr;
    xTaskNotifyGive(static_cast<TaskHandle_t>(owner));
    vTaskDelete(nullptr);
}

enum class State { idle, armed, follow_up, recording_speech, capture_finished, waiting, playing, cancelling, error };
constexpr unsigned per_ms = sample_rate / 1000;
constexpr unsigned vad_speech_confirmation_ms = 128;
constexpr unsigned follow_up_window_ms = 8000;

enum class CaptureStop { none, lost_frames, silence, duration_limit };
constexpr CaptureStop capture_stop(bool lost_frames, unsigned quiet_samples, unsigned elapsed_samples) {
    if (lost_frames) return CaptureStop::lost_frames;
    if (quiet_samples >= 288 * per_ms) return CaptureStop::silence;
    if (elapsed_samples >= 15000 * per_ms) return CaptureStop::duration_limit;
    return CaptureStop::none;
}

class Turn {
    State state = State::idle;
    unsigned elapsed = 0;
    unsigned quiet = 0;
    int64_t follow_up_deadline = 0;
    unsigned fetched = 0, pending_samples = 0;
    bool window_open = false;
    bool separated = false;
    bool interrupted = false;
    size_t saved = 0;
    unsigned dma_before = 0, queue_before = 0;

    esp_err_t transition(State next, uint32_t color, const char* event = nullptr) {
        if (event) trace::mark(event);
        state = next;
        elapsed = quiet = 0;
        return show(color);
    }

    esp_err_t return_to_idle() {
        saved = 0;
        maintenance::leave_dialogue();
        return transition(State::idle, 0x000004, "idle");
    }

    void append_audio(std::span<const int16_t> samples) {
        auto dst = recording().subspan(saved);
        const size_t count = std::min(dst.size(), samples.size());
        if (count) std::copy_n(samples.data(), count, dst.data());
        saved += count;
    }

    esp_err_t begin_recording(const char* event) {
        const auto result = transition(State::recording_speech, 0x001000, event);
        // No PCM may leave until the recording indication succeeds.
        if (result == ESP_OK && dropped_blocks() == dma_before && queue_drops == queue_before)
            publish_audio(saved);
        return result;
    }

    esp_err_t start_speech(const afe_fetch_result_t& frame, size_t history) {
        saved = 0;
        if (frame.vad_cache && frame.vad_cache_size > 0) {
            const size_t n = frame.vad_cache_size / sizeof(int16_t);
            const size_t keep = std::min({n, size_t(256 * per_ms), history});
            append_audio({frame.vad_cache + n - keep, keep});
        }
        append_audio({frame.data, frame.data_size / sizeof(int16_t)});
        return begin_recording("speech_start");
    }

public:
    void abort_capture() {
        if (state != State::armed && state != State::follow_up && state != State::recording_speech) return;
        stop_upload();
        trace::fail(trace::Fault::capture_failed);
        finish_recording(saved, CaptureEnd::discard);
    }

    esp_err_t advance(const afe_fetch_result_t& frame) {
        const unsigned samples = frame.data_size / sizeof(int16_t);
        fetched += samples;
        // Capture owns the recording prefix. Once sealed, expiry can close
        // upload admission but must not publish recorded a second time.
        const bool capturing = state == State::armed || state == State::recording_speech;
        if ((capturing || state == State::capture_finished || state == State::waiting) &&
            initial_link_expired()) {
            if (capturing) finish_recording(saved, CaptureEnd::discard);
            return transition(State::error, 0x100000, "failed");
        }
        const bool speech = frame.vad_state == VAD_SPEECH;
        const bool answering = state == State::playing || state == State::waiting || state == State::capture_finished;
        if (frame.wakeup_state == WAKENET_DETECTED && (state == State::idle || answering)) {
            if (state == State::idle && !maintenance::enter_dialogue()) return ESP_OK;
            const unsigned dma_at_wake = dropped_blocks();
            const unsigned queue_at_wake = queue_drops;
            // The fetched frame remains valid until the next AFE fetch.
            interrupted = answering && interrupt_reply();
            if (answering && !interrupted && dialogue_status() != DialogueStatus::finished) return ESP_OK;
            trace::begin();
            dma_before = dma_at_wake;
            queue_before = queue_at_wake;
            prepare_turn(interrupted ? TurnOrigin::continuation : TurnOrigin::initial_wake);
            separated = !speech;
            saved = 0;
            if (speech) append_audio({frame.data, samples});
            return transition(State::armed, 0x001010);
        }
        auto pcm = recording();
        elapsed += samples;
        switch (state) {
        case State::idle:
            break;
        case State::follow_up: {
            if (session_failed()) {
                trace::fail(trace::Fault::transport);
                finish_recording(0, CaptureEnd::discard);
                return transition(State::error, 0x100000, "failed");
            }
            if (esp_timer_get_time() >= follow_up_deadline) {
                trace::mark(window_open ? "window_timeout" : "no_quiet_gap");
                trace::fail(trace::Fault::no_command);
                finish_recording(0, CaptureEnd::discard);
                return transition(State::cancelling, 0x000004);
            }
            const bool before_boundary = pending_samples != 0;
            pending_samples -= std::min(pending_samples, samples);
            // Drain pre-existing mic and AFE backlog before showing turquoise.
            if (!window_open) {
                if (before_boundary || speech) {
                    quiet = 0;
                    break;
                }
                quiet += samples;
                if (quiet < 96 * per_ms) break;
                const auto result = show(0x001010);
                if (result != ESP_OK) return result;
                window_open = true;
                // Audio may have accumulated while waiting for the quiet gap
                // or drawing the ring. Exclude that entire prefix from capture.
                pending_samples = queued_samples.load() - fetched;
                separated = true;
                quiet = 0;
                // Confirm speech which began at the end of the user-visible window.
                follow_up_deadline = esp_timer_get_time() + 1000LL * (follow_up_window_ms + vad_speech_confirmation_ms);
                trace::mark("window_open");
                break;
            }
            if (before_boundary) {
                // A fetch frame crossing the boundary is excluded too.
                // Ongoing speech from this prefix needs a new quiet gap.
                separated = !speech;
                break;
            }
            if (!speech) {
                separated = true;
                quiet += samples;
                break;
            }
            if (separated) return start_speech(frame, quiet);
            break;
        }
        case State::armed:
            // A short VAD tail belongs to the wake phrase. Longer continuous
            // speech can already contain the command, so keep it from detection.
            if (!separated && speech) {
                append_audio({frame.data, samples});
                // After a loud reply the wake tail plus VAD hangover lasted
                // up to 928 ms on this board. Keep the entire prefix locally.
                if (elapsed >= (interrupted ? 992u : 544u) * per_ms)
                    return begin_recording("continuous_speech");
            }
            if (!speech && !separated) {
                if (saved) std::fill_n(pcm.data(), saved, 0);
                saved = 0;
                separated = true;
            }
            if (speech && separated) return start_speech(frame, elapsed - samples);
            if (elapsed >= 6500 * per_ms) {
                trace::fail(trace::Fault::no_command);
                finish_recording(saved, CaptureEnd::discard);
                return transition(State::cancelling, 0x000004);
            }
            break;
        case State::recording_speech: {
            append_audio({frame.data, samples});
            quiet = speech ? 0 : quiet + samples;
            const auto dma = dropped_blocks() - dma_before;
            const auto queue = queue_drops.load() - queue_before;
            const auto reason = capture_stop(dma || queue, quiet, elapsed);
            if (reason != CaptureStop::none) {
                if (reason == CaptureStop::lost_frames) stop_upload();
                if (pcm.empty()) trace::mark("capture_unavailable");
                else trace::capture(pcm.first(saved), dma, queue, uxQueueMessagesWaiting(mic_blocks));
                if (reason == CaptureStop::lost_frames) {
                    trace::fail(trace::Fault::overrun);
                    finish_recording(saved, CaptureEnd::discard);
                    return transition(State::error, 0x100000, "capture_overrun");
                }
                finish_recording(saved, CaptureEnd::commit);
                return transition(State::capture_finished, 0x101010, reason == CaptureStop::silence ? "speech_end" : "speech_limit");
            }
            publish_audio(saved);
            break;
        }
        case State::capture_finished:
            if (elapsed >= 240 * per_ms) return transition(State::waiting, 0x090010, "waiting");
            break;
        case State::waiting:
        case State::playing:
            switch (dialogue_status()) {
            case DialogueStatus::follow_up:
                saved = 0;
                dma_before = dropped_blocks();
                queue_before = queue_drops;
                trace::begin(true);
                prepare_turn(TurnOrigin::continuation);
                window_open = false;
                pending_samples = queued_samples.load() - fetched;
                // Abort if the pipeline cannot settle, e.g. sustained speech.
                follow_up_deadline = esp_timer_get_time() + 2000000;
                return transition(State::follow_up, 0x090010);
            case DialogueStatus::waiting:
                if (state != State::waiting) return transition(State::waiting, 0x090010, "waiting");
                break;
            case DialogueStatus::playing:
                if (state != State::playing) return transition(State::playing, 0x001020, "playing");
                break;
            case DialogueStatus::finished: return return_to_idle();
            case DialogueStatus::failed: return transition(State::error, 0x100000, "failed");
            }
            break;
        case State::cancelling:
        case State::error:
            if (dialogue_status() != DialogueStatus::waiting && (state == State::cancelling || elapsed >= 1500 * per_ms))
                return return_to_idle();
            break;
        }
        return ESP_OK;
    }
};

esp_err_t configure_frontend() {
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
    cfg->vad_min_speech_ms = vad_speech_confirmation_ms;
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
        return ESP_FAIL;
    }
    ESP_LOGI(tag, "wake threshold=%.2f", jarvis_threshold);
    api->print_pipeline(pipeline);
    const int chunk = api->get_feed_chunksize(pipeline);
    if (chunk <= 0 || chunk > 1600 || api->get_feed_channel_num(pipeline) != 3 ||
        api->get_samp_rate(pipeline) != 16000) return ESP_ERR_INVALID_SIZE;
    return ESP_OK;
}

void release_frontend() {
    if (pipeline) api->destroy(pipeline);
    pipeline = nullptr;
    esp_srmodel_deinit(models);
    models = nullptr;
}

esp_err_t run_capture(i2c_master_bus_handle_t bus, [[maybe_unused]] const char* realtime_key) {
    const int chunk = api->get_feed_chunksize(pipeline);
    // Keep draining AFE while TLS and resampling compete for CPU time.
    vTaskPrioritySet(nullptr, 6);
    // Keep draining DMA when AFE stalls during TLS. The queue stays empty
    // in steady state and holds up to 1.5 s at the current 1024-frame chunk.
    static StaticQueue_t control;
    constexpr unsigned depth = 24;
    const size_t bytes = chunk * 3 * sizeof(int16_t);
    std::unique_ptr<uint8_t, decltype(&heap_caps_free)> storage(
        static_cast<uint8_t*>(heap_caps_malloc(depth * bytes, MALLOC_CAP_SPIRAM)), heap_caps_free);
    if (!storage) return ESP_ERR_NO_MEM;
    mic_blocks = xQueueCreateStatic(depth, bytes, storage.get(), &control);
    if (!mic_blocks) return ESP_ERR_NO_MEM;
    ESP_RETURN_ON_ERROR(start_capture(bus), tag, "capture");
    // Both feed and fetch perform DSP. Keep feed off the main task's core.
    if (xTaskCreatePinnedToCore(capture, "mic", 4096, xTaskGetCurrentTaskHandle(), 15, nullptr, 1) != pdPASS) {
        mark_frontend_stopped();
        stop_capture();
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreatePinnedToCore(feed, "afe_feed", 8192, xTaskGetCurrentTaskHandle(), 8, nullptr, 1) != pdPASS) {
        mark_frontend_stopped();
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        stop_capture();
        return ESP_ERR_NO_MEM;
    }
#ifdef SPEAKER_WAKE_TEST
    ESP_LOGI(tag, "local wake test, network disabled");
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
        if (!frame || frame->ret_value != ESP_OK || !frame->data || frame->data_size <= 0 || stopped.load()) break;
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
        // First real output proves that capture and feed have both started.
        if (realtime_key) {
            result = start_dialogue(realtime_key);
            realtime_key = nullptr;
            if (result != ESP_OK) break;
        }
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
    mark_frontend_stopped();
#ifndef SPEAKER_WAKE_TEST
    turn.abort_capture();
    stop_dialogue();
#endif
    ulTaskNotifyTake(pdFALSE, portMAX_DELAY);
    ulTaskNotifyTake(pdFALSE, portMAX_DELAY);
    stop_capture();
    maintenance::leave_dialogue();
    return result == ESP_OK ? ESP_FAIL : result;
}
} // namespace

esp_err_t initialize_voice_frontend() {
    models = srmodel_load(bundle);
    if (!models) {
        mark_frontend_stopped();
        return ESP_ERR_NOT_FOUND;
    }
    const auto result = configure_frontend();
    if (result != ESP_OK) {
        mark_frontend_stopped();
        release_frontend();
    }
    return result;
}

esp_err_t listen(i2c_master_bus_handle_t bus, const char* realtime_key) {
    const auto result = run_capture(bus, realtime_key);
    mark_frontend_stopped();
    release_frontend();
    return result;
}
} // namespace diag
