#include "realtime.hpp"
#include "diagnostics.hpp"
#include "volume.hpp"
#include "esp_timer.h"
#include "cJSON.h"
#include "esp_ae_rate_cvt.h"
#include "esp_check.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_websocket_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "mbedtls/base64.h"
#include <algorithm>
#include <atomic>
#include <cstring>
#include <ctime>
#include <string_view>

namespace diag {
bool online();
void set_interactive_wifi(bool active);
esp_err_t start_network(char (&key)[256]);

namespace {
using trace::Fault;
constexpr char tag[] = "dialogue";
constexpr char update[] = R"({
  "type": "session.update",
  "session": {
    "type": "realtime",
    "instructions": "Ты домашняя колонка. Отвечай по-русски кратко, одним предложением. Игнорируй остаток фразы активации «Привет ESP». Для команд громкости колонки («громкость шесть», «поставь громкость на шесть», «громче», «тише») и запроса текущего уровня сначала молча вызови speaker_volume один раз. «Максимальная громкость», «на максимум» и «на полную» означают action 10. «Минимальная громкость» и «на минимум» означают action 1. Даже без слова «громкость» это команды колонки. «Сделай громче», «погромче», «прибавь» — строго louder, плюс 0,5. «Сделай тише», «потише», «убавь» — строго quieter, минус 0,5. Если направление неясно, переспроси. После результата назови фактический уровень по-русски, например «Громкость шесть с половиной». Для нуля, отключения звука или чисел вне 1–10 объясни диапазон без вызова функции. Не управляй другими устройствами.",
    "output_modalities": [
      "audio"
    ],
    "audio": {
      "input": {
        "format": {
          "type": "audio/pcm",
          "rate": 24000
        },
        "turn_detection": null
)"
#ifdef SPEAKER_TRACE_ASR
R"(,"transcription":{"model":"gpt-4o-mini-transcribe","language":"ru"})"
#endif
R"(
      },
      "output": {
        "format": {
          "type": "audio/pcm",
          "rate": 24000
        },
        "voice": "marin"
      }
    },
    "tools": [
      {
        "type": "function",
        "name": "speaker_volume",
        "description": "Уровень громкости этой колонки. Число задаёт уровень. louder и quieter изменяют на полшага. get запрашивает уровень.",
        "parameters": {
          "type": "object",
          "properties": {
            "action": {
              "type": "string",
              "enum": [
                "1",
                "2",
                "3",
                "4",
                "5",
                "6",
                "7",
                "8",
                "9",
                "10",
                "louder",
                "quieter",
                "get"
              ]
            }
          },
          "required": [
            "action"
          ],
          "additionalProperties": false
        }
      }
    ]
  }
})";
constexpr size_t input_limit = 16 * 16000, output_limit = 24 * 24000;
constexpr size_t chunk_samples = 512; // 32 ms of 16 kHz PCM
constexpr size_t scratch_samples = 1024;
constexpr size_t packet_size = 3000; // 1024 PCM16 samples in Base64 plus JSON
constexpr size_t message_limit = 128 * 1024;
constexpr EventBits_t created = 1, updated = 2, complete = 4, failure = 8, recorded = 16, tool = 32;
// Capture owns wake/recorded. Replacing a failed socket must never clear them.
constexpr EventBits_t wake = 64, responding = 128;
constexpr EventBits_t progress = 256, discarding = 512;
constexpr EventBits_t socket_bits = created | updated | complete | failure | tool | responding;
constexpr unsigned renew_seconds = 50 * 60;
EventGroupHandle_t events;
TaskHandle_t worker;
std::atomic<Reply> state{Reply::finished};
char key[256];
int16_t *input, *answer, *converted;
char *message, *packet;
size_t captured, stored_samples, received, used;
std::atomic_size_t published{};
int64_t wake_at;
std::atomic_size_t available{};
char call_id[128], action[12];
size_t played;
unsigned max_write_gap;

const char* field(cJSON* obj, const char* name) {
    auto* value = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(obj, name));
    return value ? value : "";
}

EventBits_t reject(Fault reason) {
    if (xEventGroupGetBits(events) & responding) trace::fail(reason);
    return failure;
}

