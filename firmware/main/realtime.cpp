#include "maintenance.hpp"
#include "realtime.hpp"
#include "board.hpp"
#include "network.hpp"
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
#include <string_view>
#include <mutex>

namespace diag {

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
    }
  }
})";
constexpr size_t input_limit = 16 * 16000, output_limit = 60 * 24000;
constexpr size_t chunk_samples = 512; // 32 ms of 16 kHz PCM
constexpr size_t scratch_samples = 1024;
constexpr size_t packet_size = 3000; // 1024 PCM16 samples in Base64 plus JSON
constexpr size_t message_limit = 128 * 1024;
constexpr unsigned upload_budget_ms = 30000;
constexpr int64_t readiness_budget_us = 10000000;
constexpr EventBits_t created = 1, updated = 2, complete = 4, failure = 8, recorded = 16, tool = 32;
// Capture owns wake/recorded. Replacing a failed socket must never clear them.
constexpr EventBits_t wake = 64, responding = 128;
constexpr EventBits_t progress = 256, discarding = 512;
constexpr EventBits_t handoff = 1024, trimmed = 2048, result_received = 4096, terminal = 8192;
constexpr EventBits_t response_started = 32768, item_deleted = 131072;
constexpr EventBits_t response_bits = response_started | complete | tool | responding | trimmed | result_received | terminal | item_deleted;
constexpr EventBits_t socket_bits = created | updated | failure | response_bits;
constexpr EventBits_t input_stopped = 16384, worker_exited = 65536;
constexpr unsigned renew_seconds = 50 * 60;
// The static event group is published once. Stop may arrive before publication
// or after the worker exits. The latch also closes admission before the bits
// are set; the bits wake any wait in the worker.
std::atomic<EventGroupHandle_t> events{};
std::atomic_bool input_stop_requested{};
TaskHandle_t worker;
enum class Reply { waiting, interruptible_wait, follow_up, playing, interrupted, failed, finished };
std::atomic<Reply> state{Reply::finished};
char key[256];
int16_t *inputs[2], *answer, *converted;
unsigned front{};
char *message, *packet;
size_t captured, stored_samples, received, used;
std::atomic_size_t published{};
int64_t wake_at;
std::atomic_size_t available{};
tools::Batch batch;
size_t played;
unsigned max_write_gap;
std::mutex protocol;
// Admission serializes wake, tool admission, response reservation and PA start.
// The PA lock may enter this gate, never the reverse. No network, protocol
// callback or buffer copies under this lock.
std::mutex admission;
// Protected by admission. Only a new turn resets this decision.
enum class InitialLink { inactive, pending, admitted, expired };
InitialLink initial_link{InitialLink::inactive};
struct AudioItem {
    char id[128]{};
    size_t start{};
};
struct Response {
    AudioItem audio[12]{};
    size_t count{}, acknowledged_outputs{};
    char id[128]{}, item[128]{}, pending_output_id[128]{};
    char incomplete_items[std::size(batch.items)][128]{}, pending_delete_id[128]{};
    size_t incomplete_count{};
    bool expected{}, done{}, cancelling{}, trimming{};
    unsigned cut_ms{};
};
Response response;
#ifdef SPEAKER_TRACE_ASR
// A single committed input can have several successive responses.
// This correlation belongs to the turn, not the current response.
char committed_input_id[128]{};
bool expecting_input_id{};
#endif
char calls[12][128]{};
size_t call_count{};
int64_t interrupt_time{};
bool output_safe{}, playback_started{};

