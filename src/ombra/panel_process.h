// Runs the process that draws the on-screen panels (ombra-ui --panels) while there are any to show
// and a few seconds more, and tells it what they are (panel_feed.h).
#pragma once

#include "ombra/panel_feed.h"
#include "ombra/wake_event.h"

#include <windows.h>

#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace ombra {

class PanelProcess {
public:
    // Starts it with `feed` (inheritable, and still the caller's) as the pipe it reads. Its process
    // handle, the caller's to close, or null.
    using Launch = std::function<HANDLE(HANDLE feed)>;
    // Finishes a feed just before it is sent (the user's settings). Under no lock.
    using Prepare = std::function<void(PanelFeed& feed)>;
    struct Times {
        DWORD between_lines_ms = 100;    // at least, from one line to the next; the last is always sent
        DWORD unread_ms        = 5000;   // a line it doesn't take by then: it hangs
        DWORD linger_ms        = 5000;   // it stays after the last panel, for the next one
        DWORD ending_ms        = 1000;   // to end by itself once its pipe is closed
        DWORD relaunch_ms      = 5000;   // after it failed; doubled each time in a row, up to a minute
        DWORD lasted_ms        = 60000;  // up this long, a failure is the first again
    };

    PanelProcess(Launch launch, Prepare prepare, Times times);
    PanelProcess(Launch launch, Prepare prepare) : PanelProcess(std::move(launch), std::move(prepare), Times()) {}
    ~PanelProcess() { Stop(); }
    PanelProcess(const PanelProcess&) = delete;
    PanelProcess& operator=(const PanelProcess&) = delete;

    // What is to be on screen from now on; nullopt: nothing. Only stores it: a thread of its
    // own, made by the first feed, does the rest.
    void Show(std::optional<PanelFeed> feed);
    // Prepares and sends what is up again: the user's settings changed.
    void Refresh();
    // Ends the process and the thread, and waits for both: ending_ms at most, then it is terminated.
    void Stop();

private:
    void Run();
    bool Start();
    bool Send(const std::string& line);
    // Closes the pipe; `wait`: it may end by itself first.
    void End(bool wait);
    void Failed();

    const Launch  launch_;
    const Prepare prepare_;
    const Times   times_;

    std::mutex               mutex_;
    std::optional<PanelFeed> feed_;  // under mutex_
    bool                     fresh_   = false;  // feed_ changed since the thread took it; same mutex
    bool                     stopped_ = false;  // same mutex
    std::thread              thread_;
    std::optional<WakeEvent> wake_;  // both made with the thread
    std::optional<StopEvent> stop_;

    // The thread's own.
    HANDLE    process_ = nullptr;
    HANDLE    pipe_    = nullptr;
    ULONGLONG started_at_  = 0;
    ULONGLONG relaunch_at_ = 0;
    ULONGLONG end_at_      = 0;  // while nothing is to be shown
    DWORD     failures_    = 0;  // in a row
};

}  // namespace ombra
