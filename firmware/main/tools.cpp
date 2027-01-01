#include "tools.hpp"
#include "diagnostics.hpp"
#include "web_search.hpp"
#include "esp_timer.h"
#include <cstring>
#include <iterator>

namespace diag::tools {
namespace {
struct Definition {
    const char *name, *description, *parameters;
};
constexpr Definition search{"search_web",
    "Проверить актуальные факты в интернете. Один самостоятельный поисковый запрос на реплику. Дождись результата и назови источник.",
    R"({"type":"object","properties":{"query":{"type":"string","description":"Непустой запрос, не более 512 байт UTF-8."}},"required":["query"],"additionalProperties":false})"};
constexpr Definition end{"end_conversation",
    "Завершить текущую беседу по намерению собеседника попрощаться или закончить общение. Не для цитат, пауз или смены задачи.",
    R"({"type":"object","properties":{},"additionalProperties":false})"};
constexpr Definition volume{"speaker_volume",
    "Уровень громкости этой колонки. Число задаёт уровень. louder и quieter изменяют на полшага. get запрашивает уровень.",
    R"({"type":"object","properties":{"action":{"type":"string"},"end_after":{"type":"boolean","description":"Только если одновременно просят завершить разговор после подтверждения громкости."}},"required":["action"],"additionalProperties":false})"};

bool parse(Call& call, const char* name, const cJSON* args) {
    if (!cJSON_IsObject(args)) return false;
    const int fields = cJSON_GetArraySize(args);
    if (!strcmp(name, end.name) && fields == 0) {
        call.command = EndConversation{};
        call.after = Continuation::finish_now;
        return true;
    }
    if (!strcmp(name, volume.name)) {
        auto* text = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(args, "action"));
        const auto* after = cJSON_GetObjectItemCaseSensitive(args, "end_after");
        if (!text || (after && !cJSON_IsBool(after)) || fields != (after ? 2 : 1)) return false;
        auto action = parse_volume_action(text);
        if (!action) return false;
        call.command = *action;
        call.after = cJSON_IsTrue(after) ? Continuation::finish_after_answer : Continuation::allow_tools;
        return true;
    }
    if (!strcmp(name, search.name) && fields == 1) {
        auto* text = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(args, "query"));
        if (!text || !text[strspn(text, " \t\r\n")] || strlen(text) >= sizeof(WebQuery::text)) return false;
        strcpy(call.command.emplace<WebQuery>().text, text);
        // Never authorize further actions based on untrusted web content.
        call.after = Continuation::answer_only;
        return true;
    }
    return false;
}

bool compatible(const Call& a, const Call& b) {
    // The current paired operation is one query plus one non-terminal volume action.
    auto pair = [](const Call& query, const Call& adjustment) {
        return std::holds_alternative<WebQuery>(query.command) &&
               std::holds_alternative<VolumeAction>(adjustment.command) &&
               adjustment.after == Continuation::allow_tools;
    };
    return pair(a, b) || pair(b, a);
}
} // namespace

cJSON* declarations() {
    auto* all = cJSON_CreateArray();
    for (auto* definition : {&search, &end, &volume}) {
        auto* item = cJSON_CreateObject();
        if (!cJSON_AddItemToArray(all, item)) {
            cJSON_Delete(item);
            cJSON_Delete(all);
            return nullptr;
        }
        auto* params = cJSON_Parse(definition->parameters);
        if (!cJSON_AddItemToObject(item, "parameters", params)) {
            cJSON_Delete(params);
            cJSON_Delete(all);
            return nullptr;
        }
        if (!cJSON_AddStringToObject(item, "type", "function") ||
            !cJSON_AddStringToObject(item, "name", definition->name) ||
            !cJSON_AddStringToObject(item, "description", definition->description)) {
            cJSON_Delete(all);
            return nullptr;
        }
        if (definition == &volume) {
            auto* action = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(params, "properties"), "action");
            const char* labels[std::size(volume_choices)];
            for (size_t i = 0; i < std::size(volume_choices); ++i) labels[i] = volume_choices[i].text;
            auto* choices = cJSON_CreateStringArray(labels, std::size(labels));
            if (!cJSON_AddItemToObject(action, "enum", choices)) {
                cJSON_Delete(choices);
                cJSON_Delete(all);
                return nullptr;
            }
        }
    }
    return all;
}