bool valid_id(const char* value) {
    return *value && strlen(value) < 128 &&
           strspn(value, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") == strlen(value);
}

void reset_input_correlation() {
#ifdef SPEAKER_TRACE_ASR
    committed_input_id[0] = 0;
    expecting_input_id = false;
#endif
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
        if (*response.pending_output_id && !strcmp(field(item, "type"), "function_call_output") &&
            !strcmp(field(item, "call_id"), response.pending_output_id)) return result_received;
    }
    if (!strcmp(type, "conversation.item.deleted")) {
        return *response.pending_delete_id && !strcmp(field(obj, "item_id"), response.pending_delete_id)
               ? item_deleted : 0;
    }
#ifdef SPEAKER_TRACE_ASR
    if (!strcmp(type, "input_audio_buffer.committed")) {
        const auto* id = field(obj, "item_id");
        if (expecting_input_id && valid_id(id)) {
            strcpy(committed_input_id, id);
            expecting_input_id = false;
        }
        return 0;
    }
    if (!strcmp(type, "conversation.item.input_audio_transcription.completed")) {
        if (*committed_input_id && !strcmp(field(obj, "item_id"), committed_input_id))
            trace::transcript(field(obj, "transcript"));
        return 0;
    }
    if (!strcmp(type, "conversation.item.input_audio_transcription.failed")) {
        if (*committed_input_id && !strcmp(field(obj, "item_id"), committed_input_id)) trace::mark("asr_failed");
        return 0;
    }
#endif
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
        if (!cJSON_IsArray(output)) return reject(Fault::protocol);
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
            if (strcmp(field(item, "type"), "function_call")) {
                if (cancelled) return reject(Fault::context);
                continue;
            }
            if (batch.count + response.incomplete_count == std::size(batch.items)) return reject(Fault::tool);
            const auto* status = field(item, "status");
            if (cancelled && response.cancelling && !strcmp(status, "incomplete")) {
                // Incomplete arguments cannot be parsed or executed. Only the
                // conversation item identity is needed to remove it from history.
                const auto* id = field(item, "id");
                if (!valid_id(id)) return reject(Fault::context);
                const auto* reason = field(cJSON_GetObjectItemCaseSensitive(finished, "status_details"), "reason");
                if (*reason && strcmp(reason, "client_cancelled")) return reject(Fault::context);
                for (size_t i = 0; i < response.count; ++i)
                    if (!strcmp(response.audio[i].id, id)) return reject(Fault::context);
                cJSON* other{};
                cJSON_ArrayForEach(other, output) {
                    if (other != item && !strcmp(id, field(other, "id"))) return reject(Fault::context);
                }
                strcpy(response.incomplete_items[response.incomplete_count++], id);
                continue;
            }
            if (strcmp(status, "completed")) return reject(Fault::tool);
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
    if (id != WEBSOCKET_EVENT_DATA || input_stop_requested || (xEventGroupGetBits(events) & failure)) return;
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
    if (input_stop_requested) return false;
    const auto bits = xEventGroupWaitBits(events, bit | failure | input_stopped, pdFALSE, pdFALSE, pdMS_TO_TICKS(timeout));
    if (!(bits & (bit | failure | input_stopped))) {
        if (bit == result_received) {
            trace::mark("output_ack_timeout");
            reject(Fault::context);
        } else {
            ESP_LOGW(tag, "event timeout stage=%u", unsigned(bit));
        }
    }
    return !input_stop_requested && (bits & bit) && !(bits & (failure | input_stopped));
}

unsigned remaining_ms(int64_t deadline, unsigned limit) {
    if (!deadline) return limit;
    const auto left = (deadline - esp_timer_get_time()) / 1000;
    return left > 0 ? std::min<unsigned>(left, limit) : 0;
}

// Called with admission held. An expired turn keeps discarding set across
// socket replacement. When no wake is pending, standby setup has no turn limit.
int64_t initial_link_deadline_locked() {
    if ((initial_link != InitialLink::pending && initial_link != InitialLink::expired) ||
        !(xEventGroupGetBits(events) & wake)) return 0;
    const auto deadline = wake_at + readiness_budget_us;
    if (initial_link == InitialLink::pending && esp_timer_get_time() >= deadline) {
        initial_link = InitialLink::expired;
        xEventGroupSetBits(events, discarding);
    }
    return deadline;
}

int64_t initial_link_deadline() {
    std::lock_guard lock(admission);
    return initial_link_deadline_locked();
}

bool setup_time_left() {
    const auto deadline = initial_link_deadline();
    return !(xEventGroupGetBits(events) & discarding) &&
           (!deadline || esp_timer_get_time() < deadline);
}

