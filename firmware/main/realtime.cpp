#include "maintenance.hpp"
#include "realtime.hpp"
#include "diagnostics.hpp"
#include "volume.hpp"
#include "tools.hpp"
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
#include <mutex>

namespace diag {
bool online();
void set_interactive_wifi(bool active);
esp_err_t start_network(char (&key)[256]);

namespace {
using trace::Fault;
constexpr char tag[] = "dialogue";
extern const char instructions[] asm("_binary_speaker_md_start");
constexpr char update[] = R"({
  "type": "session.update",
  "session": {
    "type": "realtime",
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
        "voice": "cedar"
      }
    },
    "tools": [
      {
        "type":"function","name":"search_web",
        "description":"Проверить актуальные факты в интернете. Один самостоятельный поисковый запрос на реплику. Дождись результата и назови источник.",
        "parameters":{"type":"object","properties":{"query":{"type":"string"}},"required":["query"],"additionalProperties":false}
      },
      {
        "type": "function",
        "name": "end_conversation",
        "description": "Завершить текущую беседу по намерению собеседника попрощаться или закончить общение. Не для цитат, пауз или смены задачи.",
        "parameters": {"type":"object","properties":{},"additionalProperties":false}
      },
      {
        "type": "function",
        "name": "speaker_volume",
        "description": "Уровень громкости этой колонки. Число задаёт уровень. louder и quieter изменяют на полшага. get запрашивает уровень.",
        "parameters": {
          "type": "object",
          "properties": {
            "end_after": {
              "type": "boolean",
              "description": "Только если одновременно просят завершить разговор после подтверждения громкости."
            },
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
constexpr size_t input_limit = 16 * 16000, output_limit = 60 * 24000;
constexpr size_t chunk_samples = 512; // 32 ms of 16 kHz PCM
constexpr size_t scratch_samples = 1024;
constexpr size_t packet_size = 3000; // 1024 PCM16 samples in Base64 plus JSON
constexpr size_t message_limit = 128 * 1024;
constexpr EventBits_t created = 1, updated = 2, complete = 4, failure = 8, recorded = 16, tool = 32;
// Capture owns wake/recorded. Replacing a failed socket must never clear them.
constexpr EventBits_t wake = 64, responding = 128;
constexpr EventBits_t progress = 256, discarding = 512;
constexpr EventBits_t handoff = 1024, trimmed = 2048, result_received = 4096, terminal = 8192;
constexpr EventBits_t response_started = 32768;
constexpr EventBits_t response_bits = response_started | complete | tool | responding | trimmed | result_received | terminal;
constexpr EventBits_t socket_bits = created | updated | failure | response_bits;
constexpr EventBits_t input_stopped = 16384;
constexpr unsigned renew_seconds = 50 * 60;
EventGroupHandle_t events;
TaskHandle_t worker;
std::atomic<Reply> state{Reply::finished};
char key[256];
int16_t *inputs[2], *answer, *converted;
unsigned front{};
char *message, *packet;
size_t captured, stored_samples, received, used;
std::atomic_size_t published{};
int64_t wake_at;
std::atomic_size_t available{};
char pending_output_id[128]{};
tools::Batch batch;
size_t played;
unsigned max_write_gap;
std::mutex protocol;
struct AudioItem {
    char id[128]{};
    size_t start{};
};
struct Response {
    AudioItem audio[12]{};
    size_t count{};
    char id[128]{}, item[128]{};
    bool expected{}, done{}, cancelling{}, trimming{};
    unsigned cut_ms{};
};
Response response;
char calls[12][128]{};
size_t call_count{};
int64_t interrupt_time{};
bool output_safe{}, playback_started{};
bool end_after_volume{};
bool conversation_ended{}; // Only the dialogue worker admits an action.

bool valid_id(const char* value) {
    return *value && strlen(value) < 128 &&
           strspn(value, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") == strlen(value);
}

// Deltas from distinct messages (e.g. preamble and answer) are consecutive.
// Keep absolute PCM offsets so each item can be truncated on its own clock.
bool track_item(const char* id) {
    if (!valid_id(id)) return false;
    if (response.count && !strcmp(response.audio[response.count - 1].id, id)) return true;
    if (response.count == std::size(response.audio)) return false;
    for (size_t i = 0; i < response.count; ++i)
        if (!strcmp(response.audio[i].id, id)) return false;
    auto& item = response.audio[response.count++];
    strcpy(item.id, id);
    item.start = received;
    return true;
}

const char* field(const cJSON* obj, const char* name) {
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
        const auto* session = cJSON_GetObjectItemCaseSensitive(obj, "session");
        if (strcmp(field(session, "instructions"), instructions)) {
            ESP_LOGW(tag, "session instructions mismatch");
            return reject(Fault::protocol);
        }
        const auto* audio = cJSON_GetObjectItemCaseSensitive(session, "audio");
        const auto* output = cJSON_GetObjectItemCaseSensitive(audio, "output");
        const auto* voice = field(output, "voice");
        if (!strcmp(voice, "cedar") || !strcmp(voice, "marin")) ESP_LOGI(tag, "voice=%s", voice);
        return updated;
    }
    if (!strcmp(type, "error")) {
        const auto* error = cJSON_GetObjectItemCaseSensitive(obj, "error");
        if (response.cancelling && !strcmp(field(error, "event_id"), "cancel_active") &&
            !strcmp(field(error, "code"), "response_cancel_not_active")) return 0;
        ESP_LOGW(tag, "API error");
        return reject(Fault::api);
    }
    // An idle socket must not feed the playout buffer, change the volume,
    // or write to another turn's diagnostics.
    if (!(xEventGroupGetBits(events) & responding)) return 0;
    if (!strcmp(type, "response.created")) {
        auto* id = field(cJSON_GetObjectItemCaseSensitive(obj, "response"), "id");
        if (!response.expected || !valid_id(id)) return reject(Fault::protocol);
        strcpy(response.id, id);
        response.expected = false;
        return response_started;
    }
    if (!strcmp(type, "conversation.item.truncated")) {
        if (!response.trimming || strcmp(field(obj, "item_id"), response.item)) return 0;
        if (cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(obj, "audio_end_ms")) != response.cut_ms ||
            cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(obj, "content_index")) != 0)
            return reject(Fault::context);
        return trimmed;
    }
    if (!strcmp(type, "conversation.item.done")) {
        auto* item = cJSON_GetObjectItemCaseSensitive(obj, "item");
        if (*pending_output_id && !strcmp(field(item, "type"), "function_call_output") &&
            !strcmp(field(item, "call_id"), pending_output_id)) return result_received;
    }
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
        if (response.done || !response.id[0] || strcmp(field(obj, "response_id"), response.id)) return 0;
        const auto* item = field(obj, "item_id");
        if (!track_item(item) ||
            cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(obj, "content_index")) != 0)
            return reject(Fault::protocol);
        if (state.load() == Reply::interrupted) return 0;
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
        if (state.load() == Reply::interrupted) return 0;
        if (!received) trace::first_audio();
        received += bytes / 2;
        available.store(received);
    }
    if (!strcmp(type, "response.done")) {
        auto* finished = cJSON_GetObjectItemCaseSensitive(obj, "response");
        if (response.done || !response.id[0] || strcmp(field(finished, "id"), response.id)) return 0;
        response.done = true;
        const bool cancelled = !strcmp(field(finished, "status"), "cancelled");
        if (cancelled ? state.load() != Reply::interrupted : strcmp(field(finished, "status"), "completed") != 0)
            return reject(Fault::api);
        auto* output = cJSON_GetObjectItemCaseSensitive(finished, "output");
        cJSON* item{};
        bool pending = false;
        size_t messages = 0;
        cJSON_ArrayForEach(item, output) {
            if (!strcmp(field(item, "type"), "message")) {
                const auto* id = field(item, "id");
                if (messages >= response.count &&
                    (state.load() != Reply::interrupted || !track_item(id))) return reject(Fault::context);
                if (messages >= response.count || strcmp(id, response.audio[messages].id) ||
                    cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(item, "content")) != 1)
                    return reject(Fault::context);
                ++messages;
                continue;
            }
            if (strcmp(field(item, "type"), "function_call")) continue;
            if (strcmp(field(item, "status"), "completed")) return reject(Fault::tool);
            const char* id = field(item, "call_id");
            for (size_t i = 0; i < call_count; ++i)
                if (!strcmp(calls[i], id)) return reject(Fault::tool);
            if (call_count == std::size(calls)) return reject(Fault::tool);
            if (!valid_id(id) || !batch.append(id, field(item, "name"), field(item, "arguments")))
                return reject(Fault::tool);
            strcpy(calls[call_count++], id);
            pending = true;
        }
        if (pending) return tool | terminal;
        if (state.load() == Reply::interrupted) return terminal;
        if (cancelled) return terminal;
        trace::mark("response_done");
        return received ? complete | terminal : reject(Fault::empty_response);
    }
    return 0;
}

