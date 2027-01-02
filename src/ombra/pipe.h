// The transport for protocol.h: a named pipe, or a Unix socket on Linux (pipe_link.h).
//
// One accept thread, one worker thread per connected client, newline-delimited compact JSON
// framing (json.h's WriteJsonCompact on the way out; a line is read up to '\n' and handed to
// ParseJson on the way in). The transport owns the hello (protocol.h): it picks the surface
// (internal for ombra-ui, the public API for apps) or closes the connection with an error first,
// so a Handler never sees an unversioned, wrong-version or ungated client.
//
// THREADING: Handler is invoked on the connected client's own worker thread, never the accept
// thread and never any thread main.cpp owns (the pump, the PipelineSupervisor watchdog). This
// mirrors why BufferController's watchdog is the only thing allowed to touch
// Capture/Encoder/Pacer (see controller.h) — a Handler that needs to reach PipelineSupervisor
// must go through PipelineSupervisor's own thread-safe accessors (CurrentParams(), SetArmed(),
// etc.), the same ones DoSave already calls from a third thread. This class adds no new
// cross-thread contract by itself.
//
// SECURITY: only the creating user may connect (pipe_link.h). This pipe can trigger a save and rewrite
// output.root, so it is not a general local service open to every account on the machine.
#pragma once

#include "ombra/brand.h"
#include "ombra/events.h"
#include "ombra/json.h"
#include "ombra/paths.h"
#include "ombra/pipe_caller.h"
#include "ombra/pipe_link.h"
#include "ombra/protocol.h"
#include "ombra/wake_event.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace ombra {

// The pipe name and the single-instance lock's are paths.h's Instance().pipe_name and
// .instance_mutex: the installed names by default, per-folder names under OMBRA_HOME. ombra-ui
// reads them from there too.

// True when `exe` is the overlay beside this process's own image: the internal gate.
inline bool IsSiblingOverlay(const std::wstring& exe) { return IsSiblingImage(exe, L"" OMBRA_UI_EXE); }
// Ombra's command line: ombra.com or the engine's own program beside the engine, or this process (tests).
bool IsCommandLineClient(uint32_t pid, const std::wstring& exe);

class PipeServer {
public:
    // Called once per complete, post-hello message. Returning a JsonValue whose "type"/"ok"/"id"
    // fields are unset is fine — the transport fills in "type" and "id" from the request and
    // defaults "ok" to true if the handler didn't set it explicitly false.
    using Handler = std::function<JsonValue(const JsonValue& request, const PipeCaller& caller)>;
    // Decides whether a client may use the internal surface. The default allows this process
    // (in-process tests) and IsSiblingOverlay.
    using InternalGate = std::function<bool(uint32_t pid, const std::wstring& exe)>;

    // Without `api`, an API hello is refused with not_allowed. With `events` (outliving this), the
    // `subscribe` is the transport's on both surfaces: it pushes the hub's events down that connection.
    explicit PipeServer(Handler internal, Handler api = nullptr, InternalGate gate = nullptr,
                        EventHub* events = nullptr);
    ~PipeServer();

    PipeServer(const PipeServer&) = delete;
    PipeServer& operator=(const PipeServer&) = delete;

    // Starts the accept-loop thread. `lock`, if held, is the EngineInstanceLock the engine took before
    // anything else (a second engine must not build a whole pipeline before it finds out); Stop()
    // releases it. Without one (tests) Start() takes its own.
    //
    // Returns false if the pipe name or the lock is already taken (another PipeServer, in this process
    // or another engine, or any other process that created the pipe name first) or the setup fails;
    // either way the log already named the reason.
    bool Start(EngineInstanceLock lock = {});

    // Before Start: who counts as Ombra's own command line (default IsCommandLineClient). Tests
    // run in this process, which the default counts.
    void SetCommandLineGate(InternalGate gate) { command_line_gate_ = std::move(gate); }
    // Before Start: adds an add-on's own fields to its hello reply (its settings, the language),
    // read at its hello rather than its launch, which may be long before.
    using AddonHello = std::function<void(const PipeCaller& caller, JsonValue& resp)>;
    void SetAddonHello(AddonHello hello) { addon_hello_ = std::move(hello); }
    // Before Start: called on a client's own thread when its connection (PipeCaller::connection) has
    // ended, however it did.
    void SetConnectionEnded(std::function<void(uint64_t)> ended) { connection_ended_ = std::move(ended); }

    // Signals the accept loop and every client worker to exit, then joins them all. Safe to call
    // from any thread except a client worker thread itself (a Handler must never call Stop()).
    void Stop();

    // Serves a connection Ombra handed to an add-on it started (addon_launch.h), on a client
    // thread of its own, as the public API. `caller` is the launch record (`addon`, its scopes,
    // pid, exe, and its name as `app`): the hello's "app" is ignored, the internal surface is
    // refused, and no gate applies, because the kernel sees this process as the pipe's client,
    // which every gate would admit. Takes `pipe` either way; false (and closed) when not running
    // or when `caller.addon` is empty.
    bool ServeAddon(WakeEvent::NativeHandle pipe, PipeCaller caller);

private:
    void AcceptLoop();
    // `addon`: the launch record of a handed-over connection (ServeAddon), else null.
    void ServeClient(WakeEvent::NativeHandle pipe, const PipeCaller* addon = nullptr);
    // Runs `serve` on a new client thread Stop() joins; false (not run) once Stop() has begun.
    bool AddClientThread(std::function<void()> serve);
    // Answers the connection's first message into `resp`; the surface it opened, or nullopt
    // (refused: the connection closes after `resp`).
    std::optional<PipeSurface> Hello(const JsonValue& req, const PipeLink& link, PipeCaller& caller, JsonValue& resp);
    // Answers `subscribe`, making the connection's subscription on the first. `privileged`: it
    // hears the paths only Ombra's own may (Subscription).
    JsonValue Subscribe(const JsonValue& req, bool privileged, std::unique_ptr<Subscription>& subscription);

    Handler                  handler_;
    Handler                  api_handler_;
    InternalGate             internal_gate_;
    InternalGate             command_line_gate_ = IsCommandLineClient;
    AddonHello               addon_hello_;
    std::function<void(uint64_t)> connection_ended_;
    std::atomic<uint64_t>    last_connection_{0};
    EventHub*                events_ = nullptr;
    std::atomic<bool>        running_{false};
    std::atomic<int>         api_clients_{0};  // live API connections, capped at kMaxApiClients
    std::atomic<int>         command_line_clients_{0};  // Ombra's own command line's, kMaxCommandLineClients
    EngineInstanceLock       instance_lock_;
    std::unique_ptr<StopEvent> stop_;  // this Start()'s; every wait on a pipe includes it
    PipeListener             listener_;
    std::thread              accept_thread_;
    struct ClientThread {
        std::thread                        thread;
        std::shared_ptr<std::atomic<bool>> done;  // it has finished serving
    };
    std::mutex                client_threads_mutex_;
    std::vector<ClientThread> client_threads_;
};

}  // namespace ombra
