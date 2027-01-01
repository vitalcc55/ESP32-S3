#pragma once
#include <cstdint>
#include <span>
#include <string_view>

namespace diag::trace {
// One in-flight turn. Reset before notifying the worker, summarize only
// after WebSocket teardown. Cross-task timestamps use the same monotonic clock.
enum class Fault {
    none, no_command, overrun, unconfigured, offline, clock, websocket, transport,
    timeout, model, protocol, api, audio_limit, decode, encode, send, tool,
    resample, playback, capture_failed, empty_response
};
void begin();
void fail(Fault reason);
void mark(const char* stage);
void capture(std::span<const int16_t> pcm, unsigned dma, unsigned queue, unsigned backlog);
void transcript(std::string_view text);
void action(std::string_view validated, int from, int to);
void first_audio();
void playback(unsigned buffered, bool completed, float gain);
void finish(unsigned output_samples, unsigned max_gap_ms);
}
