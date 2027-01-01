#pragma once
#include <cstdint>
#include "esp_err.h"

namespace diag::maintenance {
void boot();
esp_err_t start();
void heartbeat(unsigned drops);
// Permanent for this boot. The dialogue owner releases its mode after cleanup.
void audio_stopped();
bool enter_dialogue();
void leave_dialogue();
void event(const char* tag, const char* format, ...) __attribute__((format(printf, 2, 3)));
}