EventBits_t handle(cJSON* obj) {
    if (!obj) {
        ESP_LOGW(tag, "invalid JSON");
        return reject(Fault::protocol);
    }
    auto* type = field(obj, "type");
    if (!strcmp(type, "session.created")) {
        std::string_view model = field(cJSON_GetObjectItemCaseSensitive(obj, "session"), "model");
        if (model != "gpt-realtime-2.1" && !model.starts_with("gpt-realtime-2.1-")) return reject(Fault::model);
        return created;
    }
    if (!strcmp(type, "session.updated")) {
        return updated;
    }
    if (!strcmp(type, "error")) {
        ESP_LOGW(tag, "API error");
        return reject(Fault::api);
    }
    // An idle socket must not feed the playout buffer, change the volume,
    // or write to another turn's diagnostics.
    if (!(xEventGroupGetBits(events) & responding)) return 0;
    if (!strcmp(type, "conversation.item.input_audio_transcription.completed")) {
        trace::transcript(field(obj, "transcript"));
        return 0;
    }
    if (!strcmp(type, "conversation.item.input_audio_transcription.failed")) {
        trace::mark("asr_failed");
        return 0;
    }
    if (xEventGroupGetBits(events) & complete) return 0;
    if (!strcmp(type, "response.output_audio.delta")) {
        const auto* data = reinterpret_cast<const unsigned char*>(field(obj, "delta"));
        auto* dest = reinterpret_cast<unsigned char*>(answer + received);
        size_t bytes{};
        if (strlen(reinterpret_cast<const char*>(data)) / 4 * 3 > (output_limit - received)*2 + 2)
            return reject(Fault::audio_limit);
        if (!*data || mbedtls_base64_decode(dest, (output_limit - received)*2, &bytes, data,
                                  strlen(reinterpret_cast<const char*>(data))) || bytes % 2) {
            ESP_LOGW(tag, "invalid or oversized audio");
            return reject(Fault::decode);
        }
        if (!received) trace::first_audio();
        received += bytes / 2;
        available.store(received);
    }
    if (!strcmp(type, "response.done")) {
        auto* response = cJSON_GetObjectItemCaseSensitive(obj, "response");
        if (strcmp(field(response, "status"), "completed")) return reject(Fault::api);
        auto* output = cJSON_GetObjectItemCaseSensitive(response, "output");
        cJSON* item{};
        bool pending = false;
        cJSON_ArrayForEach(item, output) {
            if (strcmp(field(item, "type"), "function_call")) continue;
            const char* id = field(item, "call_id");
            if (call_id[0] && !strcmp(id, call_id)) return 0;
            if (call_id[0] || strcmp(field(item, "name"), "speaker_volume") ||
                !*id || strlen(id) >= sizeof(call_id) ||
                strspn(id, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != strlen(id))
                return reject(Fault::tool);
            auto* args = cJSON_Parse(field(item, "arguments"));
            const char* value = field(args, "action");
            const bool valid = cJSON_IsObject(args) && cJSON_GetArraySize(args) == 1 &&
                               next_volume(12, value) >= 0;
            if (valid) {
                strcpy(call_id, id);
                strcpy(action, value);
                pending = true;
            }
            cJSON_Delete(args);
            if (!valid) return reject(Fault::tool);
        }
        if (pending) return tool;
        trace::mark("response_done");
        return received ? complete : reject(Fault::empty_response);
    }
    return 0;
}

void on_event(void*, esp_event_base_t, int32_t id, void* arg) {
    if (id == WEBSOCKET_EVENT_ERROR || id == WEBSOCKET_EVENT_DISCONNECTED || id == WEBSOCKET_EVENT_CLOSED) {
        if (!(xEventGroupGetBits(events) & (complete | failure))) {
            if (id == WEBSOCKET_EVENT_ERROR && arg) {
                const auto& err = static_cast<esp_websocket_event_data_t*>(arg)->error_handle;
                ESP_LOGW(tag, "http=%d tls=%d socket=%d", err.esp_ws_handshake_status_code,
                         int(err.esp_tls_last_esp_err), err.esp_transport_sock_errno);
            }
            reject(Fault::transport);
        }
        xEventGroupSetBits(events, failure);
        return;
    }
    if (id != WEBSOCKET_EVENT_DATA || (xEventGroupGetBits(events) & failure)) return;
    auto& e = *static_cast<esp_websocket_event_data_t*>(arg);
    if ((e.op_code != 1 && e.op_code != 0) || e.data_len < 0) return;
    if (e.op_code == 1 && e.payload_offset == 0) used = 0;
    if (size_t(e.data_len) > message_limit - used) {
        xEventGroupSetBits(events, reject(Fault::protocol));
        return;
    }
    if (e.data_len) memcpy(message + used, e.data_ptr, e.data_len);
    used += e.data_len;
    if (!e.fin || e.payload_offset + e.data_len != e.payload_len) return;
    message[used] = 0;
    auto* obj = cJSON_ParseWithLength(message, used + 1);
    auto bits = handle(obj);
    cJSON_Delete(obj);
    used = 0;
    if (bits) xEventGroupSetBits(events, bits);
}

bool wait_for(EventBits_t bit, unsigned timeout) {
    const auto bits = xEventGroupWaitBits(events, bit | failure, pdFALSE, pdFALSE, pdMS_TO_TICKS(timeout));
    if (!(bits & (bit | failure))) ESP_LOGW(tag, "setup timeout stage=%u", unsigned(bit));
    return (bits & bit) && !(bits & failure);
}

bool send(esp_websocket_client_handle_t ws, const char* text) {
    const auto len = int(strlen(text));
    const bool ok = online() && !(xEventGroupGetBits(events) & (failure | discarding)) &&
                    esp_websocket_client_send_text(ws, text, len, pdMS_TO_TICKS(5000)) == len;
    if (!ok) reject(online() ? Fault::send : Fault::offline);
    return ok;
}

bool acknowledge_volume(esp_websocket_client_handle_t ws) {
    const auto level = apply_volume(action);
    if (level < 0) return false;
    char result[360];
    snprintf(result, sizeof(result),
             R"({"type":"conversation.item.create","item":{"type":"function_call_output","call_id":"%s","output":"{\"level\":%.1f}"}})",
             call_id, level / 2.0);
    return send(ws, result) && send(ws, R"({"type":"response.create","response":{"tool_choice":"none"}})");
}