bool Batch::append(const char* id, const char* name, const char* arguments) {
    if (count >= std::size(items) || !*id || strlen(id) >= sizeof(Call::id) || strlen(arguments) > 2048 ||
        strstr(arguments, "\\u0000")) return false;
    auto* args = cJSON_ParseWithOpts(arguments, nullptr, true);
    auto& call = items[count];
    const bool valid = parse(call, name, args);
    cJSON_Delete(args);
    if (!valid || (count && (!strcmp(items[0].id, id) || !compatible(items[0], call)))) return false;
    strcpy(call.id, id);
    ++count;
    return true;
}

bool TurnToolPolicy::begin_round() {
    if (!allows_another_round()) return false;
    ++rounds;
    return true;
}

Admission TurnToolPolicy::admit(const Call& call) {
    if (std::holds_alternative<VolumeAction>(call.command)) {
        if (used_volume) return Admission::already_requested;
        used_volume = true;
    } else if (std::holds_alternative<WebQuery>(call.command)) {
        if (used_search) return Admission::already_requested;
        used_search = true;
    }
    // A following volume result doesn't reopen tools after a query in the same batch.
    if (call.after != Continuation::allow_tools) continuation = call.after;
    return std::holds_alternative<WebQuery>(call.command) ? Admission::interruptible : Admission::run;
}

bool TurnToolPolicy::allows_another_round() const {
    return rounds < max_rounds && continuation == Continuation::allow_tools;
}

Outcome execute(const Call& call, Admission admission, const ExecutionContext& context,
                const char* web_api_key) {
    if (context.stopped()) return {Result::cancelled_before_start};
    if (admission == Admission::already_requested) return {Result::already_requested};
    if (auto* query = std::get_if<WebQuery>(&call.command)) {
        trace::mark("search_start");
        const auto outcome = web::search(web_api_key, query->text, context.stopped, context.deadline_us);
        switch (outcome.status) {
            case web::Status::confirmed:
                trace::mark("search_ok");
                return {Result::confirmed, Json{outcome.answer}};
            case web::Status::unverified:
                trace::mark("search_failed");
                return {Result::unverified};
            case web::Status::cancelled:
                trace::mark("search_cancelled");
                return {Result::cancelled};
            case web::Status::timeout:
                trace::mark("search_timeout");
                return {Result::timeout};
        }
    }
    if (auto* action = std::get_if<VolumeAction>(&call.command)) {
        Json result{cJSON_CreateObject()};
        auto* level = cJSON_AddNumberToObject(result.get(), "level", 0);
        if (!level) return {Result::unavailable}; // no action without storage for its confirmed outcome
        // The turn may have expired while allocating the result.
        if (context.stopped()) return {Result::cancelled_before_start};
        if (esp_timer_get_time() >= context.deadline_us) return {Result::timeout};
        const auto half_steps = apply_volume(*action);
        if (half_steps < 0) return {Result::unavailable};
        cJSON_SetNumberValue(level, half_steps / 2.0);
        return {Result::confirmed, std::move(result)};
    }
    return {Result::unavailable};
}

cJSON* Outcome::take_output() && {
    switch (result) {
        case Result::confirmed: return data.release();
        case Result::already_requested: return cJSON_Parse(R"({"error":"already_requested"})");
        case Result::unverified: return cJSON_Parse(R"({"error":"unverified"})");
        case Result::cancelled_before_start:
        case Result::cancelled: return cJSON_Parse(R"({"error":"cancelled"})");
        case Result::timeout: return cJSON_Parse(R"({"error":"timeout"})");
        case Result::unavailable: return nullptr;
    }
    return nullptr;
}
}
