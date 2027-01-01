#include "tools.hpp"
#include "volume.hpp"
#include "web_search.hpp"
#include <cstring>

namespace diag::tools {
namespace {
bool parse(Call& call, const char* name, const cJSON* args) {
    if (!cJSON_IsObject(args)) return false;
    const int fields = cJSON_GetArraySize(args);
    if (!strcmp(name, "end_conversation")) {
        call.kind = Kind::end;
        return fields == 0;
    }
    const bool volume = !strcmp(name, "speaker_volume");
    if (!volume && strcmp(name, "search_web")) return false;
    auto* value = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(args, volume ? "action" : "query"));
    if (!value || !value[strspn(value, " \t\r\n")] || strlen(value) >= sizeof(call.argument)) return false;
    if (volume) {
        const auto* after = cJSON_GetObjectItemCaseSensitive(args, "end_after");
        if ((after && !cJSON_IsBool(after)) || fields != (after ? 2 : 1) || next_volume(12, value) < 0)
            return false;
        call.end_after = cJSON_IsTrue(after);
    } else if (fields != 1) return false;
    call.kind = volume ? Kind::volume : Kind::search;
    strcpy(call.argument, value);
    return true;
}
} // namespace

bool Batch::append(const char* id, const char* name, const char* arguments) {
    if (count >= 2 || !*id || strlen(id) >= sizeof(Call::id) || strlen(arguments) > 2048 ||
        strstr(arguments, "\\u0000")) return false;
    auto* args = cJSON_ParseWithOpts(arguments, nullptr, true);
    auto& call = items[count];
    const bool valid = parse(call, name, args);
    cJSON_Delete(args);
    if (!valid) return false;
    if (count && (!strcmp(items[0].id, id) || items[0].kind == call.kind ||
                  call.kind == Kind::end || items[0].kind == Kind::end ||
                  items[0].end_after || call.end_after)) return false;
    strcpy(call.id, id);
    ++count;
    return true;
}

cJSON* execute(const Call& call, const char* key, bool (*stop)()) {
    if (stop()) return nullptr;
    if (call.kind == Kind::search) {
        if (auto* data = web::search(key, call.argument, stop)) return data;
        return cJSON_Parse(R"({"error":"unverified"})");
    }
    if (call.kind != Kind::volume) return nullptr;
    auto* result = cJSON_CreateObject();
    auto* level = cJSON_AddNumberToObject(result, "level", 0);
    if (!level) {
        cJSON_Delete(result);
        return nullptr;
    }
    const int applied = apply_volume(call.argument);
    cJSON_SetNumberValue(level, applied / 2.0);
    return result;
}

char* output_event(const Call& call, const cJSON* result) {
    auto* event = cJSON_Parse(R"({"type":"conversation.item.create","item":{"type":"function_call_output"}})");
    auto* item = cJSON_GetObjectItemCaseSensitive(event, "item");
    char* value = cJSON_PrintUnformatted(result);
    char* json = value && cJSON_AddStringToObject(item, "call_id", call.id) &&
                 cJSON_AddStringToObject(item, "output", value) ? cJSON_PrintUnformatted(event) : nullptr;
    cJSON_free(value);
    cJSON_Delete(event);
    return json;
}
}
