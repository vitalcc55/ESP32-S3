#include "maintenance.hpp"
#include "network.hpp"
#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_tls.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace diag::maintenance {
namespace {
constexpr char tag[] = "maintenance";
constexpr unsigned port = 3232;
constexpr char discovery[] = "speaker-ota-v1";
constexpr size_t capacity = 128;
using Line = std::array<char, 256>;
using Digest = std::array<uint8_t, 32>;
std::atomic<Line*> journal{};
std::mutex journal_lock;
uint32_t sequence{};
uint32_t boot_id{};
Digest image{};
struct Identity { char magic[8]; Digest key; } identity{};
enum class Mode { idle, dialogue, updating };
std::atomic<Mode> mode{Mode::idle};
std::atomic_uint ready_audio_ms{}, losses{};
std::atomic_bool capture_terminated{};
constexpr unsigned max_audio_gap_ms = 500;
std::atomic_bool pending{};
const esp_partition_t* running{};
esp_timer_handle_t deadline{};

unsigned millis() { return unsigned(esp_timer_get_time() / 1000); }
bool healthy() {
    const unsigned ready = ready_audio_ms.load();
    return ready && millis() - ready <= max_audio_gap_ms && !capture_terminated.load();
}

bool retry_tls(ssize_t result) {
    if (result != ESP_TLS_ERR_SSL_WANT_READ && result != ESP_TLS_ERR_SSL_WANT_WRITE) return false;
    vTaskDelay(1);
    return true;
}

esp_ota_img_states_t state(const esp_partition_t* app) {
    esp_ota_img_states_t value{};
    return app && esp_ota_get_state_partition(app, &value) == ESP_OK ? value : ESP_OTA_IMG_UNDEFINED;
}

bool receive(esp_tls_t* tls, void* dest, size_t remaining, int64_t until) {
    auto* out = static_cast<uint8_t*>(dest);
    auto idle_deadline = esp_timer_get_time() + 5000000;
    while (remaining && esp_timer_get_time() < std::min(until, idle_deadline)) {
        const auto n = esp_tls_conn_read(tls, out, remaining);
        if (retry_tls(n)) continue;
        if (n <= 0) return false;
        idle_deadline = esp_timer_get_time() + 5000000;
        remaining -= n;
        out += n;
    }
    return !remaining;
}

bool reply(esp_tls_t* tls, const char* text) {
    size_t left = strlen(text);
    const auto until = esp_timer_get_time() + 5000000;
    while (left && esp_timer_get_time() < until) {
        const auto n = esp_tls_conn_write(tls, text, left);
        if (retry_tls(n)) continue;
        if (n <= 0) return false;
        text += n;
        left -= n;
    }
    return !left;
}

void status(esp_tls_t* tls) {
    char hex[65]{};
    for (size_t i = 0; i < image.size(); ++i) snprintf(hex + i*2, 3, "%02x", image[i]);
    wifi_ap_record_t ap{};
    esp_wifi_sta_get_ap_info(&ap);
    const auto current = mode.load();
    char info[640];
    snprintf(info, sizeof(info),
             "{\"version\":\"%.31s\",\"slot\":\"%s\",\"state\":%d,\"other_state\":%d,"
             "\"image\":\"%s\",\"boot\":%lu,\"uptime_ms\":%u,\"reset\":%d,"
             "\"audio_ready\":%s,\"mode\":\"%s\",\"drops\":%u,\"rssi\":%d,"
             "\"internal\":%u,\"min_internal\":%u,\"largest\":%u,\"psram\":%u,\"stack\":%u}\n",
             esp_app_get_description()->version, running->label, int(state(running)),
             int(state(esp_ota_get_next_update_partition(nullptr))), hex,
             (unsigned long)boot_id, millis(), int(esp_reset_reason()), healthy() ? "true" : "false",
             current == Mode::idle ? "idle" : current == Mode::dialogue ? "dialogue" : "updating",
             losses.load(), int(ap.rssi), unsigned(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
             unsigned(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
             unsigned(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
             unsigned(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)), unsigned(uxTaskGetStackHighWaterMark(nullptr)));
    reply(tls, info);
}

void logs(esp_tls_t* tls, uint32_t cursor) {
    uint32_t end;
    {
        std::lock_guard lock(journal_lock);
        end = sequence;
    }
    if (cursor > end) cursor = 0;
    Line line;
    while (cursor < end) {
        {
            std::lock_guard lock(journal_lock);
            if (sequence - cursor > capacity) cursor = sequence - capacity;
            if (cursor >= end) break;
            line = journal.load()[cursor++ % capacity];
        }
        char row[300];
        snprintf(row, sizeof(row), "%lu %lu %s\n", (unsigned long)boot_id, (unsigned long)cursor, line.data());
        if (!reply(tls, row)) return;
    }
    reply(tls, "OK\n");
}

bool install(esp_tls_t* tls, const esp_partition_t* target, uint32_t length, const Digest& expected) {
    constexpr size_t block_size = 4096;
    static uint8_t block[block_size];
    const auto until = esp_timer_get_time() + 180000000;
    if (!reply(tls, "READY\n") || !receive(tls, block, block_size, until)) return false;
    esp_app_desc_t desc{};
    memcpy(&desc, block + sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t), sizeof(desc));
    esp_image_header_t header{};
    memcpy(&header, block, sizeof(header));
    if (header.magic != ESP_IMAGE_HEADER_MAGIC || header.chip_id != CONFIG_IDF_FIRMWARE_CHIP_ID ||
        !header.hash_appended || desc.magic_word != ESP_APP_DESC_MAGIC_WORD ||
        memcmp(desc.project_name, esp_app_get_description()->project_name, sizeof(desc.project_name))) return false;
    esp_ota_handle_t handle{};
    if (esp_ota_begin(target, OTA_WITH_SEQUENTIAL_WRITES, &handle) != ESP_OK) return false;
    for (size_t offset = 0; offset < length; offset += block_size) {
        const size_t n = std::min<size_t>(block_size, length - offset);
        if ((offset && !receive(tls, block, n, until)) || esp_ota_write(handle, block, n) != ESP_OK) {
            esp_ota_abort(handle);
            return false;
        }
    }
    if (esp_ota_end(handle) != ESP_OK) return false;
    Digest digest{};
    if (esp_partition_get_sha256(target, digest.data()) != ESP_OK || digest != expected) return false;
    return esp_ota_set_boot_partition(target) == ESP_OK;
}

void serve(esp_tls_t* tls) {
    const auto until = esp_timer_get_time() + 5000000;
    char op{};
    if (!receive(tls, &op, 1, until)) return;
    if (op == 'S') return status(tls);
    if (op == 'L') {
        uint32_t cursor;
        if (receive(tls, &cursor, sizeof(cursor), until)) logs(tls, ntohl(cursor));
        return;
    }
    Digest digest{};
    if (op == 'C') {
        if (!receive(tls, digest.data(), digest.size(), until) || digest != image || !healthy() ||
            (!pending.load() && state(running) != ESP_OTA_IMG_VALID)) {
            reply(tls, "NOT_READY\n");
            return;
        }
        if (pending.load()) {
            if (esp_ota_mark_app_valid_cancel_rollback() != ESP_OK) esp_restart();
            pending = false;
            esp_timer_stop(deadline);
            event(tag, "trial confirmed");
        }
        reply(tls, "OK\n");
        return;
    }
    uint32_t len{};
    if (op != 'U' || !receive(tls, &len, sizeof(len), until) ||
        !receive(tls, digest.data(), digest.size(), until)) return;
    len = ntohl(len);
    const auto* target = esp_ota_get_next_update_partition(nullptr);
    Mode idle = Mode::idle;
    if (!target || target->address == running->address || len < 4096 || len > target->size ||
        state(running) != ESP_OTA_IMG_VALID || pending.load() ||
        !mode.compare_exchange_strong(idle, Mode::updating)) {
        reply(tls, "BUSY_OR_INVALID\n");
        return;
    }
    // Reserve the mode first. A known capture stop must also reject the
    // admission if it occurred between validation and reservation.
    if (!healthy()) {
        mode = Mode::idle;
        reply(tls, "BUSY_OR_INVALID\n");
        return;
    }
    set_wifi_power_save(false);
    event(tag, "upload start slot=%s bytes=%u", target->label, unsigned(len));
    if (!install(tls, target, len, digest)) {
        set_wifi_power_save(true);
        event(tag, "upload rejected");
        mode = Mode::idle;
        reply(tls, "REJECTED\n");
        return;
    }
    event(tag, "upload verified slot=%s", target->label);
    reply(tls, "REBOOT\n");
    vTaskDelay(pdMS_TO_TICKS(350));
    esp_restart();
}

int bind_port(int type) {
    int fd = socket(AF_INET, type, 0);
    if (fd < 0) return -1;
    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_port = htons(port);
    if (bind(fd, reinterpret_cast<sockaddr*>(&local), sizeof(local)) < 0 ||
        (type == SOCK_STREAM && listen(fd, 2) < 0)) {
        close(fd);
        return -1;
    }
    return fd;
}

void server(void*) {
    psk_hint_key_t key{identity.key.data(), identity.key.size(), discovery};
    esp_tls_cfg_server_t cfg{};
    cfg.psk_hint_key = &key;
    cfg.tls_handshake_timeout_ms = 4000;
    const int udp = bind_port(SOCK_DGRAM);
    const int tcp = bind_port(SOCK_STREAM);
    if (udp < 0 || tcp < 0) {
        if (udp >= 0) close(udp);
        if (tcp >= 0) close(tcp);
        ESP_LOGE(tag, "bind failed");
        vTaskDelete(nullptr);
        return;
    }
    ESP_LOGI(tag, "ready slot=%s trial=%d", running->label, int(pending.load()));
    for (;;) {
        fd_set read_set;
        FD_ZERO(&read_set);
        FD_SET(udp, &read_set);
        FD_SET(tcp, &read_set);
        if (select(std::max(udp, tcp) + 1, &read_set, nullptr, nullptr, nullptr) < 0) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        if (FD_ISSET(udp, &read_set)) {
            sockaddr_in peer{};
            socklen_t size = sizeof(peer);
            char packet[sizeof(discovery)];
            const auto n = recvfrom(udp, packet, sizeof(packet), 0, reinterpret_cast<sockaddr*>(&peer), &size);
            if (n == sizeof(discovery)-1 && !memcmp(packet, discovery, n))
                sendto(udp, packet, n, 0, reinterpret_cast<sockaddr*>(&peer), size);
        }
        if (!FD_ISSET(tcp, &read_set)) continue;
        int fd = accept(tcp, nullptr, nullptr);
        if (fd < 0) continue;
        timeval timeout{5, 0};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
        auto* tls = esp_tls_init();
        if (tls) {
            if (esp_tls_server_session_create(&cfg, fd, tls) == 0) serve(tls);
            esp_tls_server_session_delete(tls);
        }
        close(fd);
    }
}
} // namespace

void boot() {
    running = esp_ota_get_running_partition();
    esp_ota_img_states_t current{};
    // A flash read failure must not silently disable the trial watchdog.
    ESP_ERROR_CHECK(esp_ota_get_state_partition(running, &current));
    pending = current == ESP_OTA_IMG_PENDING_VERIFY;
    if (!pending) return;
    esp_timer_create_args_t timer{};
    timer.callback = [](void*) { if (pending.load()) esp_restart(); };
    timer.name = "trial";
    ESP_ERROR_CHECK(esp_timer_create(&timer, &deadline));
    ESP_ERROR_CHECK(esp_timer_start_once(deadline, 60000000));
}

esp_err_t start() {
    if (esp_flash_read(nullptr, &identity, 0x14000, sizeof(identity)) != ESP_OK ||
        memcmp(identity.magic, "SPKR_OTA", 8)) return ESP_ERR_NOT_FOUND;
    if (esp_partition_get_sha256(running, image.data()) != ESP_OK) return ESP_ERR_INVALID_CRC;
    journal = static_cast<Line*>(heap_caps_calloc(capacity, sizeof(Line), MALLOC_CAP_SPIRAM));
    if (!journal) return ESP_ERR_NO_MEM;
    boot_id = esp_random();
    event(tag, "boot slot=%s trial=%d", running->label, int(pending.load()));
    return xTaskCreate(server, "maintenance", 10240, nullptr, 3, nullptr) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

void heartbeat(unsigned drops) {
    // Only the audio task counts frames. Publish readiness and age together.
    static unsigned previous_ms{}, clean_frames{};
    const unsigned now = millis();
    if (losses.exchange(drops) != drops || now - previous_ms > max_audio_gap_ms) clean_frames = 0;
    else if (clean_frames < 96) ++clean_frames;
    previous_ms = now;
    ready_audio_ms.store(clean_frames >= 96 ? now : 0);
}

void audio_stopped() {
    // Neither a recent heartbeat nor a late one can undo this terminal fault.
    capture_terminated = true;
}

bool enter_dialogue() {
    Mode idle = Mode::idle;
    return mode.compare_exchange_strong(idle, Mode::dialogue);
}

void leave_dialogue() {
    Mode dialogue = Mode::dialogue;
    mode.compare_exchange_strong(dialogue, Mode::idle);
}

void event(const char* source, const char* format, ...) {
    auto* buffer = journal.load();
    if (!buffer) return;
    Line line{};
    int prefix = snprintf(line.data(), line.size(), "I (%u) %s: ", millis(), source);
    if (prefix < 0 || size_t(prefix) >= line.size()) return;
    va_list args;
    va_start(args, format);
    vsnprintf(line.data() + prefix, line.size() - prefix, format, args);
    va_end(args);
    std::lock_guard lock(journal_lock);
    buffer[sequence++ % capacity] = line;
}
} // namespace diag::maintenance
