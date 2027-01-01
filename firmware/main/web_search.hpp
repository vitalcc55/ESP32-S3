#pragma once
#include "cJSON.h"
#include <cstdint>

namespace diag::web {
enum class Status { confirmed, unverified, cancelled, timeout };
struct Result {
    Status status{Status::unverified};
    cJSON* answer{}; // Owned by the caller when confirmed.
};
// Only the dialogue worker starts searches.
Result search(const char* key, const char* query, bool (*stop)(), int64_t turn_deadline_us);
}
