#pragma once
#include "cJSON.h"
#include <cstdint>

namespace diag::web {
// Caller owns the returned JSON. Only the dialogue worker starts searches.
cJSON* search(const char* key, const char* query, bool (*stop)(), int64_t turn_deadline_us);
}