bool stream_reply(esp_websocket_client_handle_t ws) {
    // Single producer appends to PSRAM. Only the worker touches I2S and
    // the stateful resampler. 40 ms maps to two complete DMA descriptors.
    constexpr size_t block = 960;
    constexpr size_t prefill = 4 * block;
    esp_ae_rate_cvt_handle_t converter{};
    esp_ae_rate_cvt_cfg_t cfg{24000, 16000, 1, 16, 2, ESP_AE_RATE_CVT_PERF_TYPE_SPEED};
    if (esp_ae_rate_cvt_open(&cfg, &converter)) {
        trace::fail(Fault::resample);
        return false;
    }
    size_t cursor = 0;
    bool started = false, ok = false, acknowledged = false;
    int64_t last_write = 0;
    const auto deadline = esp_timer_get_time() + 45000000;
    while (esp_timer_get_time() < deadline) {
        const auto bits = xEventGroupGetBits(events);
        if ((bits & failure) && !(bits & complete)) break;
        if (bits & tool) {
            xEventGroupClearBits(events, tool);
            if (acknowledged) break;
            // Finish any spoken preamble before changing the DAC gain.
            if (started) {
                started = false;
                if (end_playback() != ESP_OK) break;
            }
            if (!acknowledge_volume(ws)) break;
            acknowledged = true;
        }
        const bool done = bits & complete;
        const auto left = available.load() - cursor;
        if (done && !left) {
            ok = played > 0;
            break;
        }
        if (!done && left < (started ? block : prefill)) {
            vTaskDelay(1);
            continue;
        }
        const auto count = std::min(left, block);
        uint32_t samples = scratch_samples;
        if (esp_ae_rate_cvt_process(converter, answer + cursor, count, converted, &samples)) {
            trace::fail(Fault::resample);
            break;
        }
        cursor += count;
        if (!samples) continue;
        if (!started) {
            started = true;
            if (begin_playback(gain_db()) != ESP_OK) break;
            state = Reply::playing;
            trace::playback(left, done, gain_db());
            last_write = 0;
        }
        if (write_playback({converted, samples}) != ESP_OK) break;
        const auto now = esp_timer_get_time();
        if (last_write) max_write_gap = std::max(max_write_gap, unsigned((now-last_write)/1000));
        last_write = now;
        played += samples;
    }
    if (started && end_playback() != ESP_OK) ok = false;
    if (!ok) trace::fail(esp_timer_get_time() >= deadline ? Fault::timeout : Fault::playback);
    esp_ae_rate_cvt_close(converter);
    return ok;
}

