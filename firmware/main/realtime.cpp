#include "realtime.hpp"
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
esp_err_t start_network(char (&key)[256]);

namespace {
constexpr char tag[] = "dialogue";
constexpr char update[] = R"({"type":"session.update","session":{"type":"realtime","instructions":"Ты домашняя колонка. Отвечай по-русски кратко, одним предложением. Не утверждай, что управляешь устройствами.","output_modalities":["audio"],"audio":{"input":{"format":{"type":"audio/pcm","rate":24000},"turn_detection":null},"output":{"format":{"type":"audio/pcm","rate":24000},"voice":"marin"}}}})";
constexpr size_t input_limit = 16 * 16000, output_limit = 24 * 24000;
constexpr size_t message_limit = 128 * 1024;
constexpr EventBits_t created = 1, updated = 2, complete = 4, failure = 8;
EventGroupHandle_t events;
TaskHandle_t worker;
std::atomic<Reply> state{Reply::finished};
char key[256];
int16_t *input, *answer, *converted;
char *message, *packet;
size_t captured, received, used;

const char* field(cJSON* obj, const char* name) {
    auto* value = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(obj, name));
    return value ? value : "";
}

EventBits_t handle(cJSON* obj) {
    if (!obj) {
        ESP_LOGW(tag, "invalid JSON");
        return failure;
    }
    auto* type = field(obj, "type");
    if (!strcmp(type, "session.created")) {
        std::string_view model = field(cJSON_GetObjectItemCaseSensitive(obj, "session"), "model");
        if (model != "gpt-realtime-2.1" && !model.starts_with("gpt-realtime-2.1-")) return failure;
        ESP_LOGI(tag, "model verified");
        return created;
    }
    if (!strcmp(type, "session.updated")) return updated;
    if (!strcmp(type, "error")) {
        ESP_LOGW(tag, "API error");
        return failure;
    }
    if (!strcmp(type, "response.output_audio.delta")) {
        const auto* data = reinterpret_cast<const unsigned char*>(field(obj, "delta"));
        auto* dest = reinterpret_cast<unsigned char*>(answer + received);
        size_t bytes{};
        if (!*data || mbedtls_base64_decode(dest, (output_limit - received)*2, &bytes, data,
                                  strlen(reinterpret_cast<const char*>(data))) || bytes % 2) {
            ESP_LOGW(tag, "invalid or oversized audio");
            return failure;
        }
        received += bytes / 2;
    }
    if (!strcmp(type, "response.done")) {
        auto* response = cJSON_GetObjectItemCaseSensitive(obj, "response");
        return received && !strcmp(field(response, "status"), "completed") ? complete : failure;
    }
    return 0;
}

void on_event(void*, esp_event_base_t, int32_t id, void* arg) {
    if (id == WEBSOCKET_EVENT_ERROR || id == WEBSOCKET_EVENT_DISCONNECTED || id == WEBSOCKET_EVENT_CLOSED) {
        xEventGroupSetBits(events, failure);
        return;
    }
    if (id != WEBSOCKET_EVENT_DATA || (xEventGroupGetBits(events) & (failure | complete))) return;
    auto& e = *static_cast<esp_websocket_event_data_t*>(arg);
    if ((e.op_code != 1 && e.op_code != 0) || e.data_len < 0) return;
    if (e.op_code == 1 && e.payload_offset == 0) used = 0;
    if (size_t(e.data_len) > message_limit - used) {
        xEventGroupSetBits(events, failure);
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
    if (!(bits & bit)) ESP_LOGW(tag, "session stage=%u flags=%u", unsigned(bit), unsigned(bits));
    return bits & bit;
}

bool send(esp_websocket_client_handle_t ws, const char* text) {
    const auto len = int(strlen(text));
    return online() && !(xEventGroupGetBits(events) & failure) &&
           esp_websocket_client_send_text(ws, text, len, pdMS_TO_TICKS(5000)) == len;
}

uint32_t convert(int16_t* src, uint32_t count, uint32_t from, uint32_t to) {
    esp_ae_rate_cvt_handle_t converter{};
    esp_ae_rate_cvt_cfg_t cfg{from, to, 1, 16, 2, ESP_AE_RATE_CVT_PERF_TYPE_SPEED};
    if (esp_ae_rate_cvt_open(&cfg, &converter)) return 0;
    uint32_t n{};
    if (esp_ae_rate_cvt_get_max_out_sample_num(converter, count, &n) || n > output_limit ||
        esp_ae_rate_cvt_process(converter, src, count, converted, &n)) n = 0;
    esp_ae_rate_cvt_close(converter);
    return n;
}

bool exchange_audio(esp_websocket_client_handle_t ws) {
    if (!wait_for(created, 14000) || !send(ws, update) || !wait_for(updated, 8000)) return false;
    const auto count = convert(input, captured, 16000, 24000);
    if (count < 2400) return false;
    constexpr char prefix[] = R"({"type":"input_audio_buffer.append","audio":")";
    memcpy(packet, prefix, sizeof(prefix)-1);
    auto* encoded = reinterpret_cast<unsigned char*>(packet + sizeof(prefix)-1);
    for (size_t i = 0; i < count; i += 2400) {
        size_t bytes{};
        if (mbedtls_base64_encode(encoded, 6401, &bytes, reinterpret_cast<unsigned char*>(converted+i),
                                  2 * std::min<size_t>(2400, count-i))) return false;
        memcpy(encoded + bytes, "\"}", 3);
        if (!send(ws, packet)) return false;
    }
    ESP_LOGI(tag, "sent samples=%u", unsigned(count));
    return send(ws, R"({"type":"input_audio_buffer.commit"})") &&
           send(ws, R"({"type":"response.create"})") && wait_for(complete, 30000);
}