bool admit_initial_link() {
    std::lock_guard lock(admission);
    initial_link_deadline_locked();
    if (initial_link == InitialLink::expired) return false;
    if (initial_link == InitialLink::pending) initial_link = InitialLink::admitted;
    return true;
}

bool wait_for_setup(EventBits_t bit, unsigned timeout) {
    const auto stage_deadline = esp_timer_get_time() + 1000LL * timeout;
    for (;;) {
        const auto bits = xEventGroupGetBits(events);
        const auto turn_deadline = initial_link_deadline();
        const auto deadline = turn_deadline ? std::min<int64_t>(stage_deadline, turn_deadline) : stage_deadline;
        const auto left = deadline - esp_timer_get_time();
        if (input_stop_requested || (bits & (failure | discarding))) return false;
        if (left <= 0) break;
        if (bits & bit) return true;
        // A wake can arrive during an idle handshake. Recalculate once it
        // arrives, then stop waiting on that sticky event.
        const auto mask = bit | failure | discarding | input_stopped | ((bits & wake) ? 0 : wake);
        const auto ticks = std::max<TickType_t>(1, pdMS_TO_TICKS((left + 999) / 1000));
        xEventGroupWaitBits(events, mask, pdFALSE, pdFALSE, ticks);
    }
    ESP_LOGW(tag, "setup event timeout stage=%u", unsigned(bit));
    return false;
}

bool send(esp_websocket_client_handle_t ws, const char* text, int64_t deadline = 0) {
    const auto timeout = remaining_ms(deadline, 5000);
    if (!timeout) {
        reject(Fault::timeout);
        return false;
    }
    const auto len = int(strlen(text));
    const bool ok = !input_stop_requested && online() && !(xEventGroupGetBits(events) & (failure | discarding | input_stopped)) &&
                    esp_websocket_client_send_text(ws, text, len, pdMS_TO_TICKS(timeout)) == len;
    if (!ok) reject(online() ? Fault::send : Fault::offline);
    return ok;
}

bool configure_session(esp_websocket_client_handle_t ws) {
    auto* config = cJSON_Parse(update);
    auto* session = cJSON_GetObjectItemCaseSensitive(config, "session");
    auto* declared = tools::declarations();
    const bool added = declared && cJSON_AddItemToObject(session, "tools", declared);
    if (!added) cJSON_Delete(declared);
    auto* json = added && cJSON_AddStringToObject(session, "instructions", instructions)
                     ? cJSON_PrintUnformatted(config) : nullptr;
    cJSON_Delete(config);
    const bool ok = json && send(ws, json, initial_link_deadline());
    cJSON_free(json);
    return ok;
}

bool stop_tool() { return state.load() == Reply::interrupted || session_failed(); }

int64_t delivery_deadline(int64_t deadline) {
    // interrupt_time is installed before publishing Reply::interrupted.
    return state.load() == Reply::interrupted ? std::min(deadline, interrupt_time + 5000000) : deadline;
}

bool request_response(esp_websocket_client_handle_t ws, bool confirmation, int64_t deadline) {
    {
        std::lock_guard lock(admission);
        // A wake before this reservation leaves the old response intact. If
        // reservation wins, reconcile this new response even if wake follows.
        if (stop_tool() || !remaining_ms(deadline, 1)) return false;
    }
    {
        std::lock_guard lock(protocol);
        response = {};
        batch = {};
        response.expected = true;
        playback_started = false;
        if (received) memset(answer, 0, received * 2);
        received = 0;
        available = 0;
        xEventGroupClearBits(events, response_bits);
        xEventGroupSetBits(events, responding);
    }
    const bool sent = send(ws, confirmation ? R"({"type":"response.create","response":{"tool_choice":"none"}})"
                                            : R"({"type":"response.create"})", delivery_deadline(deadline));
    if (!sent) xEventGroupSetBits(events, failure);
    return sent;
}

bool playback_cancelled() {
    return input_stop_requested || state.load() == Reply::interrupted;
}