bool upload_audio(esp_websocket_client_handle_t ws) {
    esp_ae_rate_cvt_handle_t converter{};
    esp_ae_rate_cvt_cfg_t cfg{16000, 24000, 1, 16, 2, ESP_AE_RATE_CVT_PERF_TYPE_SPEED};
    if (esp_ae_rate_cvt_open(&cfg, &converter)) {
        trace::fail(Fault::resample);
        return false;
    }
    uint32_t capacity{};
    if (esp_ae_rate_cvt_get_max_out_sample_num(converter, chunk_samples, &capacity) ||
        capacity > scratch_samples) {
        esp_ae_rate_cvt_close(converter);
        trace::fail(Fault::resample);
        return false;
    }
    constexpr char prefix[] = R"({"type":"input_audio_buffer.append","audio":")";
    memcpy(packet, prefix, sizeof(prefix)-1);
    auto* encoded = reinterpret_cast<unsigned char*>(packet + sizeof(prefix)-1);
    size_t cursor = 0, sent = 0, chunks = 0;
    bool ok = false;
    trace::mark("upload_start");
    for (;;) {
        // Clear only the hint, then snapshot the producer's immutable prefix.
        // A notification arriving after this point survives until the next pass.
        const auto bits = xEventGroupClearBits(events, progress);
        const bool done = bits & recorded;
        if ((bits & (failure | discarding)) || (done && !captured)) break;
        const auto limit = done ? captured : published.load();
        const auto count = std::min(chunk_samples, limit - cursor);
        if (done && !count) {
            ok = sent >= 2400 && cursor == captured;
            if (!ok) trace::fail(Fault::resample);
            break;
        }
        if (!done && count < chunk_samples) {
            xEventGroupWaitBits(events, progress | recorded | failure | discarding, pdFALSE, pdFALSE, portMAX_DELAY);
            continue;
        }
        uint32_t n = scratch_samples;
        if (esp_ae_rate_cvt_process(converter, input + cursor, count, converted, &n)) {
            trace::fail(Fault::resample);
            break;
        }
        cursor += count;
        if (!n) continue; // The filter can retain a short fragment.
        size_t bytes{};
        if (mbedtls_base64_encode(encoded, packet_size - sizeof(prefix) - 2, &bytes,
                                  reinterpret_cast<unsigned char*>(converted), 2 * n)) {
            trace::fail(Fault::encode);
            break;
        }
        memcpy(encoded + bytes, "\"}", 3);
        if (xEventGroupGetBits(events) & discarding) break;
        if (!send(ws, packet)) {
            if (!(xEventGroupGetBits(events) & discarding))
                trace::fail(online() ? Fault::send : Fault::offline);
            break;
        }
        if (chunks == 0) trace::mark("first_append");
        ++chunks;
        sent += n;
    }
    esp_ae_rate_cvt_close(converter);
    ESP_LOGI(tag, "uplink chunks=%u input=%u output=%u", unsigned(chunks), unsigned(cursor), unsigned(sent));
    if (ok) trace::mark("uploaded");
    return ok;
}

bool exchange_audio(esp_websocket_client_handle_t ws) {
    if (!upload_audio(ws)) return false;
    xEventGroupSetBits(events, responding);
    if (!send(ws, R"({"type":"input_audio_buffer.commit"})")) return false;
    trace::mark("commit");
    return send(ws, R"({"type":"response.create"})") && stream_reply(ws);
}

