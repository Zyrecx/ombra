#include "ombra-ui/pipe_client.h"

#include "ombra-ui/pipe_io.h"
#include "ombra/log.h"
#include "ombra/config.h"
#include "ombra/paths.h"
#include "ombra/protocol.h"

#include <algorithm>
#include <cstring>

namespace ombra_ui {

using ombra::JsonValue;
using ombra::ParseJson;
using ombra::WriteJsonCompact;

PipeClient::~PipeClient() {
    Close();
    if (io_) CloseHandle(io_);
}

void PipeClient::Close() {
    if (pipe_ != INVALID_HANDLE_VALUE) {
        CloseHandle(pipe_);
        pipe_ = INVALID_HANDLE_VALUE;
    }
}

bool PipeClient::Connect(DWORD timeout_ms, const std::function<bool()>& keep_waiting) {
    Close();
    const ULONGLONG deadline = GetTickCount64() + timeout_ms;
    for (;;) {
        HANDLE h = CreateFileW(ombra::Instance().pipe_name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                OPEN_EXISTING, kPipeClientFlags, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            pipe_ = h;
            return true;
        }
        // Same two retryable errors the pipe tests' client (tests/instance_tests.cpp) retries:
        // ERROR_FILE_NOT_FOUND means the engine's accept thread hasn't created its first pipe
        // instance yet (this is exactly the race ombra-ui hits spawning ombra.exe), ERROR_PIPE_BUSY
        // means an instance exists but every slot is serving another client right now.
        const DWORD err = GetLastError();
        if (err != ERROR_PIPE_BUSY && err != ERROR_FILE_NOT_FOUND) {
            ombra::Log::Warn("pipe_client: connect failed (err=%lu)", err);
            return false;
        }
        if (GetTickCount64() >= deadline) return false;
        if (keep_waiting && !keep_waiting()) return false;
        if (err == ERROR_PIPE_BUSY) WaitNamedPipeW(ombra::Instance().pipe_name.c_str(), 200);
        else Sleep(20);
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

bool PipeClient::Exchange(const JsonValue& msg, std::string& reply, DWORD timeout_ms) {
    if (!io_) return false;
    std::string line = WriteJsonCompact(msg) + "\n";
    DWORD       n = 0;
    if (!PipeTransfer(pipe_, io_, nullptr, true, line.data(), static_cast<DWORD>(line.size()), &n, timeout_ms) ||
        n != line.size())
        return false;
    // Waited for, not polled: a poll's sleep was most of a request's time, and opening the overlay
    // makes several in a row.
    reply.clear();
    const ULONGLONG deadline = GetTickCount64() + timeout_ms;
    for (;;) {
        const ULONGLONG now = GetTickCount64();
        // Past the deadline it still takes what has already arrived, without waiting for more.
        const DWORD left = now < deadline ? static_cast<DWORD>(deadline - now) : 0;
        char        buf[4096];
        if (!PipeTransfer(pipe_, io_, nullptr, false, buf, sizeof(buf), &n, left) || n == 0) return false;
        const char* nl = static_cast<const char*>(std::memchr(buf, '\n', n));
        reply.append(buf, nl ? static_cast<size_t>(nl - buf) : n);
        if (nl) return true;
    }
}

bool PipeClient::Hello(DWORD timeout_ms, std::string* reject_reason) {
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

bool PipeClient::Reconnect(DWORD timeout_ms) {
    if (Connect(timeout_ms) && Hello(timeout_ms)) return true;
    Close();  // or the next request would skip the handshake and read its late reply
    return false;
}

std::optional<JsonValue> PipeClient::Request(JsonValue req, DWORD timeout_ms) {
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
