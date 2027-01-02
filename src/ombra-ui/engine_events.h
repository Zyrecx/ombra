// The overlay's live view of the engine: a pipe connection of its own that subscribes to the
// engine's events (protocol.h "subscribe") and waits, instead of asking get_status on a timer.
//
// One worker thread, parked in a read beside a stop signal: nothing runs between
// events. It gives each event to a function that posts it to the UI thread; the
// overlay then asks get_status once (events say what changed, status says what is). A dropped
// connection (the engine exiting or restarting itself, or this side falling 64 events behind)
// posts kLost and reconnects once a second; each (re)connect subscribes first, then posts
// kConnected, so nothing raised in between goes unseen.
#pragma once

#include "ombra-ui/engine_event.h"
#include "ombra/pipe_io.h"

#include <functional>
#include <memory>
#include <string>
#include <thread>

namespace ombra_ui {

using ombra::Deadline;
using ombra::EnginePipe;
using ombra::kNoTimeLimit;
using ombra::StopSignal;

class EngineEvents {
public:
    EngineEvents() = default;
    ~EngineEvents() { Stop(); }
    EngineEvents(const EngineEvents&) = delete;
    EngineEvents& operator=(const EngineEvents&) = delete;

    // Called on the worker, so it only posts. What it posts to must outlive the next Stop().
    using Post = std::function<void(EngineEvent)>;
    void Start(Post post);  // a no-op while the worker runs
    // Signals the worker and joins it; returns within one I/O cancel, whatever the engine does.
    void Stop();
    bool Running() const { return worker_.joinable(); }

    // What an event line's name posts; false for names the overlay doesn't act on.
    static bool Classify(const std::string& name, EngineEvent& out);

private:
    void Run(const Post& post, const StopSignal& stop);

    std::thread                 worker_;
    std::unique_ptr<StopSignal> stop_;
};

}  // namespace ombra_ui
