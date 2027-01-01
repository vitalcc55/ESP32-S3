#pragma once
#include "esp_err.h"
#include <cstdint>
#include <span>

namespace diag {
// Only changes observable by the local voice turn.
enum class DialogueStatus { waiting, follow_up, playing, failed, finished };
bool interrupt_reply();
bool session_failed();
// Terminal input failure: callable by capture/feed even before dialogue starts.
// Only signals the worker; the audio owner later joins it via stop_dialogue().
void request_dialogue_stop();
void stop_dialogue();
esp_err_t start_dialogue(const char* realtime_key);
std::span<int16_t> recording();
void prepare_turn();
// The prefix [0, samples) becomes immutable until the worker finishes.
void publish_audio(size_t samples);
void stop_upload();
enum class CaptureEnd { commit, discard };
void finish_recording(size_t samples, CaptureEnd end);
DialogueStatus dialogue_status();
}