bool permit_playback() {
    std::lock_guard lock(admission);
    if (playback_cancelled()) return false;
    const auto phase = state.load();
    if (phase != Reply::waiting && phase != Reply::interruptible_wait) return false;
    state = Reply::playing;
    return true;
}

void open_interruptible_wait() {
    std::lock_guard lock(admission);
    if (state.load() != Reply::interrupted)
        state = session_failed() ? Reply::waiting : Reply::interruptible_wait;
}

void mute_stopped_output() {
    if (silence_playback([] { return true; }) == PlaybackMute::failed) ESP_LOGW(tag, "playback stop failed");
}

esp_err_t finish_playback() {
    // On terminal input failure do not wait for DMA to drain audibly.
    if (input_stop_requested) mute_stopped_output();
    return end_playback();
}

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
        strcpy(response.pending_output_id, call.id);
    }
    const bool acknowledged = send(ws, json, delivery_deadline(deadline)) &&
                              wait_for(result_received, remaining_ms(delivery_deadline(deadline), 1800));
    cJSON_free(json);
    if (!acknowledged) {
        // A short write or missing ACK leaves server history ambiguous. Retire
        // this socket instead of letting reconcile send a second output for it.
        xEventGroupSetBits(events, failure);
        return false;
    }
    {
        std::lock_guard lock(protocol);
        response.pending_output_id[0] = 0;
        ++response.acknowledged_outputs;
    }
    return true;
}

