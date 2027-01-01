#pragma once
#include <cstdint>
#include <span>
#include <string_view>

namespace diag::trace {
// Capture may advance one slot while the transport reconciles the old reply.
enum class Fault {
    none, no_command, overrun, unconfigured, offline, clock, websocket, transport,
    timeout, model, protocol, api, audio_limit, decode, encode, send, tool,
    resample, playback, capture_failed, interrupted, context, empty_response
};
void next_slot();
void follow_capture();
void begin(bool follow_up = false);
enum class Mute { already_silent, amplifier_off, failed };
void interruption(Mute result, unsigned mute_us);
void truncation(unsigned cut_ms, unsigned received_ms, bool cancel);
void fail(Fault reason);
void mark(const char* stage);
void capture(std::span<const int16_t> pcm, unsigned dma, unsigned queue, unsigned backlog);
void transcript(std::string_view text);
void action(std::string_view validated, int from, int to);
void first_audio();
void playback(unsigned buffered, bool completed, float gain);
void finish(unsigned output_samples, unsigned max_gap_ms);
}
