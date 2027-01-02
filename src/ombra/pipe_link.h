// What the pipe server (pipe.h) asks of the system: pipe_link_win.cpp, a named pipe, and
// pipe_link_linux.cpp, a Unix stream socket in the user's runtime folder. Either end is the creating
// user's alone: a request can trigger a save and rewrite output.root.
#pragma once

#include "ombra/wake_event.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>

namespace ombra {

// The one engine of this instance (Instance().instance_mutex), also within one process. It ends with
// its holder. Release it on the thread that took it.
class EngineInstanceLock {
public:
    EngineInstanceLock() = default;
    ~EngineInstanceLock() { Release(); }
    EngineInstanceLock(EngineInstanceLock&& o) noexcept : handle_(std::exchange(o.handle_, WakeEvent::kNoHandle)) {}
    EngineInstanceLock& operator=(EngineInstanceLock&& o) noexcept {
        if (this != &o) {
            Release();
            handle_ = std::exchange(o.handle_, WakeEvent::kNoHandle);
        }
        return *this;
    }

    // Not held when another has it; the log says so.
    static EngineInstanceLock Acquire();
    explicit operator bool() const { return handle_ != WakeEvent::kNoHandle; }
    void Release();

private:
    WakeEvent::NativeHandle handle_ = WakeEvent::kNoHandle;
};

// One client's connection, for the thread that serves it. Every wait also ends once `stop` is set.
class PipeLink {
public:
    PipeLink(WakeEvent::NativeHandle connection, const StopEvent& stop);  // owns `connection`
    // Closing is the disconnect; what was written stays readable until the client closes its end.
    ~PipeLink();
    PipeLink(const PipeLink&)            = delete;
    PipeLink& operator=(const PipeLink&) = delete;

    static void Close(WakeEvent::NativeHandle connection);  // one that never got a PipeLink

    // What has arrived, at least a byte; 0 once the client has gone, or after `timeout_ms`. Each time
    // `wake` (may be null) is set meanwhile it runs `on_wake`, which may Write; false from it ends the read.
    size_t Read(char* to, size_t size, unsigned long timeout_ms, WakeEvent* wake, const std::function<bool()>& on_wake);
    // All of it. `timeout_ms` is how long the client may go without reading any; on Windows, how long it
    // may take to read all of it.
    bool Write(const std::string& data, unsigned long timeout_ms = WakeEvent::kForever);

    // The program at the other end as the kernel knows it; empty when it can't be asked. It tells programs
    // apart but doesn't keep out one of the same user that means to pass for another.
    std::wstring ClientImage(uint32_t& pid) const;

private:
    struct Io;
    WakeEvent::NativeHandle connection_;
    const StopEvent&        stop_;
    std::unique_ptr<Io>     io_;
};

// Takes clients at Instance().pipe_name. Opened only under the EngineInstanceLock.
class PipeListener {
public:
    PipeListener() = default;
    ~PipeListener() { Close(); }
    PipeListener(const PipeListener&)            = delete;
    PipeListener& operator=(const PipeListener&) = delete;

    bool Open();  // false: the name can't be had, and the log says why
    // The next client's connection; kNoHandle once `stop` is set or no more can come.
    WakeEvent::NativeHandle Accept(const StopEvent& stop);
    void                    Close();

private:
    WakeEvent::NativeHandle handle_ = WakeEvent::kNoHandle;
};

// True when `exe` is the file `name` beside this process's own image, under any spelling.
bool IsSiblingImage(const std::wstring& exe, const wchar_t* name);

}  // namespace ombra
