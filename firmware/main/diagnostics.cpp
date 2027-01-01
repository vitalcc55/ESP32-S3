#include "diagnostics.hpp"
#include "measurements.hpp"
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include <atomic>
#include <cstring>

namespace diag::trace {
namespace {
constexpr char tag[] = "turn";
constexpr const char* names[] = {
    "none", "no_command", "overrun", "unconfigured", "offline", "clock", "websocket",
    "transport", "timeout", "model", "protocol", "api", "audio_limit", "decode",
    "encode", "send", "tool", "resample", "playback", "capture_failed", "empty_response"
};
static_assert(std::size(names) == unsigned(Fault::empty_response) + 1);
std::atomic<Fault> fault{};
unsigned id;
int64_t start;
unsigned end_ms, first_ms, playback_ms;
const char* heard;
char selected[12];
unsigned elapsed() { return unsigned((esp_timer_get_time() - start) / 1000); }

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

void begin() {
    ++id;
    start = esp_timer_get_time();
    end_ms = first_ms = playback_ms = 0;
#ifdef SPEAKER_TRACE_ASR
    heard = "unknown";
#else
    heard = "off";
#endif
    strcpy(selected, "none");
    fault = Fault::none;
    mark("wake");
}

void mark(const char* stage) {
    ESP_LOGI(tag, "id=%u t=%u stage=%s", id, elapsed(), stage);
}

void fail(Fault reason) {
    auto expected = Fault::none;
    if (fault.compare_exchange_strong(expected, reason)) mark(names[unsigned(reason)]);
}

void capture(std::span<const int16_t> pcm, unsigned dma, unsigned queue, unsigned backlog) {
    end_ms = elapsed();
    Level level{};
    for (auto v : pcm) level.add(v);
    ESP_LOGI(tag, "id=%u t=%u stage=capture ms=%u rms=%.0f peak=%u clip=%u dma=%u queue=%u backlog=%u",
             id, end_ms, unsigned(pcm.size()/16), level.rms(), level.peak, level.clipped, dma, queue, backlog);
}

void transcript(std::string_view text) {
    heard = classify(text);
    ESP_LOGI(tag, "id=%u t=%u stage=asr hint=%s", id, elapsed(), heard);
}

void action(std::string_view validated, int from, int to) {
    snprintf(selected, sizeof(selected), "%.*s", int(validated.size()), validated.data());
    ESP_LOGI(tag, "id=%u t=%u stage=volume action=%s from=%.1f to=%.1f",
             id, elapsed(), selected, from/2.0, to/2.0);
}

void first_audio() {
    first_ms = elapsed();
    mark("first_audio");
}

void playback(unsigned buffered, bool completed, float gain) {
    if (!playback_ms) playback_ms = elapsed();
    ESP_LOGI(tag, "id=%u t=%u stage=play buffered_ms=%u streaming=%d gain_db=%.1f",
             id, elapsed(), buffered/24, !completed, gain);
}

void finish(unsigned output_samples, unsigned max_gap_ms) {
    const auto error = fault.load();
    const auto after_end = [](unsigned t) { return t && end_ms ? int(t) - int(end_ms) : -1; };
    ESP_LOGI(tag, "id=%u t=%u stage=end result=%s hint=%s action=%s first_ms=%d play_ms=%d audio_ms=%u max_write_gap_ms=%u min_ram=%zu",
             id, elapsed(), error == Fault::none ? "ok" : names[unsigned(error)], heard, selected,
             after_end(first_ms), after_end(playback_ms), output_samples/16, max_gap_ms,
             heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
}
}
