// Other processes: whether one still runs, and a call when it ends.
#pragma once

#include "ombra/wake_event.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace ombra {

// Calls back once, on a thread the caller doesn't own, when a process ends.
//
// The callback may destroy its own watch, and may still be running when the destructor is called
// from another thread: that waits for it, so not under a lock it takes.
class ProcessWatch {
public:
    using NativeHandle = WakeEvent::NativeHandle;

    // Null when the system can't make one.
    static std::unique_ptr<ProcessWatch> Create(std::function<void()> on_exit);
    ~ProcessWatch();
    ProcessWatch(const ProcessWatch&)            = delete;
    ProcessWatch& operator=(const ProcessWatch&) = delete;

    // Once. `process` stays the caller's, and open until this is gone. Calls back also when it has ended already.
    void Start(NativeHandle process);

private:
    struct Impl;
    explicit ProcessWatch(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

// A process somebody else started, kept open so that its id stays its own.
class WatchedProcess {
public:
    enum class Opened {
        kYes,
        kAnother,  // process `pid` runs something else than `exe`
        kRefused,  // it can't be waited on (a protected game), or is gone: ProcessRuns tells
    };
    // `on_exit` as ProcessWatch's. `out` is set on kYes only.
    static Opened Open(uint32_t pid, const std::wstring& exe, std::function<void()> on_exit,
                       std::unique_ptr<WatchedProcess>& out);
    ~WatchedProcess();  // as ProcessWatch's
    WatchedProcess(const WatchedProcess&)            = delete;
    WatchedProcess& operator=(const WatchedProcess&) = delete;

    bool Running() const;

private:
    WatchedProcess(WakeEvent::NativeHandle process, std::unique_ptr<ProcessWatch> watch);
    const WakeEvent::NativeHandle process_;
    std::unique_ptr<ProcessWatch> watch_;
};

// Whether process `pid` still runs `exe`. Asks for no more than a look, which a protected game allows too.
bool ProcessRuns(uint32_t pid, const std::wstring& exe);

// When process `pid`, which must still run `exe`, started: 100 ns steps since 1601,
// as in a FILETIME; 0 when that can't be told. On Linux by the clock as it is now: setting the clock moves it.
uint64_t ProcessStartTime(uint32_t pid, const std::wstring& exe);

// The exit code of a process that ended; 1 when it can't be read. On Linux only that of a program this one started and
// hasn't collected yet, and 128 and the signal's number for one that a signal ended.
uint32_t ProcessExitCode(WakeEvent::NativeHandle process);

}  // namespace ombra
