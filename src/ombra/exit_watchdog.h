// Turns a hung engine exit into a crash report. Once the message pump has ended, teardown names
// each step it starts (Step); a step that runs longer than the limit calls on_hung with its name,
// which in the engine is crash::Fatal: a minidump of every thread (the stuck one's stack is the
// answer), then the process ends. Without it a hung exit left a half-stopped engine running for
// hours, holding the instance lock against a self-restart and the files against an update.
//
// Steps that may rightly take long (finishing clips, a save writing its file) pass nullptr: no
// limit until the next named step.
#pragma once

#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

namespace ombra {

class ExitWatchdog {
public:
    ExitWatchdog(unsigned long step_limit_ms, std::function<void(const char* step)> on_hung);
    // Joins the thread. The engine never destroys its watchdog: it keeps watching through the
    // destructors after RunEngine returns, and the process exit ends it.
    ~ExitWatchdog();
    ExitWatchdog(const ExitWatchdog&)            = delete;
    ExitWatchdog& operator=(const ExitWatchdog&) = delete;

    // `step`: a string literal, or nullptr for no limit. Restarts the step's clock.
    void Step(const char* step);

private:
    struct State;
    std::shared_ptr<State> state_;
    std::thread            thread_;
};

}  // namespace ombra
