#pragma once
#include "esp_err.h"
#include <cstdint>
#include <span>

namespace diag {
enum class Reply { waiting, interruptible_operation, follow_up, playing, interrupted, failed, finished };
bool interrupt_reply();
bool session_failed();
void stop_dialogue_input();
esp_err_t start_dialogue();
std::span<int16_t> recording();
void prepare_turn();
// The prefix [0, samples) becomes immutable until the worker finishes.
void publish_audio(size_t samples);
void stop_upload();
enum class CaptureEnd { commit, discard };
void finish_recording(size_t samples, CaptureEnd end);
Reply reply_state();
esp_err_t begin_playback(float gain_db);
esp_err_t write_playback(std::span<const int16_t> pcm);
esp_err_t end_playback();
esp_err_t silence_playback();
unsigned playback_position_ms();
}
