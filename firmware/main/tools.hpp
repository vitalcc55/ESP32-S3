#pragma once
#include "volume.hpp"
#include "cJSON.h"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <variant>

namespace diag::tools {
struct EndConversation {};
struct WebQuery { char text[513]; };
using Command = std::variant<EndConversation, VolumeAction, WebQuery>;

enum class Continuation { allow_tools, answer_only, finish_after_answer, finish_now };
struct Call {
    char id[128]{};
    Command command{};
    Continuation after{Continuation::allow_tools};
};

struct Batch {
    Call items[2]{};
    size_t count{};
    bool append(const char* id, const char* name, const char* arguments);
};

// The tool owner supplies the declarations; Realtime owns the session envelope.
cJSON* declarations();

struct ExecutionContext {
    int64_t deadline_us;
    bool (*stopped)();
};
enum class Admission { run, interruptible, already_requested };
struct TurnToolPolicy {
    bool begin_round();
    Admission admit(const Call& call);
    bool allows_another_round() const;
    Continuation continuation{Continuation::allow_tools};
private:
    static constexpr unsigned max_rounds = 2;
    unsigned rounds{};
    bool used_volume{}, used_search{};
};

enum class Result { confirmed, already_requested, unverified, cancelled_before_start, cancelled, timeout, unavailable };
struct DeleteJson { void operator()(cJSON* value) const { cJSON_Delete(value); } };
using Json = std::unique_ptr<cJSON, DeleteJson>;
struct Outcome {
    Result result;
    Json data{}; // Confirmed result remains owned until transport takes it.
    cJSON* take_output() &&;
};
Outcome execute(const Call& call, Admission admission, const ExecutionContext& context,
                const char* web_api_key);
}