void on_event(void*, esp_event_base_t, int32_t id, void* arg) {
    if (id == WEBSOCKET_EVENT_ERROR || id == WEBSOCKET_EVENT_DISCONNECTED || id == WEBSOCKET_EVENT_CLOSED) {
        if (!(xEventGroupGetBits(events) & (complete | failure))) {
            if (id == WEBSOCKET_EVENT_ERROR && arg) {
                const auto& err = static_cast<esp_websocket_event_data_t*>(arg)->error_handle;
                maintenance::event(tag, "http=%d tls=%d socket=%d", err.esp_ws_handshake_status_code,
                                   int(err.esp_tls_last_esp_err), err.esp_transport_sock_errno);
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
    std::lock_guard lock(protocol);
    auto bits = handle(obj);
    cJSON_Delete(obj);
    used = 0;
    if (bits) xEventGroupSetBits(events, bits);
}

bool wait_for(EventBits_t bit, unsigned timeout) {
    const auto bits = xEventGroupWaitBits(events, bit | failure, pdFALSE, pdFALSE, pdMS_TO_TICKS(timeout));
    if (!(bits & (bit | failure))) {
        if (bit == result_received) {
            trace::mark("output_ack_timeout");
            reject(Fault::context);
        } else {
            ESP_LOGW(tag, "event timeout stage=%u", unsigned(bit));
        }
    }
    return (bits & bit) && !(bits & failure);
}

unsigned remaining_ms(int64_t deadline, unsigned limit) {
    if (!deadline) return limit;
    const auto left = (deadline - esp_timer_get_time()) / 1000;
    return left > 0 ? std::min<unsigned>(left, limit) : 0;
}

bool send(esp_websocket_client_handle_t ws, const char* text, int64_t deadline = 0) {
    const auto timeout = remaining_ms(deadline, 5000);
    if (!timeout) {
        reject(Fault::timeout);
        return false;
    }
    const auto len = int(strlen(text));
    const bool ok = online() && !(xEventGroupGetBits(events) & (failure | discarding)) &&
                    esp_websocket_client_send_text(ws, text, len, pdMS_TO_TICKS(timeout)) == len;
    if (!ok) reject(online() ? Fault::send : Fault::offline);
    return ok;
}

bool configure_session(esp_websocket_client_handle_t ws) {
    auto* config = cJSON_Parse(update);
    auto* session = cJSON_GetObjectItemCaseSensitive(config, "session");
    auto* json = session && cJSON_AddStringToObject(session, "instructions", instructions)
                     ? cJSON_PrintUnformatted(config) : nullptr;
    cJSON_Delete(config);
    const bool ok = json && send(ws, json);
    cJSON_free(json);
    return ok;
}

bool request_response(esp_websocket_client_handle_t ws, bool confirmation) {
    {
        std::lock_guard lock(protocol);
        response = {};
        batch = {};
        pending_output_id[0] = 0;
        response.expected = true;
        playback_started = false;
        xEventGroupClearBits(events, response_bits);
        xEventGroupSetBits(events, responding);
    }
    return send(ws, confirmation ? R"({"type":"response.create","response":{"tool_choice":"none"}})"
                                 : R"({"type":"response.create"})");
}

bool stop_tool() { return state.load() == Reply::interrupted || session_failed(); }

char* serialize_tool_output(const tools::Call& call, const cJSON* result) {
    auto* event = cJSON_Parse(R"({"type":"conversation.item.create","item":{"type":"function_call_output"}})");
    auto* item = cJSON_GetObjectItemCaseSensitive(event, "item");
    char* value = cJSON_PrintUnformatted(result);
    char* json = value && cJSON_AddStringToObject(item, "call_id", call.id) &&
                 cJSON_AddStringToObject(item, "output", value) ? cJSON_PrintUnformatted(event) : nullptr;
    cJSON_free(value);
    cJSON_Delete(event);
    return json;
}

bool deliver(esp_websocket_client_handle_t ws, const tools::Call& call, cJSON* output, int64_t deadline) {
    auto* json = output ? serialize_tool_output(call, output) : nullptr;
    cJSON_Delete(output);
    if (!json) {
        // The action may already have taken effect; it is not safe to report cancellation.
        xEventGroupSetBits(events, reject(Fault::tool));
        return false;
    }
    {
        std::lock_guard lock(protocol);
        xEventGroupClearBits(events, result_received);
        strcpy(pending_output_id, call.id);
    }
    const bool acknowledged = send(ws, json, deadline) &&
                              wait_for(result_received, remaining_ms(deadline, 1800));
    cJSON_free(json);
    if (!acknowledged) {
        // A short write or missing ACK leaves server history ambiguous. Retire
        // this socket instead of letting reconcile send a second output for it.
        xEventGroupSetBits(events, failure);
        return false;
    }
    {
        std::lock_guard lock(protocol);
        pending_output_id[0] = 0;
        ++batch.delivered;
    }
    return true;
}

bool dispatch(esp_websocket_client_handle_t ws, bool& searched, bool& volume_used, int64_t deadline) {
    using tools::Kind;
    while (batch.delivered < batch.count) {
        const auto& call = batch.items[batch.delivered];
        if (stop_tool()) return false;
        if (call.kind == Kind::end) {
            conversation_ended = true;
            trace::mark("conversation_end");
            return true;
        }
        const bool search = call.kind == Kind::search;
        cJSON* output;
        if ((search && searched) || (!search && volume_used)) {
            output = cJSON_Parse(R"({"error":"already_requested"})");
        } else {
            if (search) {
                searched = true;
                trace::mark("search_start");
                state = Reply::searching;
            } else {
                volume_used = true;
                conversation_ended = end_after_volume = call.end_after;
            }
            output = tools::execute(call, key, stop_tool);
            if (search) {
                if (stop_tool()) {
                    cJSON_Delete(output);
                    return false;
                }
                trace::mark(output && cJSON_GetObjectItemCaseSensitive(output, "parts")
                            ? "search_ok" : "search_failed");
            }
        }
        if (!deliver(ws, call, output, deadline) || stop_tool()) return false;
        if (search && batch.delivered < batch.count) {
            auto expected = Reply::searching;
            if (!state.compare_exchange_strong(expected, Reply::waiting)) return false;
        }
    }
    return true;
}

// A new capture runs independently of the server acknowledgements.
bool reconcile(esp_websocket_client_handle_t ws) {
    const auto deadline = interrupt_time + 5000000;
    if (!output_safe || !remaining_ms(deadline, 1)) return false;
    if (!wait_for(response_started, remaining_ms(deadline, 1800))) return false;
    const unsigned position = playback_started ? playback_position_ms() : 0;
    char cancel[256]{}, trim[320]{};
    {
        std::lock_guard lock(protocol);
        if (!response.id[0]) return false;
        if (!response.done) {
            response.cancelling = true;
            snprintf(cancel, sizeof(cancel),
                     R"({"type":"response.cancel","event_id":"cancel_active","response_id":"%s"})", response.id);
        }
        trace::truncation(std::min<unsigned>(position, received / 24), received / 24,
                          response.cancelling);
    }
    if (*cancel && !send(ws, cancel, deadline)) return false;
    // The final message list can grow until cancellation becomes terminal.
    if (!wait_for(terminal, remaining_ms(deadline, 2800))) return false;
    const size_t cut = std::min<size_t>(position * 24, received);
    for (size_t i = response.count; i-- > 0;) {
        const auto& item = response.audio[i];
        const size_t end = i + 1 < response.count ? response.audio[i+1].start : received;
        if (cut >= end && end > item.start) break;
        {
            std::lock_guard lock(protocol);
            strcpy(response.item, item.id);
            response.cut_ms = cut > item.start ? (cut - item.start) / 24 : 0;
            xEventGroupClearBits(events, trimmed);
            response.trimming = true;
            snprintf(trim, sizeof(trim),
                     R"({"type":"conversation.item.truncate","item_id":"%s","content_index":0,"audio_end_ms":%u})",
                     response.item, response.cut_ms);
        }
        if (!send(ws, trim, deadline) || !wait_for(trimmed, remaining_ms(deadline, 2800))) return false;
    }
    while (batch.delivered < batch.count) {
        if (!deliver(ws, batch.items[batch.delivered], cJSON_Parse(R"({"error":"cancelled"})"), deadline))
            return false;
    }
    return esp_timer_get_time() < deadline;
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
    bool started = false, ok = false, searched = false, volume_used = false;
    unsigned rounds = 0;
    int64_t last_write = 0;
    const auto deadline = esp_timer_get_time() + 80000000;
    while (esp_timer_get_time() < deadline) {
        const auto bits = xEventGroupGetBits(events);
        if ((bits & failure) && !(bits & complete)) break;
        if (state.load() == Reply::interrupted) break;
        if ((bits & tool) && cursor == available.load()) {
            if (++rounds > 2) break;
            // Finish any spoken preamble before changing the DAC gain.
            if (started) {
                started = false;
                if (end_playback() != ESP_OK) {
                    trace::fail(Fault::playback);
                    xEventGroupSetBits(events, failure);
                    break;
                }
                auto expected = Reply::playing;
                if (!state.compare_exchange_strong(expected, Reply::waiting)) break;
            }
            if (!dispatch(ws, searched, volume_used, deadline)) break;
            if (conversation_ended && !end_after_volume) {
                ok = true;
                break;
            }
            if (stop_tool()) break;
            if (esp_ae_rate_cvt_reset(converter)) {
                trace::fail(Fault::resample);
                break;
            }
            if (searched && state.load() == Reply::waiting) state = Reply::searching;
            memset(answer, 0, received * 2);
            cursor = received = 0;
            available = 0;
            // Never authorize further actions based on untrusted web content.
            if (!request_response(ws, searched || rounds == 2 || conversation_ended ||
                                  call_count == std::size(calls))) break;
            continue;
        }
        const bool done = bits & (complete | tool);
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
            if (begin_playback(gain_db()) != ESP_OK) {
                trace::fail(Fault::playback);
                break;
            }
            auto before = searched ? Reply::searching : Reply::waiting;
            if (!state.compare_exchange_strong(before, Reply::playing)) break;
            playback_started = true;
            trace::playback(left, done, gain_db());
            last_write = 0;
        }
        if (write_playback({converted, samples}) != ESP_OK) {
            trace::fail(Fault::playback);
            break;
        }
        const auto now = esp_timer_get_time();
        if (last_write) max_write_gap = std::max(max_write_gap, unsigned((now-last_write)/1000));
        last_write = now;
        played += samples;
    }
    if (started && end_playback() != ESP_OK) {
        trace::fail(Fault::playback);
        ok = false;
        xEventGroupSetBits(events, failure);
    }
    auto expected = Reply::playing;
    state.compare_exchange_strong(expected, Reply::waiting);
    expected = Reply::searching;
    state.compare_exchange_strong(expected, Reply::waiting);
    if (state.load() == Reply::interrupted) {
        esp_ae_rate_cvt_close(converter);
        return false;
    }
    if (!ok && esp_timer_get_time() >= deadline) trace::fail(Fault::timeout);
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
        if (esp_ae_rate_cvt_process(converter, inputs[front] + cursor, count, converted, &n)) {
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
    end_after_volume = false;
    return request_response(ws, false) && stream_reply(ws);
}

void close_session(esp_websocket_client_handle_t& ws) {
    if (!ws) return;
    esp_websocket_client_stop(ws);
    esp_websocket_client_destroy(ws);
    ws = nullptr;
}

esp_websocket_client_handle_t connect_session() {
    call_count = 0;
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
    if (!wait_for(created, 14000) || !configure_session(ws) || !wait_for(updated, 8000)) {
        close_session(ws);
        return nullptr;
    }
    maintenance::event(tag, "session ready setup_ms=%u", unsigned((esp_timer_get_time() - start) / 1000));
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
        if (xEventGroupGetBits(events) & input_stopped) {
            close_session(ws);
            vTaskDelete(nullptr);
            return;
        }
        if (!ws) {
            used = received = played = max_write_gap = 0;
            available = 0;
            pending_output_id[0] = 0;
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

        // A ready connection serves one conversation, including interruptions.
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
        conversation_ended = false;
        auto next = pending;
        for (;;) {
            if (!(next & discarding) && (!(next & recorded) || captured)) {
                if (!online()) trace::fail(Fault::offline);
                else if (time(nullptr) < 1735689600) trace::fail(Fault::clock);
                else if (!healthy(ws)) trace::fail(Fault::websocket);
                else ok = exchange_audio(ws);
            }
            const bool interrupted = state.load() == Reply::interrupted;
            if (interrupted) {
                // Capture owns the new slot. Its flags survive retirement of A.
                xEventGroupWaitBits(events, handoff, pdFALSE, pdTRUE, portMAX_DELAY);
            } else {
                if (ok && conversation_ended && end_after_volume) trace::mark("conversation_end");
                if (!ok || conversation_ended || (xEventGroupGetBits(events) & input_stopped)) break;
                if (!healthy(ws)) {
                    trace::mark("session_lost");
                    break;
                }
                // Reserve time for capture, upload and playback before the API limit.
                if (esp_timer_get_time() - ready_at >= 57LL * 60 * 1000000 ||
                    call_count == std::size(calls)) {
                    trace::mark("session_limit");
                    break;
                }
            }
            const bool synced = !interrupted || (healthy(ws) && reconcile(ws));
            {
                std::lock_guard lock(protocol);
                xEventGroupClearBits(events, response_bits | handoff);
                response = {};
                memset(answer, 0, received * 2);
                if (interrupted) {
                    memset(inputs[1-front], 0, input_limit * 2);
                } else {
                    memset(inputs[front], 0, stored_samples * 2);
                    captured = stored_samples = 0;
                    published = 0;
                    xEventGroupClearBits(events, wake | progress | recorded | discarding);
                }
                trace::finish(played, max_write_gap);
                if (interrupted) trace::follow_capture();
                received = played = max_write_gap = 0;
                available = 0;
                pending_output_id[0] = 0;
            }
            ok = false;
            if (interrupted) {
                conversation_ended = false;
                state = Reply::waiting;
            }
            if (!synced) {
                trace::fail(Fault::context);
                break;
            }
            if (interrupted) trace::mark("context_ready");
            else state = Reply::follow_up; // Release the clean slot to the microphone.
            next = xEventGroupWaitBits(events, progress | recorded | input_stopped, pdFALSE, pdFALSE, portMAX_DELAY);
            if (next & input_stopped) break;
        }
        close_session(ws);
        set_interactive_wifi(false);
        // Even after a send failure the microphone may still be writing.
        const auto final_bits = xEventGroupWaitBits(events, recorded | input_stopped, pdFALSE, pdFALSE, portMAX_DELAY);
        if (final_bits & recorded) {
            if (!ok && captured) trace::fail(online() ? Fault::transport : Fault::offline);
            trace::finish(played, max_write_gap);
        }
        memset(inputs[front], 0, stored_samples * 2);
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
    for (auto& input : inputs) input = static_cast<int16_t*>(heap_caps_malloc(input_limit*2, MALLOC_CAP_SPIRAM));
    answer = static_cast<int16_t*>(heap_caps_malloc(output_limit*2, MALLOC_CAP_SPIRAM));
    converted = static_cast<int16_t*>(heap_caps_malloc(scratch_samples*2, MALLOC_CAP_SPIRAM));
    message = static_cast<char*>(heap_caps_malloc(message_limit+1, MALLOC_CAP_SPIRAM));
    packet = static_cast<char*>(heap_caps_malloc(packet_size, MALLOC_CAP_SPIRAM));
    events = xEventGroupCreate();
    if (!inputs[0] || !inputs[1] || !answer || !converted || !message || !packet || !events) return ESP_ERR_NO_MEM;
    if (start_network(key) != ESP_OK) {
        ESP_LOGW(tag, "local mode; check provisioning");
        return ESP_OK;
    }
    const auto service = maintenance::start();
    if (service != ESP_OK) ESP_LOGW(tag, "maintenance unavailable: %s", esp_err_to_name(service));
    return xTaskCreate(run, "dialogue", 12288, nullptr, 3, &worker) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

std::span<int16_t> recording() { return {inputs[front], input_limit}; }
Reply reply_state() {
    const auto value = state.load();
    return value == Reply::interrupted ? Reply::waiting : value;
}

bool interrupt_reply() {
    auto expected = state.load();
    if (expected != Reply::playing && expected != Reply::searching) return false;
    if (!state.compare_exchange_strong(expected, Reply::interrupted)) return false;
    interrupt_time = esp_timer_get_time();
    output_safe = expected == Reply::searching || silence_playback() == ESP_OK;
    trace::interruption(output_safe, esp_timer_get_time() - interrupt_time);
    trace::fail(output_safe ? Fault::interrupted : Fault::playback);
    xEventGroupClearBits(events, wake | progress | recorded | discarding);
    front ^= 1;
    trace::next_slot();
    return true;
}
void stop_dialogue_input() { if (worker) xEventGroupSetBits(events, input_stopped | failure); }
bool session_failed() { return !online() || (xEventGroupGetBits(events) & failure); }
void connection_lost() { xEventGroupSetBits(events, failure); }
void prepare_turn() {
    if (!worker) return;
    published = 0;
    wake_at = esp_timer_get_time();
    if (state.load() == Reply::interrupted) {
        xEventGroupSetBits(events, wake | handoff);
    } else {
        state = Reply::waiting;
        xEventGroupSetBits(events, wake);
    }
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
        memset(inputs[front], 0, samples * 2);
        state = Reply::failed;
        return;
    }
    stored_samples = samples;
    captured = end == CaptureEnd::commit ? samples : 0;
    xEventGroupSetBits(events, recorded);
}
}
