#include "diagnostics.hpp"
#include "maintenance.hpp"
#include "measurements.hpp"
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include <atomic>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <cstring>

namespace diag::trace {
namespace {
constexpr char tag[] = "turn";
#define TURN_LOG(...) do { ESP_LOGI(tag, __VA_ARGS__); maintenance::event(tag, __VA_ARGS__); } while (0)
constexpr const char* names[] = {
    "none", "no_command", "overrun", "unconfigured", "offline", "clock", "websocket",
    "transport", "timeout", "model", "protocol", "api", "audio_limit", "decode",
    "encode", "send", "tool", "resample", "playback", "capture_failed", "interrupted", "context", "empty_response"
};
static_assert(std::size(names) == unsigned(Fault::empty_response) + 1);
struct Trace {
    std::atomic<Fault> fault{};
    unsigned id;
    int64_t start;
    unsigned end_ms, first_ms, playback_ms;
    const char* heard;
    char selected[12];
    unsigned elapsed() const { return unsigned((esp_timer_get_time() - start) / 1000); }
};
Trace slots[2]{};
std::atomic<TaskHandle_t> mic{};
unsigned voice_slot{}, serial{};
std::atomic_uint transport_slot{};
Trace& current() {
    return slots[xTaskGetCurrentTaskHandle() == mic.load() ? voice_slot : transport_slot.load()];
}

// Diagnostic hints only. These categories never drive the speaker.
const char* classify(std::string_view text) {
    auto has = [text](std::string_view word) { return text.find(word) != text.npos; };
    const bool up = has("громче") || has("Громче") || has("рибав") || has("велич");
    const bool down = has("тише") || has("Тише") || has("убав") || has("Убав") || has("меньш");
    if (up && down) return "ambiguous";
    if (up) return "louder";
    if (down) return "quieter";
    if (has("аксим") || has("а полную")) return "10";
    if (has("иним")) return "1";
    if (!has("ромк")) return "other";
    constexpr const char* words[] = {"ноль","один","два","три","четыре","пять","шесть","семь","восемь","девять","десять"};
    constexpr const char* levels[] = {"0","1","2","3","4","5","6","7","8","9","10"};
    const char* found = nullptr;
    constexpr std::string_view separators = " ,.!?:;\n\t";
    while (!text.empty()) {
        const auto n = text.find_first_of(separators);
        const auto token = text.substr(0, n);
        for (int i = 0; i <= 10; ++i) {
            if (token != levels[i] && token != words[i]) continue;
            if (found) return "ambiguous";
            found = levels[i];
        }
        if (n == text.npos) break;
        text.remove_prefix(n + 1);
    }
    return found ? found : "volume";
}
}

void next_slot() { voice_slot ^= 1; }
void follow_capture() { transport_slot = voice_slot; }
void begin(bool follow_up) {
    mic.store(xTaskGetCurrentTaskHandle());
    auto& d = current();
    d.id = ++serial;
    d.start = esp_timer_get_time();
    d.end_ms = d.first_ms = d.playback_ms = 0;
#ifdef SPEAKER_TRACE_ASR
    d.heard = "unknown";
#else
    d.heard = "off";
#endif
    strcpy(d.selected, "none");
    d.fault = Fault::none;
    mark(follow_up ? "follow_up" : "wake");
}

void mark(const char* stage) {
    auto& d = current();
    TURN_LOG("id=%u t=%u stage=%s", d.id, d.elapsed(), stage);
}

void interruption(Mute result, unsigned mute_us) {
    auto& d = current();
    const char* outcome = result == Mute::already_silent ? "already_silent" :
                          result == Mute::amplifier_off ? "amplifier_off" : "failed";
    TURN_LOG("id=%u t=%u stage=mute mute=%s mute_us=%u", d.id, d.elapsed(), outcome, mute_us);
}

void truncation(unsigned cut_ms, unsigned received_ms, bool cancel) {
    auto& d = current();
    TURN_LOG("id=%u t=%u stage=trim cut_ms=%u received_ms=%u cancel=%d",
             d.id, d.elapsed(), cut_ms, received_ms, cancel);
}

void fail(Fault reason) {
    auto& d = current();
    auto expected = Fault::none;
    if (d.fault.compare_exchange_strong(expected, reason)) mark(names[unsigned(reason)]);
}

void capture(std::span<const int16_t> pcm, unsigned dma, unsigned queue, unsigned backlog) {
    auto& d = current();
    d.end_ms = d.elapsed();
    Level level{};
    for (auto v : pcm) level.add(v);
    TURN_LOG("id=%u t=%u stage=capture ms=%u rms=%.0f peak=%u clip=%u dma=%u queue=%u backlog=%u",
             d.id, d.end_ms, unsigned(pcm.size()/16), level.rms(), level.peak, level.clipped, dma, queue, backlog);
}

void transcript(std::string_view text) {
    auto& d = current();
    d.heard = classify(text);
    TURN_LOG("id=%u t=%u stage=asr hint=%s", d.id, d.elapsed(), d.heard);
}

void action(std::string_view validated, int from, int to) {
    auto& d = current();
    snprintf(d.selected, sizeof(d.selected), "%.*s", int(validated.size()), validated.data());
    TURN_LOG("id=%u t=%u stage=volume action=%s from=%.1f to=%.1f",
             d.id, d.elapsed(), d.selected, from/2.0, to/2.0);
}

void first_audio() {
    auto& d = current();
    if (!d.first_ms) d.first_ms = d.elapsed();
    mark("first_audio");
}

void playback(unsigned buffered, bool completed, float gain) {
    auto& d = current();
    if (!d.playback_ms) d.playback_ms = d.elapsed();
    TURN_LOG("id=%u t=%u stage=play buffered_ms=%u streaming=%d gain_db=%.1f",
             d.id, d.elapsed(), buffered/24, !completed, gain);
}

void finish(unsigned output_samples, unsigned max_gap_ms) {
    auto& d = current();
    const auto error = d.fault.load();
    const auto after_end = [&d](unsigned t) { return t && d.end_ms ? int(t) - int(d.end_ms) : -1; };
    TURN_LOG("id=%u t=%u stage=end result=%s hint=%s action=%s first_ms=%d play_ms=%d output_pcm_ms=%u max_write_gap_ms=%u min_ram=%zu",
             d.id, d.elapsed(), error == Fault::none ? "ok" : names[unsigned(error)], d.heard, d.selected,
             after_end(d.first_ms), after_end(d.playback_ms), output_samples/(sample_rate/1000), max_gap_ms,
             heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
}
}
