#include "ombra-ui/engine_events.h"

#include "ombra/json.h"
#include "ombra/log.h"
#include "ombra/protocol.h"

#include <optional>
#include <utility>

namespace ombra_ui {

using ombra::JsonValue;

namespace {

constexpr unsigned long kReplyTimeoutMs = 3000;
constexpr unsigned long kRetryMs = 1000;
constexpr size_t kMaxLineBytes = 64 * 1024;  // an event line is a few hundred bytes

// What the overlay hears: the switch, footage, recordings, games and the encoder's preset. clip_saved
// is left out: no screen shows anything it would change while the overlay is open.
constexpr const char* kSubscribed[] = {"replay", "buffering", "game_start", "game_end",
                                       "recording_started", "recording_stopped", "encoder"};

// One connection whose every wait also ends on `stop`.
class Connection {
public:
    explicit Connection(const StopSignal& stop) : stop_(stop) {}

    bool Open() { return pipe_.Open() == EnginePipe::Opened::Yes; }

    bool Send(const JsonValue& msg) { return pipe_.Write(ombra::WriteJsonCompact(msg) + "\n", kReplyTimeoutMs, &stop_); }

    // The next line, waiting up to `timeout_ms` (kNoTimeLimit: until it comes, the pipe drops or stop).
    std::optional<JsonValue> Read(unsigned long timeout_ms) {
        const Deadline deadline(timeout_ms);
        for (;;) {
            // Events come in batches: whatever follows the first line stays for the next Read.
            if (const size_t nl = buffer_.find('\n'); nl != std::string::npos) {
                const std::string text = buffer_.substr(0, nl);
                buffer_.erase(0, nl + 1);
                if (text.empty()) continue;
                try {
                    return ombra::ParseJson(text);
                } catch (const std::string& err) {
                    ombra::Log::Warn("engine_events: unreadable line: %s", err.c_str());
                    return std::nullopt;  // framing is suspect: reconnect
                }
            }
            if (buffer_.size() > kMaxLineBytes) return std::nullopt;
            const unsigned long left = deadline.Left();
            if (left == 0) return std::nullopt;
            char         chunk[4096];
            const size_t n = pipe_.Read(chunk, sizeof(chunk), left, &stop_);
            if (n == 0) return std::nullopt;
            buffer_.append(chunk, n);
        }
    }

private:
    const StopSignal& stop_;
    EnginePipe        pipe_;
    std::string       buffer_;
};

bool IsOk(const std::optional<JsonValue>& reply) {
    const JsonValue* ok = reply ? reply->Find("ok") : nullptr;
    return ok && ok->type == JsonValue::Type::Bool && ok->b;
}

JsonValue Message(const char* type, int id) {
    JsonValue m = JsonValue::MakeObject();
    m.Set("type", JsonValue::MakeStr(type));
    m.Set("id", JsonValue::MakeNum(id));
    return m;
}

}  // namespace

bool EngineEvents::Classify(const std::string& name, EngineEvent& out) {
    if (name == "replay") out = EngineEvent::kReplay;
    else if (name == "buffering") out = EngineEvent::kBuffering;
    else if (name == "recording_started" || name == "recording_stopped") out = EngineEvent::kRecording;
    else if (name == "game_start" || name == "game_end") out = EngineEvent::kGame;
    else if (name == "encoder") out = EngineEvent::kEncoder;
    else return false;
    return true;
}

void EngineEvents::Start(Post post) {
    if (worker_.joinable()) return;
    stop_ = std::make_unique<StopSignal>();
    if (!stop_->Ok()) return;
    worker_ = std::thread([this, post = std::move(post)] { Run(post, *stop_); });
}

void EngineEvents::Stop() {
    if (!worker_.joinable()) return;
    stop_->Set();
    worker_.join();
}

void EngineEvents::Run(const Post& post, const StopSignal& stop) {
    ombra::Log::SetThreadName("engine-events");
    bool was_connected = false;
    for (;;) {
        bool subscribed = false;
        {
            Connection c(stop);
            if (c.Open()) {
                JsonValue hello = Message("hello", 1);
                hello.Set("v", JsonValue::MakeNum(ombra::kProtocolVersion));
                JsonValue sub = Message("subscribe", 2);
                JsonValue names = JsonValue::MakeArray();
                for (const char* n : kSubscribed) names.arr.push_back(JsonValue::MakeStr(n));
                sub.Set("events", std::move(names));
                // Nothing is subscribed before its reply, so the reply is the next line.
                subscribed = c.Send(hello) && IsOk(c.Read(kReplyTimeoutMs)) && c.Send(sub) &&
                             IsOk(c.Read(kReplyTimeoutMs));
            }
            if (subscribed) {
                was_connected = true;
                post(EngineEvent::kConnected);
                while (const std::optional<JsonValue> line = c.Read(kNoTimeLimit)) {
                    const JsonValue* type = line->Find("type");
                    const JsonValue* name = line->Find("event");
                    EngineEvent e;
                    if (type && type->type == JsonValue::Type::String && type->str == "event" && name &&
                        name->type == JsonValue::Type::String && Classify(name->str, e))
                        post(e);
                }
            }
        }
        if (stop.Wait(0)) return;
        // Said once per drop, not on every failed retry while the engine stays away.
        if (was_connected) {
            post(EngineEvent::kLost);
            was_connected = false;
        }
        if (stop.Wait(kRetryMs)) return;
    }
}

}  // namespace ombra_ui