bool dispatch(esp_websocket_client_handle_t ws, tools::TurnToolPolicy& turn, const tools::ExecutionContext& context) {
    while (response.acknowledged_outputs < batch.count) {
        const auto& call = batch.items[response.acknowledged_outputs];
        const auto decision = turn.admit(call);
        {
            std::lock_guard lock(admission);
            if (context.stopped() || !remaining_ms(context.deadline_us, 1)) return false;
            // Only a short local action needs to exclude wake between its
            // admission and its known outcome. Search and duplicates do not.
            state = decision == tools::Admission::run ? Reply::waiting : Reply::interruptible_wait;
        }
        if (turn.continuation == tools::Continuation::finish_now) return true;
        auto outcome = tools::execute(call, decision, context, key);
        open_interruptible_wait();
        // An interrupt after execution cannot turn a confirmed effect into "cancelled".
        if (!deliver(ws, call, std::move(outcome).take_output(), context.deadline_us) || context.stopped()) return false;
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
    for (size_t i = 0; i < response.incomplete_count; ++i) {
        char remove[256];
        {
            std::lock_guard lock(protocol);
            strcpy(response.pending_delete_id, response.incomplete_items[i]);
            xEventGroupClearBits(events, item_deleted);
            snprintf(remove, sizeof(remove), R"({"type":"conversation.item.delete","item_id":"%s"})",
                     response.pending_delete_id);
        }
        if (!send(ws, remove, deadline) || !wait_for(item_deleted, remaining_ms(deadline, 2800))) return false;
        std::lock_guard lock(protocol);
        response.pending_delete_id[0] = 0;
    }
    while (response.acknowledged_outputs < batch.count) {
        if (!deliver(ws, batch.items[response.acknowledged_outputs],
                     tools::Outcome{tools::Result::cancelled_before_start}.take_output(), deadline))
            return false;
    }
    return esp_timer_get_time() < deadline;
}

bool stream_reply(esp_websocket_client_handle_t ws, bool& conversation_ended, int64_t deadline) {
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
    bool started = false, ok = false;
    tools::TurnToolPolicy turn;
    int64_t last_write = 0;
    const tools::ExecutionContext context{deadline, stop_tool};
    while (esp_timer_get_time() < deadline) {
        const auto bits = xEventGroupGetBits(events);
        if (input_stop_requested || ((bits & failure) && !(bits & complete))) break;
        if (state.load() == Reply::interrupted) break;
        if ((bits & tool) && cursor == available.load()) {
            if (!turn.begin_round()) {
                trace::fail(Fault::tool);
                break;
            }
            // Finish any spoken preamble before changing the DAC gain.
            if (started) {
                started = false;
                if (finish_playback() != ESP_OK) {
                    trace::fail(Fault::playback);
                    xEventGroupSetBits(events, failure);
                    break;
                }
                open_interruptible_wait();
            }
            if (!dispatch(ws, turn, context)) break;
            if (turn.continuation == tools::Continuation::finish_now) {
                ok = true;
                break;
            }
            if (stop_tool()) break;
            if (esp_ae_rate_cvt_reset(converter)) {
                trace::fail(Fault::resample);
                break;
            }
            if (!request_response(ws, !turn.allows_another_round() || call_count == std::size(calls), deadline)) break;
            cursor = 0;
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
            if (begin_playback(gain_db(), permit_playback) != ESP_OK) {
                if (!playback_cancelled()) trace::fail(Fault::playback);
                break;
            }
            playback_started = true;
            if (playback_cancelled()) break;
            trace::playback(left, bool(xEventGroupGetBits(events) & (complete | tool)), gain_db());
            last_write = 0;
        }
        if (playback_cancelled()) break;
        size_t accepted;
        const auto written = write_playback({converted, samples}, accepted);
        played += accepted;
        if (written != ESP_OK) {
            trace::fail(Fault::playback);
            break;
        }
        const auto now = esp_timer_get_time();
        if (last_write) max_write_gap = std::max(max_write_gap, unsigned((now-last_write)/1000));
        last_write = now;
    }
    if (started && finish_playback() != ESP_OK) {
        trace::fail(Fault::playback);
        ok = false;
        xEventGroupSetBits(events, failure);
    }
    {
        std::lock_guard lock(admission);
        if (playback_cancelled()) ok = false;
        if (state.load() != Reply::interrupted) state = Reply::waiting;
    }
    if (playback_cancelled()) {
        esp_ae_rate_cvt_close(converter);
        return false;
    }
    if (ok && (turn.continuation == tools::Continuation::finish_now ||
               turn.continuation == tools::Continuation::finish_after_answer)) {
        conversation_ended = true;
        trace::mark("conversation_end");
    }
    if (!ok && esp_timer_get_time() >= deadline) trace::fail(Fault::timeout);
    esp_ae_rate_cvt_close(converter);
    return ok;
}

bool upload_audio(esp_websocket_client_handle_t ws, int64_t deadline) {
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
        if (input_stop_requested || (bits & (failure | discarding)) || (done && !captured)) break;
        const auto remaining = remaining_ms(deadline, upload_budget_ms);
        if (!remaining) {
            trace::fail(Fault::timeout);
            break;
        }
        const auto limit = done ? captured : published.load();
        const auto count = std::min(chunk_samples, limit - cursor);
        if (done && !count) {
            ok = sent >= 2400 && cursor == captured;
            if (!ok) trace::fail(Fault::resample);
            break;
        }
        if (!done && count < chunk_samples) {
            xEventGroupWaitBits(events, progress | recorded | failure | discarding | input_stopped,
                                pdFALSE, pdFALSE, pdMS_TO_TICKS(remaining));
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
        if (!send(ws, packet, deadline)) {
            if (!(xEventGroupGetBits(events) & discarding))
                trace::fail(!remaining_ms(deadline, 1) ? Fault::timeout : online() ? Fault::send : Fault::offline);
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

bool exchange_audio(esp_websocket_client_handle_t ws, bool& conversation_ended) {
    const auto upload_deadline = esp_timer_get_time() + 1000LL * upload_budget_ms;
    if (!upload_audio(ws, upload_deadline)) return false;
    {
        std::lock_guard lock(protocol);
        reset_input_correlation();
#ifdef SPEAKER_TRACE_ASR
        expecting_input_id = true;
#endif
        xEventGroupSetBits(events, responding);
    }
    if (!send(ws, R"({"type":"input_audio_buffer.commit"})", upload_deadline)) return false;
    trace::mark("commit");
    if (!remaining_ms(upload_deadline, 1)) {
        trace::fail(Fault::timeout);
        return false;
    }
    const auto deadline = esp_timer_get_time() + 80000000;
    return request_response(ws, false, deadline) && stream_reply(ws, conversation_ended, deadline);
}

void close_session(esp_websocket_client_handle_t& ws) {
    if (!ws) return;
    esp_websocket_client_stop(ws);
    esp_websocket_client_destroy(ws);
    ws = nullptr;
}

esp_websocket_client_handle_t connect_session() {
    call_count = 0;
    if (!online() || !clock_ready() || input_stop_requested || !setup_time_left()) return nullptr;
    xEventGroupClearBits(events, socket_bits);
    if (input_stop_requested) return nullptr;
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
    const bool started = !input_stop_requested && setup_time_left() &&
                         esp_websocket_register_events(ws, WEBSOCKET_EVENT_ANY, on_event, nullptr) == ESP_OK &&
                         !input_stop_requested && setup_time_left() &&
                         esp_websocket_client_start(ws) == ESP_OK;
    if (!started) {
        esp_websocket_client_destroy(ws);
        return nullptr;
    }
    if (!wait_for_setup(created, 14000) || !configure_session(ws) || !wait_for_setup(updated, 8000)) {
        close_session(ws);
        return nullptr;
    }
    maintenance::event(tag, "session ready setup_ms=%u", unsigned((esp_timer_get_time() - start) / 1000));
    ESP_LOGI(tag, "session ready setup_ms=%u", unsigned((esp_timer_get_time() - start) / 1000));
    return ws;
}

bool healthy(esp_websocket_client_handle_t ws) {
    return ws && !input_stop_requested && online() && !(xEventGroupGetBits(events) & failure) &&
           esp_websocket_client_is_connected(ws);
}

void run(void*) {
    unsigned backoff = 2;
    esp_websocket_client_handle_t ws{};
    int64_t ready_at{};
    for (;;) {
        if (input_stop_requested) {
            mute_stopped_output();
            close_session(ws);
            xEventGroupSetBits(events, worker_exited);
            vTaskDelete(nullptr);
            return;
        }
        if (!ws) {
            response = {};
            reset_input_correlation();
            used = received = played = max_write_gap = 0;
            available = 0;
            if (!online() || !clock_ready()) {
                if (!(xEventGroupWaitBits(events, wake | input_stopped, pdFALSE, pdFALSE, pdMS_TO_TICKS(500)) & wake))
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
            const auto bits = xEventGroupWaitBits(events, wake | failure | input_stopped, pdFALSE, pdFALSE,
                                                  pdMS_TO_TICKS(remaining));
            if (input_stop_requested) continue;
            if (!(bits & wake)) {
                close_session(ws);
                if (!(bits & failure)) continue;
            }
        }
        if (!ws && !(xEventGroupGetBits(events) & wake)) {
            ESP_LOGW(tag, "session retry_s=%u", backoff);
            xEventGroupWaitBits(events, wake | input_stopped, pdFALSE, pdFALSE, pdMS_TO_TICKS(backoff * 1000));
            backoff = std::min(backoff * 2, 60u);
            if (!(xEventGroupGetBits(events) & wake)) continue;
        }

        // A ready connection serves one conversation, including interruptions.
        set_wifi_power_save(false);
        trace::mark(ws && ready_at <= wake_at ? "warm" : "cold");
        if (healthy(ws)) trace::mark("configured");
        xEventGroupWaitBits(events, progress | recorded | failure | input_stopped, pdFALSE, pdFALSE, portMAX_DELAY);
        if (!input_stop_requested && !healthy(ws)) {
            close_session(ws);
            const auto bits = xEventGroupGetBits(events);
            if (setup_time_left() && !(bits & discarding) && (!(bits & recorded) || captured)) {
                trace::mark("reconnect");
                ws = connect_session();
                ready_at = esp_timer_get_time();
                if (healthy(ws)) trace::mark("configured");
            }
        }
        // Reconnect only before upload. A partially sent turn is never replayed.
        const auto pending = xEventGroupWaitBits(events, progress | recorded | input_stopped, pdFALSE, pdFALSE, portMAX_DELAY);
        if (input_stop_requested) {
            set_wifi_power_save(true);
            continue;
        }
        // Wake alone did not publish PCM. Keep socket state (including any
        // concurrent failure) and the original deadline, never a used session.
        if ((pending & recorded) && !(pending & (progress | discarding)) &&
            !stored_samples && healthy(ws)) {
            set_wifi_power_save(true);
            trace::mark("kept_empty_session");
            trace::finish(0, 0);
            {
                std::lock_guard lock(admission);
                xEventGroupClearBits(events, recorded | wake);
                state = Reply::finished;
            }
            continue;
        }
        bool ok = false;
        auto next = pending;
        for (;;) {
            bool conversation_ended = false;
            if (!initial_link_expired() && !(next & discarding) && (!(next & recorded) || captured)) {
                if (!online()) trace::fail(Fault::offline);
                else if (!clock_ready()) trace::fail(Fault::clock);
                else if (!healthy(ws)) trace::fail(Fault::websocket);
                else if (admit_initial_link()) ok = exchange_audio(ws, conversation_ended);
            }
            const bool interrupted = state.load() == Reply::interrupted;
            if (interrupted) {
                // Capture owns the new slot. Its flags survive retirement of A.
                if (xEventGroupWaitBits(events, handoff | input_stopped, pdFALSE, pdFALSE, portMAX_DELAY) & input_stopped) break;
            } else {
                if (!ok || conversation_ended || input_stop_requested) break;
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
            if (input_stop_requested) break;
            const bool synced = !interrupted || (healthy(ws) && reconcile(ws));
            {
                std::lock_guard lock(protocol);
                if (input_stop_requested) break;
                xEventGroupClearBits(events, response_bits | handoff);
                response = {};
                reset_input_correlation();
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
            }
            ok = false;
            if (interrupted) {
                state = Reply::waiting;
            }
            if (!synced) {
                trace::fail(Fault::context);
                break;
            }
            if (interrupted) trace::mark("context_ready");
            else state = Reply::follow_up; // Release the clean slot to the microphone.
            next = xEventGroupWaitBits(events, progress | recorded | input_stopped, pdFALSE, pdFALSE, portMAX_DELAY);
            if (input_stop_requested) break;
        }
        // The producer has stopped, but capture's owner may still hold its
        // current slot. Only it can join and free buffers after returning.
        if (input_stop_requested) {
            set_wifi_power_save(true);
            continue;
        }
        close_session(ws);
        set_wifi_power_save(true);
        // Even after a send failure the microphone may still be writing.
        const auto final_bits = xEventGroupWaitBits(events, recorded | input_stopped, pdFALSE, pdFALSE, portMAX_DELAY);
        if (input_stop_requested) continue;
        if (final_bits & recorded) {
            initial_link_expired();
            if (!ok && captured) trace::fail(online() ? Fault::transport : Fault::offline);
            trace::finish(played, max_write_gap);
        }
        memset(inputs[front], 0, stored_samples * 2);
        memset(answer, 0, received * 2);
        memset(converted, 0, scratch_samples * 2);
        memset(packet, 0, packet_size);
        memset(message, 0, message_limit + 1);
        {
            std::lock_guard lock(admission);
            xEventGroupClearBits(events, discarding | progress | recorded | wake | socket_bits);
            state = ok || !captured ? Reply::finished : Reply::failed;
        }
    }
}

void release_dialogue_buffers() {
    for (auto& input : inputs) { heap_caps_free(input); input = nullptr; }
    heap_caps_free(answer);
    heap_caps_free(converted);
    heap_caps_free(message);
    heap_caps_free(packet);
}
} // namespace

esp_err_t start_dialogue(const char* realtime_key) {
    if (input_stop_requested) return ESP_ERR_INVALID_STATE;
    // IDF 5.5 logs the full Upgrade request on a failed write.
    esp_log_level_set("transport_ws", ESP_LOG_NONE);
    snprintf(key, sizeof(key), "%s", realtime_key);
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
    static StaticEventGroup_t signal_storage;
    events = xEventGroupCreateStatic(&signal_storage);
    // Paired with request_dialogue_stop(): either the producer sees the
    // published group or this side sees the sticky stop (or both).
    if (input_stop_requested) {
        release_dialogue_buffers();
        return ESP_ERR_INVALID_STATE;
    }
    if (inputs[0] && inputs[1] && answer && converted && message && packet && events) {
        on_network_loss([] { xEventGroupSetBits(events, failure); });
        if (xTaskCreate(run, "dialogue", 12288, nullptr, 3, &worker) == pdPASS) return ESP_OK;
        on_network_loss(nullptr);
    }
    release_dialogue_buffers();
    return ESP_ERR_NO_MEM;
}

std::span<int16_t> recording() {
    return worker ? std::span<int16_t>(inputs[front], input_limit) : std::span<int16_t>{};
}

DialogueStatus dialogue_status() {
    switch (state.load()) {
    case Reply::follow_up: return DialogueStatus::follow_up;
    case Reply::playing: return DialogueStatus::playing;
    case Reply::finished: return DialogueStatus::finished;
    case Reply::failed: return DialogueStatus::failed;
    // Transport reconciliation and interruptible work have no separate LED state.
    default: return DialogueStatus::waiting;
    }
}

bool interrupt_reply() {
    if (!worker || input_stop_requested) return false;
    const auto phase = state.load();
    if (phase != Reply::playing && phase != Reply::interruptible_wait) return false;
    const auto started = esp_timer_get_time();
    const auto mute = silence_playback([] {
        std::lock_guard lock(admission);
        const auto phase = state.load();
        if (phase != Reply::playing && phase != Reply::interruptible_wait) return false;
        if (input_stop_requested) return false;
        interrupt_time = esp_timer_get_time();
        state = Reply::interrupted;
        return true;
    });
    if (mute == PlaybackMute::rejected) return false;
    output_safe = mute != PlaybackMute::failed;
    const auto outcome = mute == PlaybackMute::already_silent ? trace::Mute::already_silent :
                         mute == PlaybackMute::amplifier_off ? trace::Mute::amplifier_off : trace::Mute::failed;
    trace::interruption(outcome, esp_timer_get_time() - started);
    trace::fail(output_safe ? Fault::interrupted : Fault::playback);
    xEventGroupClearBits(events, wake | progress | recorded | discarding);
    front ^= 1;
    trace::next_slot();
    return true;
}
void request_dialogue_stop() {
    input_stop_requested = true;
    if (const auto signals = events.load()) xEventGroupSetBits(signals, input_stopped | failure);
}

void stop_dialogue() {
    request_dialogue_stop();
    if (!worker) return;
    on_network_loss(nullptr);
    // Even a completely received reply must stop when the local audio dies.
    // PA start and this stop share a lock so setup cannot re-enable it later.
    mute_stopped_output();
    xEventGroupWaitBits(events, worker_exited, pdFALSE, pdFALSE, portMAX_DELAY);
    worker = nullptr;
    release_dialogue_buffers();
}
bool session_failed() { return !worker || input_stop_requested || !online() || (xEventGroupGetBits(events) & failure); }
void prepare_turn(TurnOrigin origin) {
    if (!worker || input_stop_requested) return;
    std::lock_guard lock(admission);
    published = 0;
    wake_at = esp_timer_get_time();
    initial_link = origin == TurnOrigin::initial_wake ? InitialLink::pending : InitialLink::inactive;
    if (state.load() == Reply::interrupted) {
        xEventGroupSetBits(events, wake | handoff);
    } else {
        state = Reply::waiting;
        xEventGroupSetBits(events, wake);
    }
}
bool initial_link_expired() {
    if (!worker) return false;
    bool expired;
    {
        std::lock_guard lock(admission);
        initial_link_deadline_locked();
        expired = initial_link == InitialLink::expired;
    }
    if (expired) trace::fail(!online() ? Fault::offline : !clock_ready() ? Fault::clock : Fault::timeout);
    return expired;
}
void publish_audio(size_t samples) {
    if (!worker || input_stop_requested) return;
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
        state = Reply::failed;
        return;
    }
    stored_samples = samples;
    captured = end == CaptureEnd::commit ? samples : 0;
    xEventGroupSetBits(events, recorded);
}
}
