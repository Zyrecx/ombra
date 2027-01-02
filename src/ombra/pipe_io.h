// One connection to the engine's pipe (paths.h), every wait with a timeout and an optional stop signal.
// Shared by the command line (cli.cpp) and the overlay's two pipe clients (pipe_client.cpp,
// engine_events.cpp), so nothing here may need the log. pipe_io_win.cpp and
// pipe_io_linux.cpp each do it.
#pragma once

#include "ombra/util.h"

#include <chrono>
#include <cstddef>
#include <memory>
#include <string>

namespace ombra {

inline constexpr unsigned long kNoTimeLimit = ~0ul;  // as a timeout in ms: wait for as long as it takes

// Whether an engine of this instance runs: it holds its lock (Instance().instance_mutex) from its start,
// before the pipe opens, so one that is starting isn't mistaken for a missing one.
bool EngineInstanceRunning();

class Deadline {
public:
    explicit Deadline(unsigned long ms) : limited_(ms != kNoTimeLimit) {
        if (limited_) at_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    }
    unsigned long Left() const {  // in ms, rounded up; 0: it has passed
        if (!limited_) return kNoTimeLimit;
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(at_ - std::chrono::steady_clock::now()).count();
        return left > 0 ? static_cast<unsigned long>(left) : 0;
    }

private:
    bool                                  limited_;
    std::chrono::steady_clock::time_point at_;
};

// Set once, from any thread; ends the waits it is given to.
class StopSignal {
public:
    StopSignal();
    ~StopSignal();
    StopSignal(const StopSignal&) = delete;
    StopSignal& operator=(const StopSignal&) = delete;

    bool Ok() const;  // false: the system had none to give
    void Set();
    bool Wait(unsigned long timeout_ms) const;  // true once set

private:
    friend class EnginePipe;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

class EnginePipe {
public:
    enum class Opened {
        Yes,
        Absent,  // no engine listens (yet)
        Busy,    // one does, with no room for another client right now
        Failed,  // trying again won't help
    };

    EnginePipe();
    ~EnginePipe();
    EnginePipe(const EnginePipe&) = delete;
    EnginePipe& operator=(const EnginePipe&) = delete;

    Opened Open(OsError* error = nullptr);  // closes the last one first; doesn't wait
    static void WaitToRetry(Opened why);           // a moment, after Absent or Busy
    bool IsOpen() const;
    unsigned long EnginePid() const;  // the process at the other end; 0 when unknown
    void Close();

    // All of it, or false: a dropped pipe, the timeout or `stop`.
    bool Write(const std::string& data, unsigned long timeout_ms, const StopSignal* stop = nullptr);
    // What has arrived, waiting for the first of it; with no time left only what is there already.
    // 0: a dropped pipe, the timeout or `stop`.
    size_t Read(char* to, size_t size, unsigned long timeout_ms, const StopSignal* stop = nullptr);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace ombra