void close_session(esp_websocket_client_handle_t& ws) {
    if (!ws) return;
    esp_websocket_client_stop(ws);
    esp_websocket_client_destroy(ws);
    ws = nullptr;
}

esp_websocket_client_handle_t connect_session() {
    if (!online() || time(nullptr) < 1735689600) return nullptr;
    xEventGroupClearBits(events, socket_bits);
    used = 0;
    const auto start = esp_timer_get_time();
    char headers[300];
    snprintf(headers, sizeof(headers), "Authorization: Bearer %s\r\n", key);
    esp_websocket_client_config_t cfg{};
    cfg.uri = "wss://api.openai.com/v1/realtime?model=gpt-realtime-2.1";
    cfg.headers = headers;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.disable_auto_reconnect = true;
    cfg.ping_interval_sec = 20;
    cfg.pingpong_timeout_sec = 10;
    cfg.network_timeout_ms = 10000;
    cfg.buffer_size = 8192;
    cfg.task_stack = 10240;
    cfg.task_prio = 3;
    cfg.task_core_id_set = true;
    cfg.task_core_id = 0;
    auto ws = esp_websocket_client_init(&cfg);
    if (!ws) return nullptr;
    const bool started = esp_websocket_register_events(ws, WEBSOCKET_EVENT_ANY, on_event, nullptr) == ESP_OK &&
                         esp_websocket_client_start(ws) == ESP_OK;
    if (!started) {
        esp_websocket_client_destroy(ws);
        return nullptr;
    }
    if (!wait_for(created, 14000) || !send(ws, update) || !wait_for(updated, 8000)) {
        close_session(ws);
        return nullptr;
    }
    ESP_LOGI(tag, "session ready setup_ms=%u", unsigned((esp_timer_get_time() - start) / 1000));
    return ws;
}

bool healthy(esp_websocket_client_handle_t ws) {
    return ws && online() && !(xEventGroupGetBits(events) & failure) &&
           esp_websocket_client_is_connected(ws);
}

void run(void*) {
    unsigned backoff = 2;
    esp_websocket_client_handle_t ws{};
    int64_t ready_at{};
    for (;;) {
        if (!ws) {
            used = received = played = max_write_gap = 0;
            available = 0;
            call_id[0] = action[0] = 0;
            if (!online() || time(nullptr) < 1735689600) {
                if (!(xEventGroupWaitBits(events, wake, pdFALSE, pdFALSE, pdMS_TO_TICKS(500)) & wake))
                    continue;
            }
            ws = connect_session();
            ready_at = esp_timer_get_time();
        }
        if (ws) {
            backoff = 2;
            const auto remaining = renew_seconds * 1000LL - (esp_timer_get_time() - ready_at) / 1000;
            if (remaining <= 0) {
                close_session(ws);
                continue;
            }
            const auto bits = xEventGroupWaitBits(events, wake | failure, pdFALSE, pdFALSE,
                                                  pdMS_TO_TICKS(remaining));
            if (!(bits & wake)) {
                close_session(ws);
                if (!(bits & failure)) continue;
            }
        }
        if (!ws && !(xEventGroupGetBits(events) & wake)) {
            ESP_LOGW(tag, "session retry_s=%u", backoff);
            xEventGroupWaitBits(events, wake, pdFALSE, pdFALSE, pdMS_TO_TICKS(backoff * 1000));
            backoff = std::min(backoff * 2, 60u);
            if (!(xEventGroupGetBits(events) & wake)) continue;
        }

        // A ready connection contains only configuration. Exactly one
        // captured question can use it, even when the network fails.
        set_interactive_wifi(true);
        trace::mark(ws && ready_at <= wake_at ? "warm" : "cold");
        if (healthy(ws)) trace::mark("configured");
        const auto bits = xEventGroupWaitBits(events, progress | recorded | failure, pdFALSE, pdFALSE, portMAX_DELAY);
        if (!healthy(ws)) {
            close_session(ws);
            if (!(bits & discarding) && (!(bits & recorded) || captured)) {
                trace::mark("reconnect");
                ws = connect_session();
                ready_at = esp_timer_get_time();
                if (healthy(ws)) trace::mark("configured");
            }
        }
        // Reconnect only before upload. A partially sent turn is never replayed.
        const auto pending = xEventGroupWaitBits(events, progress | recorded, pdFALSE, pdFALSE, portMAX_DELAY);
        // Wake alone did not publish PCM. Keep socket state (including any
        // concurrent failure) and the original deadline, never a used session.
        if ((pending & recorded) && !(pending & (progress | discarding)) &&
            !stored_samples && healthy(ws)) {
            set_interactive_wifi(false);
            trace::mark("kept_empty_session");
            trace::finish(0, 0);
            xEventGroupClearBits(events, recorded | wake);
            state = Reply::finished;
            continue;
        }
        bool ok = false;
        if (!(pending & discarding) && (!(pending & recorded) || captured)) {
            if (!online()) trace::fail(Fault::offline);
            else if (time(nullptr) < 1735689600) trace::fail(Fault::clock);
            else if (!healthy(ws)) trace::fail(Fault::websocket);
            else ok = exchange_audio(ws);
        }
        close_session(ws);
        set_interactive_wifi(false);
        // Even after a send failure the microphone may still be writing.
        xEventGroupWaitBits(events, recorded, pdFALSE, pdTRUE, portMAX_DELAY);
        if (!ok && captured) trace::fail(online() ? Fault::transport : Fault::offline);
        trace::finish(played, max_write_gap);
        memset(input, 0, stored_samples * 2);
        memset(answer, 0, received * 2);
        memset(converted, 0, scratch_samples * 2);
        memset(packet, 0, packet_size);
        memset(message, 0, message_limit + 1);
        xEventGroupClearBits(events, discarding | progress | recorded | wake | socket_bits);
        state = ok || !captured ? Reply::finished : Reply::failed;
    }
}
} // namespace

