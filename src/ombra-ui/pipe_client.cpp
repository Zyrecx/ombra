#include "ombra-ui/pipe_client.h"

#include "ombra/log.h"
#include "ombra/config.h"
#include "ombra/protocol.h"

#include <algorithm>
#include <cstring>

namespace ombra_ui {

using ombra::JsonValue;
using ombra::ParseJson;
using ombra::WriteJsonCompact;

bool PipeClient::Connect(unsigned long timeout_ms, const std::function<bool()>& keep_waiting) {
    const Deadline deadline(timeout_ms);
    for (;;) {
        ombra::OsError           error  = 0;
        const EnginePipe::Opened opened = pipe_.Open(&error);
        if (opened == EnginePipe::Opened::Yes) return true;
        if (opened == EnginePipe::Opened::Failed) {
            ombra::Log::Warn("pipe_client: connect failed (err=%lu)", static_cast<unsigned long>(error));
            return false;
        }
        if (deadline.Left() == 0) return false;
        if (keep_waiting && !keep_waiting()) return false;
        EnginePipe::WaitToRetry(opened);
    }
}

namespace {

bool CanRetry(const JsonValue& req) {
    const auto* type = req.Find("type");
    if (!type || type->type != JsonValue::Type::String) return false;
    const auto& name = type->str;
    if (name == "set_config") {
        const auto* patch = req.Find("config");
        if (!patch || patch->type != JsonValue::Type::Object) return false;
        for (const auto& [key, value] : patch->obj) {
            const auto& settings = ombra::AllSettings();
            const auto setting = std::find_if(settings.begin(), settings.end(),
                [&](const auto& meta) { return key == meta.key; });
            if (setting == settings.end() || setting->kind == ombra::SettingKind::Action) return false;
        }
        return true;
    }
    return name == "get_schema" || name == "get_config" || name == "get_status" ||
           name == "preview_config" || name == "list_monitors" || name == "list_windows" ||
           name == "list_processes" || name == "list_audio_sessions" || name == "list_audio_devices" ||
           name == "audio_status" || name == "addon_runs" || name == "set_armed";
}

}  // namespace

bool PipeClient::Exchange(const JsonValue& msg, std::string& reply, unsigned long timeout_ms) {
    if (!pipe_.Write(WriteJsonCompact(msg) + "\n", timeout_ms)) return false;
    // Waited for, not polled: a poll's sleep was most of a request's time, and opening the overlay
    // makes several in a row.
    reply.clear();
    const Deadline deadline(timeout_ms);
    for (;;) {
        char         buf[4096];
        const size_t n = pipe_.Read(buf, sizeof(buf), deadline.Left());
        if (n == 0) return false;
        const char* nl = static_cast<const char*>(std::memchr(buf, '\n', n));
        reply.append(buf, nl ? static_cast<size_t>(nl - buf) : n);
        if (nl) return true;
    }
}

bool PipeClient::Hello(unsigned long timeout_ms, std::string* reject_reason) {
    if (!Connected()) return false;
    JsonValue hello = JsonValue::MakeObject();
    hello.Set("type", JsonValue::MakeStr("hello"));
    hello.Set("id", JsonValue::MakeNum(next_id_++));
    hello.Set("v", JsonValue::MakeNum(ombra::kProtocolVersion));
    std::string line;
    if (!Exchange(hello, line, timeout_ms)) return false;
    try {
        JsonValue         resp = ParseJson(line);
        const JsonValue*  ok   = resp.Find("ok");
        if (ok && ok->type == JsonValue::Type::Bool && ok->b) return true;
        // An explicit response, just not a success one (e.g. a version mismatch) — distinct from
        // "nothing came back at all" so a caller knows retrying can't help.
        if (reject_reason) {
            const JsonValue* err = resp.Find("message");
            if (!err || err->type != JsonValue::Type::String) err = resp.Find("error");
            *reject_reason = (err && err->type == JsonValue::Type::String) ? err->str
                                                                            : "rejected (no reason given)";
        }
        return false;
    } catch (const std::string& err) {
        ombra::Log::Error("pipe_client: hello response failed to parse: %s", err.c_str());
        return false;
    }
}

bool PipeClient::Reconnect(unsigned long timeout_ms) {
    if (Connect(timeout_ms) && Hello(timeout_ms)) return true;
    Close();  // or the next request would skip the handshake and read its late reply
    return false;
}

std::optional<JsonValue> PipeClient::Request(JsonValue req, unsigned long timeout_ms) {
    if (!Connected() && !Reconnect(1500)) return std::nullopt;

    auto try_once = [&]() -> std::optional<JsonValue> {
        const int id = next_id_++;
        JsonValue r = req;
        r.Set("id", JsonValue::MakeNum(id));
        std::string line;
        if (!Exchange(r, line, timeout_ms)) return std::nullopt;
        try {
            auto response = ParseJson(line);
            const auto* reply_id = response.Find("id");
            if (!reply_id || reply_id->type != JsonValue::Type::Number || reply_id->num != id)
                return std::nullopt;
            return response;
        } catch (const std::string& err) {
            ombra::Log::Error("pipe_client: response failed to parse: %s", err.c_str());
            return std::nullopt;
        }
    };

    if (auto result = try_once()) return result;

    // A missing reply cannot tell us whether an action happened. Never repeat saves,
    // screenshots or action settings. Close the handle so a late reply cannot answer the next
    // request; that request reconnects before sending anything.
    Close();
    if (!CanRetry(req)) return std::nullopt;
    ombra::Log::Info("pipe_client: request failed, reconnecting (engine may have restarted)");
    if (!Reconnect(1500)) {
        ombra::Log::Error("pipe_client: reconnect failed -- engine unreachable");
        return std::nullopt;
    }
    auto result = try_once();
    if (!result) Close();
    return result;
}

}  // namespace ombra_ui
