#pragma once
#include <algorithm>
#include <string_view>

namespace diag {
// Half steps avoid accumulating rounding errors at the endpoints.
constexpr int next_volume(int current, std::string_view action) {
    if (action == "get") return current;
    if (action == "louder") return std::min(current + 1, 20);
    if (action == "quieter") return std::max(current - 1, 2);
    if (action == "10") return 20;
    if (action.size() == 1 && action[0] >= '1' && action[0] <= '9') return 2 * (action[0] - '0');
    return -1;
}

void load_volume();
int apply_volume(std::string_view action);
float gain_db();
}