esp_err_t start_dialogue() {
    // IDF 5.5 logs the full Upgrade request on a failed write.
    esp_log_level_set("transport_ws", ESP_LOG_NONE);
    load_volume();
#ifdef SPEAKER_TRACE_ASR
    ESP_LOGI(tag, "diagnostic ASR enabled");
#else
    ESP_LOGI(tag, "diagnostic ASR off");
#endif
    input = static_cast<int16_t*>(heap_caps_malloc(input_limit*2, MALLOC_CAP_SPIRAM));
    answer = static_cast<int16_t*>(heap_caps_malloc(output_limit*2, MALLOC_CAP_SPIRAM));
    converted = static_cast<int16_t*>(heap_caps_malloc(scratch_samples*2, MALLOC_CAP_SPIRAM));
    message = static_cast<char*>(heap_caps_malloc(message_limit+1, MALLOC_CAP_SPIRAM));
    packet = static_cast<char*>(heap_caps_malloc(packet_size, MALLOC_CAP_SPIRAM));
    events = xEventGroupCreate();
    if (!input || !answer || !converted || !message || !packet || !events) return ESP_ERR_NO_MEM;
    if (start_network(key) != ESP_OK) {
        ESP_LOGW(tag, "local mode; check provisioning");
        return ESP_OK;
    }
    return xTaskCreate(run, "dialogue", 12288, nullptr, 3, &worker) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

std::span<int16_t> recording() { return {input, input_limit}; }
Reply reply_state() { return state.load(); }
void connection_lost() { xEventGroupSetBits(events, failure); }
void prepare_turn() {
    if (!worker) return;
    published = 0;
    wake_at = esp_timer_get_time();
    state = Reply::waiting;
    xEventGroupSetBits(events, wake);
}
void publish_audio(size_t samples) {
    if (!worker) return;
    published.store(samples);
    xEventGroupSetBits(events, progress);
}
void stop_upload() {
    if (worker) xEventGroupSetBits(events, discarding);
}
void finish_recording(size_t samples, CaptureEnd end) {
    if (!worker) {
        trace::fail(Fault::unconfigured);
        trace::finish(0, 0);
        memset(input, 0, samples * 2);
        state = Reply::failed;
        return;
    }
    stored_samples = samples;
    captured = end == CaptureEnd::commit ? samples : 0;
    xEventGroupSetBits(events, recorded);
}
}
