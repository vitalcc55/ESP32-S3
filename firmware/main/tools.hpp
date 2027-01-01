#pragma once
#include "cJSON.h"
#include <cstddef>

namespace diag::tools {
enum class Kind { volume, end, search };
struct Call {
    Kind kind{};
    char id[128]{};
    char argument[513]{};
    bool end_after{};
};

struct Batch {
    Call items[2]{};
    size_t count{}, delivered{};
    bool append(const char* id, const char* name, const char* arguments);
};

cJSON* execute(const Call& call, const char* key, bool (*stop)());
char* output_event(const Call& call, const cJSON* result);
}