bool request() {
    if (!online() || time(nullptr) < 1735689600) {
        ESP_LOGW(tag, "network or clock unavailable");
        return false;
    }
    char headers[300];
    snprintf(headers, sizeof(headers), "Authorization: Bearer %s\r\n", key);
    esp_websocket_client_config_t cfg{};
    cfg.uri = "wss://api.openai.com/v1/realtime?model=gpt-realtime-2.1";
    cfg.headers = headers;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.disable_auto_reconnect = true;
    cfg.network_timeout_ms = 10000;
    cfg.buffer_size = 8192;
    cfg.task_stack = 10240;
    cfg.task_prio = 4;
    used = received = 0;
    xEventGroupClearBits(events, created | updated | complete | failure);
    auto ws = esp_websocket_client_init(&cfg);
    if (!ws) return false;
    const bool started = esp_websocket_register_events(ws, WEBSOCKET_EVENT_ANY, on_event, nullptr) == ESP_OK &&
                         esp_websocket_client_start(ws) == ESP_OK;
    const bool success = started && exchange_audio(ws);
    if (started) esp_websocket_client_stop(ws);
    esp_websocket_client_destroy(ws);
    return success;
}

void run(void*) {
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        const auto n = request() ? convert(answer, received, 24000, 16000) : 0;
        if (n) state = Reply::playing;
        const bool ok = n && play({converted, n}) == ESP_OK;
        ESP_LOGI(tag, "playback=%d samples=%u min_internal=%zu", ok, unsigned(n),
                 heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        memset(input, 0, captured * 2);
        memset(answer, 0, received * 2);
        memset(converted, 0, output_limit * 2);
        memset(packet, 0, 6600);
        memset(message, 0, message_limit + 1);
        state = ok ? Reply::finished : Reply::failed;
    }
}
} // namespace

esp_err_t start_dialogue() {
    // IDF 5.5 logs the full Upgrade request on a failed write.
    esp_log_level_set("transport_ws", ESP_LOG_NONE);
    input = static_cast<int16_t*>(heap_caps_malloc(input_limit*2, MALLOC_CAP_SPIRAM));
    answer = static_cast<int16_t*>(heap_caps_malloc(output_limit*2, MALLOC_CAP_SPIRAM));
    converted = static_cast<int16_t*>(heap_caps_malloc(output_limit*2, MALLOC_CAP_SPIRAM));
    message = static_cast<char*>(heap_caps_malloc(message_limit+1, MALLOC_CAP_SPIRAM));
    packet = static_cast<char*>(heap_caps_malloc(6600, MALLOC_CAP_SPIRAM));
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
void submit(size_t samples) {
    if (!worker) {
        memset(input, 0, samples * 2);
        state = Reply::failed;
        return;
    }
    captured = samples;
    state = Reply::waiting;
    xTaskNotifyGive(worker);
}
}
