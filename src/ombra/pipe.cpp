#include "ombra/pipe.h"
#include "ombra/addon_manifest.h"
#include "ombra/app_name.h"
#include "ombra/brand.h"

#include "ombra/log.h"
#include "ombra/protocol.h"
#include "ombra/util.h"
#include "ombra/version.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <utility>

namespace ombra {

namespace {

using Clock = std::chrono::steady_clock;

// A request is a small JSON line. A client that never sends a newline is dropped here rather than
// growing the engine's memory until an allocation fails on a worker thread.
constexpr size_t kMaxMessageBytes = 16 * 1024 * 1024;
// A subscriber whose pipe stays full this long has stopped reading: it's dropped, never waited on.
constexpr unsigned long kEventWriteTimeoutMs = 5000;

// Reads one newline-delimited message, using `pending` to carry bytes already read off the pipe
// that belong to the *next* message. A byte-mode pipe makes no promise that one write on the
// client end is one read here — two small messages written in a single call commonly arrive
// together — so `pending` must live with the connection (ServeClient's loop), not this call, or
// everything after the first '\n' in a chunk is silently lost. Returns false on disconnect, error,
// or stop.
// `deadline` (none: it may take forever) bounds the whole line. `wake`/`on_wake` as PipeLink::Read's.
bool ReadLine(PipeLink& link, std::string& pending, std::string& out, size_t max_bytes,
              std::optional<Clock::time_point> deadline, WakeEvent* wake, const std::function<bool()>& on_wake) {
    size_t searched = 0;  // only new bytes: rescanning all of `pending` per read is quadratic
    for (;;) {
        const size_t nl  = pending.find('\n', searched);
        const size_t len = nl == std::string::npos ? pending.size() : nl;
        if (len > max_bytes) {
            Log::Warn("pipe: dropping a client whose message passed %zu bytes", max_bytes);
            return false;
        }
        if (nl != std::string::npos) {
            out = pending.substr(0, nl);
            pending.erase(0, nl + 1);
            return true;
        }
        searched = pending.size();
        char  buf[256];
        unsigned long timeout = WakeEvent::kForever;
        if (deadline) {
            const auto left = std::chrono::ceil<std::chrono::milliseconds>(*deadline - Clock::now()).count();
            if (left <= 0) return false;
            timeout = static_cast<unsigned long>(left);
        }
        const size_t n = link.Read(buf, sizeof(buf), timeout, wake, on_wake);
        if (n == 0) return false;
        pending.append(buf, n);
    }
}

JsonValue ErrorReply(const std::string& type, const char* code, const std::string& message) {
    JsonValue resp = JsonValue::MakeObject();
    resp.Set("type", JsonValue::MakeStr(type));
    resp.Set("ok", JsonValue::MakeBool(false));
    resp.Set("error", JsonValue::MakeStr(code));
    resp.Set("message", JsonValue::MakeStr(message));
    return resp;
}

// Why an add-on may not send API request `type` with the scopes the user approved, or null when it
// may. A list of what add-ons may do, so a command added to the API stays closed to them until it
// is given a scope here.
const char* AddonRefusal(const std::string& type, AddonScopes scopes) {
    if (type == "status" || type == "subscribe")
        return HasScope(scopes, AddonScope::kObserve) ? nullptr : "this add-on wasn't allowed to observe Ombra";
    if (type == "clip" || type == "clip_release" || type == "marker")
        return HasScope(scopes, AddonScope::kClips) ? nullptr : "this add-on wasn't allowed to save clips or mark moments";
    if (type == "clip_read")
        return HasScope(scopes, AddonScope::kClipRead) ? nullptr : "this add-on wasn't allowed to read the clip";
    if (type == "clip_write" || type == "clip_write_finish")
        return HasScope(scopes, AddonScope::kClipWrite) ? nullptr : "this add-on wasn't allowed to write a clip";
    if (type == "frame_pass")  // reads the clip and writes one
        return HasScope(scopes, AddonScope::kClipRead) && HasScope(scopes, AddonScope::kClipWrite)
                   ? nullptr
                   : "this add-on wasn't allowed to read the clip and write one";
    if (type == "progress")
        return HasScope(scopes, AddonScope::kProgress) ? nullptr : "this add-on wasn't allowed to show progress";
    if (type == "cs2_data")
        return HasScope(scopes, AddonScope::kCs2Data) ? nullptr : "this add-on wasn't allowed to read Counter-Strike 2's match data";
    if (type == "numbers")
        return HasScope(scopes, AddonScope::kPerformance) ? nullptr : "this add-on wasn't allowed to read performance numbers";
    if (type == "panel" || type == "picture")
        return HasScope(scopes, AddonScope::kPanels) ? nullptr : "this add-on wasn't allowed to show panels over the game";
    if (type == "log") return nullptr;  // every add-on: its lines are bounded and named after it
    if (type == "fail") return nullptr;  // every add-on: one bounded sentence, shown under its name
    return "add-ons can't do that yet";
}

std::string StringField(const JsonValue& obj, const char* key) {
    const JsonValue* v = obj.Find(key);
    return (v && v->type == JsonValue::Type::String) ? v->str : std::string{};
}

}  // namespace

bool IsCommandLineClient(uint32_t pid, const std::wstring& exe) {
#ifdef OMBRA_CLI_EXE
    if (IsSiblingImage(exe, L"" OMBRA_CLI_EXE)) return true;
#endif
    return pid == OwnProcessId() || IsSiblingImage(exe, L"" OMBRA_ENGINE_EXE);
}

PipeServer::PipeServer(Handler internal, Handler api, InternalGate gate, EventHub* events)
    : handler_(std::move(internal)),
      api_handler_(std::move(api)),
      internal_gate_(gate ? std::move(gate) : InternalGate([](uint32_t pid, const std::wstring& exe) {
          return pid == OwnProcessId() || IsSiblingOverlay(exe);
      })),
      events_(events) {}

PipeServer::~PipeServer() { Stop(); }

bool PipeServer::Start(EngineInstanceLock lock) {
    if (running_.load()) return true;  // already started
    stop_ = std::make_unique<StopEvent>();
    if (!stop_->Valid()) {
        Log::Error("pipe: no event to stop it by");
        return false;
    }
    instance_lock_ = lock ? std::move(lock) : EngineInstanceLock::Acquire();
    // Opened here rather than on the accept thread so a squatted name fails Start() instead of
    // leaving an engine that nobody can reach.
    if (!instance_lock_ || !listener_.Open()) {
        instance_lock_.Release();
        return false;
    }
    // Only now: from here ServeAddon, on another thread, may add clients, which use stop_ and which
    // only a started server's Stop() joins.
    running_.store(true);
    accept_thread_ = std::thread([this] { AcceptLoop(); });
    return true;
}

void PipeServer::Stop() {
    if (!running_.exchange(false)) return;

    // Every wait on a pipe includes stop_, so this wakes the accept loop and every client worker
    // wherever they are; one set before a wait starts is still seen.
    stop_->Set();
    // The accept thread first: once it's gone, nothing adds to client_threads_.
    if (accept_thread_.joinable()) accept_thread_.join();
    {
        std::lock_guard<std::mutex> lock(client_threads_mutex_);
        for (ClientThread& t : client_threads_) t.thread.join();
        client_threads_.clear();
    }
    // The name before the lock: the next engine makes it again as soon as it has the lock.
    listener_.Close();
    instance_lock_.Release();
}

void PipeServer::AcceptLoop() {
    Log::SetThreadName("pipe-accept");
    for (;;) {
        const WakeEvent::NativeHandle pipe = listener_.Accept(*stop_);
        if (pipe == WakeEvent::kNoHandle) break;
        if (!AddClientThread([this, pipe] { ServeClient(pipe); })) PipeLink::Close(pipe);
    }
}

bool PipeServer::AddClientThread(std::function<void()> serve) {
    std::lock_guard<std::mutex> lock(client_threads_mutex_);
    // Stop() clears running_ before it takes this mutex to join: a thread added after that would
    // never be joined.
    if (!running_.load()) return false;
    // Reap threads for clients that have already disconnected before adding a new one, or an
    // always-resident engine accumulates one dead thread per past connection.
    std::erase_if(client_threads_, [](ClientThread& t) {
        if (!t.done->load()) return false;
        t.thread.join();
        return true;
    });
    auto done = std::make_shared<std::atomic<bool>>(false);
    client_threads_.push_back({std::thread([serve = std::move(serve), done] {
                                   Log::SetThreadName("pipe-client");
                                   serve();
                                   done->store(true);
                               }),
                               done});
    return true;
}

bool PipeServer::ServeAddon(WakeEvent::NativeHandle pipe, PipeCaller caller) {
    caller.command_line = false;
    // Hello tells an add-on by its id: without one it would be gated as this process, which the
    // command-line gate admits.
    if (caller.addon.empty() || !AddClientThread([this, pipe, caller = std::move(caller)] { ServeClient(pipe, &caller); })) {
        PipeLink::Close(pipe);
        return false;
    }
    return true;
}

std::optional<PipeSurface> PipeServer::Hello(const JsonValue& req, const PipeLink& link, PipeCaller& caller,
                                             JsonValue& resp) {
    resp = JsonValue::MakeObject();
    resp.Set("type", JsonValue::MakeStr("hello"));
    auto refuse = [&](const char* code, const std::string& message) {
        resp = ErrorReply("hello", code, message);
        return std::nullopt;
    };
    // A whole number, or -1 when the field is missing or anything else.
    auto version_of = [&](const char* key) {
        const JsonValue* v = req.Find(key);
        if (!v || v->type != JsonValue::Type::Number || !(v->num >= 0 && v->num <= 1e6) ||
            v->num != static_cast<double>(static_cast<int>(v->num)))
            return -1;
        return static_cast<int>(v->num);
    };
    if (StringField(req, "type") != "hello")
        return refuse("bad_request", "the first message must be {\"type\":\"hello\",\"api\":" +
                                         std::to_string(kApiVersionMax) + ",\"app\":\"...\"}");

    // A handed-over connection's client is this process as far as the kernel knows: its pid, exe
    // and name come from the launch record instead.
    const bool addon = !caller.addon.empty();
    if (!addon) caller.exe = link.ClientImage(caller.pid);

    if (req.Find("api")) {
        const int api = version_of("api");
        if (api < kApiVersionMin || api > kApiVersionMax) {
            refuse("unsupported_version", "this Ombra speaks API versions " +
                                              std::to_string(kApiVersionMin) + " to " +
                                              std::to_string(kApiVersionMax));
            resp.Set("min", JsonValue::MakeNum(kApiVersionMin));
            resp.Set("max", JsonValue::MakeNum(kApiVersionMax));
            return std::nullopt;
        }
        const JsonValue* id = req.Find("id");
        if (!id || (id->type != JsonValue::Type::Number && id->type != JsonValue::Type::String))
            return refuse("bad_request", "every request needs an \"id\" (number or string)");
        if (!api_handler_) return refuse("not_allowed", "this engine takes no API connections");
        if (addon) {
            Log::Info("pipe: add-on %s connected (pid %u)", caller.addon.c_str(), caller.pid);
            resp.Set("ok", JsonValue::MakeBool(true));
            resp.Set("api", JsonValue::MakeNum(api));
            resp.Set("engine", JsonValue::MakeStr(AppVersion()));
            if (caller.addon_run.type != JsonValue::Type::Null) resp.Set("run", caller.addon_run);
            if (addon_hello_) addon_hello_(caller, resp);
            return PipeSurface::kApi;
        }
        caller.app = StringField(req, "app");
        if (!ValidAppName(caller.app))
            return refuse("bad_request", "\"app\" must name the caller: 1-64 bytes of UTF-8 with something "
                                          "visible, no spaces at the ends, control or format characters");
        // The user's own scripts (a few `ombra watch`es, say) have places of their own: apps
        // holding every one can't lock the command line out, nor it them.
        caller.command_line = command_line_gate_(caller.pid, caller.exe);
        std::atomic<int>& count = caller.command_line ? command_line_clients_ : api_clients_;
        const int cap = caller.command_line ? kMaxCommandLineClients : kMaxApiClients;
        if (count.fetch_add(1) >= cap) {
            count.fetch_sub(1);
            Log::Warn("pipe: refused app \"%s\": %d %s connections already open", caller.app.c_str(), cap,
                      caller.command_line ? "command line" : "app");
            return refuse("too_many_connections", "too many apps are connected to Ombra");
        }
        Log::Info("pipe: app \"%s\" connected (pid %u, %ls%ls)", caller.app.c_str(), caller.pid,
                  caller.exe.empty() ? L"image unknown" : caller.exe.c_str(),
                  caller.command_line ? L", command line" : L"");
        resp.Set("ok", JsonValue::MakeBool(true));
        resp.Set("api", JsonValue::MakeNum(api));
        resp.Set("engine", JsonValue::MakeStr(AppVersion()));
        return PipeSurface::kApi;
    }

    if (req.Find("v")) {
        if (addon) return refuse("not_allowed", "the internal protocol is only for ombra-ui; add-ons say hello with \"api\"");
        if (!internal_gate_(caller.pid, caller.exe)) {
            Log::Warn("pipe: refused the internal protocol to pid %u (%ls)", caller.pid,
                      caller.exe.empty() ? L"image unknown" : caller.exe.c_str());
            return refuse("not_allowed", "the internal protocol is only for ombra-ui; apps say hello with \"api\"");
        }
        if (version_of("v") != kProtocolVersion)
            return refuse("unsupported_version",
                          "expected internal protocol version " + std::to_string(kProtocolVersion));
        resp.Set("ok", JsonValue::MakeBool(true));
        resp.Set("v", JsonValue::MakeNum(kProtocolVersion));
        return PipeSurface::kInternal;
    }
    return refuse("bad_request", "hello needs \"api\" (the API version the client speaks)");
}

JsonValue PipeServer::Subscribe(const JsonValue& req, bool privileged,
                                 std::unique_ptr<Subscription>& subscription) {
    std::vector<std::string> names;
    if (const JsonValue* list = req.Find("events")) {
        if (list->type != JsonValue::Type::Array)
            return ErrorReply("subscribe", "bad_request", "\"events\" must be a list of event names");
        for (const JsonValue& name : list->arr) {
            if (name.type != JsonValue::Type::String)
                return ErrorReply("subscribe", "bad_request", "\"events\" must be a list of event names");
            names.push_back(name.str);
        }
    } else {
        names.assign(std::begin(kEventNames), std::end(kEventNames));
    }
    // The paths of the user's clips are Ombra's own (command line, overlay) to see until consent exists.
    if (!subscription) subscription = std::make_unique<Subscription>(*events_, privileged);
    JsonValue taken = JsonValue::MakeArray();
    for (std::string& name : subscription->Set(names)) taken.arr.push_back(JsonValue::MakeStr(std::move(name)));
    JsonValue resp = JsonValue::MakeObject();
    resp.Set("events", std::move(taken));
    return resp;
}

void PipeServer::ServeClient(WakeEvent::NativeHandle pipe, const PipeCaller* addon) {
    PipeLink link(pipe, *stop_);  // closes the connection, last of all
    // The hello is the transport's job (protocol.h), not the Handler's: it picks the surface, and
    // nothing reaches a Handler before it.
    std::optional<PipeSurface> surface;
    PipeCaller  caller = addon ? *addon : PipeCaller{};
    caller.connection = last_connection_.fetch_add(1) + 1;
    std::string pending;  // bytes read off the pipe past the last message's '\n' — see ReadLine
    auto write = [&](const JsonValue& resp) { return link.Write(WriteJsonCompact(resp) + "\n"); };
    // Made by the first `subscribe`; its lines go out while the next request is awaited.
    std::unique_ptr<Subscription> subscription;
    const std::function<bool()> send_events = [&] {
        std::vector<std::string> lines;
        const bool kept = subscription->Take(lines);
        std::string data;
        for (const std::string& line : lines) data += line + "\n";
        const bool wrote = data.empty() || link.Write(data, kEventWriteTimeoutMs);
        subscription->Sent(lines.size());
        if (!kept || !wrote)
            Log::Warn("pipe: app \"%s\" stopped reading its events; disconnecting", caller.app.c_str());
        return kept && wrote;
    };

    while (running_.load()) {
        const size_t max_bytes =
            surface == PipeSurface::kInternal ? kMaxMessageBytes : kMaxApiMessageBytes;
        std::string line;
        // A client that never says hello would hold this thread and its pipe instance forever.
        std::optional<Clock::time_point> deadline;
        if (!surface && !caller.addon_dev) deadline = Clock::now() + std::chrono::milliseconds(kHelloTimeoutMs);
        if (!ReadLine(link, pending, line, max_bytes, deadline, subscription && surface ? &subscription->Wake() : nullptr,
                      send_events))
            break;
        if (line.empty()) continue;

        JsonValue request;
        try {
            request = ParseJson(line);
        } catch (const std::string& err) {
            write(ErrorReply("error", "bad_message", "malformed JSON: " + err));
            break;  // framing is now suspect for this connection — close rather than guess
        }
        if (request.type != JsonValue::Type::Object) {
            write(ErrorReply("error", "bad_message", "a message must be a JSON object"));
            break;
        }

        const std::string type     = StringField(request, "type");
        const JsonValue*  id_field = request.Find("id");
        const bool        valid_id = id_field && (id_field->type == JsonValue::Type::Number ||
                                                  id_field->type == JsonValue::Type::String);
        auto reply = [&](JsonValue resp) {
            if (!resp.Find("type")) resp.Set("type", JsonValue::MakeStr(type));
            if (!resp.Find("ok")) resp.Set("ok", JsonValue::MakeBool(true));
            if (id_field) resp.Set("id", *id_field);
            return write(resp);
        };

        if (!surface) {
            JsonValue resp;
            // An add-on hears its own events (its settings) subscribed or not, from before its
            // hello reply is built: a change saved meanwhile follows the reply.
            if (addon && events_ && !subscription)
                subscription = std::make_unique<Subscription>(*events_, false, caller.addon);
            surface = Hello(request, link, caller, resp);
            if (!reply(std::move(resp)) || !surface) break;
            continue;
        }

        if (*surface == PipeSurface::kInternal) {
            // The overlay hears events as apps do, paths included: it is Ombra's own.
            if (!reply(type == "subscribe" && events_ ? Subscribe(request, true, subscription) : handler_(request, caller)))
                break;
            continue;
        }
        if (!valid_id) {
            if (!reply(ErrorReply(type, "bad_request", "every request needs an \"id\" (number or string)")))
                break;
            continue;
        }
        if (type.empty() || type == "hello") {
            if (!reply(ErrorReply(type, "bad_request", type.empty() ? "missing \"type\"" : "already said hello")))
                break;
            continue;
        }
        if (addon) {
            if (const char* refusal = AddonRefusal(type, caller.addon_scopes)) {
                if (!reply(ErrorReply(type, "not_allowed", refusal))) break;
                continue;
            }
        }
        if (type == "subscribe" && events_) {
            if (!reply(Subscribe(request, caller.command_line, subscription))) break;
            continue;
        }
        if (!reply(api_handler_(request, caller))) break;
    }
    subscription.reset();  // before the pipe closes: the hub stops queueing for it
    if (connection_ended_) connection_ended_(caller.connection);
    // Add-ons take no app place: Ombra starts them, so the add-on host bounds how many there are.
    if (surface == PipeSurface::kApi && !addon)
        (caller.command_line ? command_line_clients_ : api_clients_).fetch_sub(1);
}

}  // namespace ombra
