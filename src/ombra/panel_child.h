// The process that draws the on-screen panels, with the pipe it reads: the system's half of PanelProcess.
#pragma once

#include "ombra/wake_event.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace ombra {

// One thread's. Its end closes the pipe, and ends the process if it still runs.
class PanelChild {
public:
    using Handle = WakeEvent::NativeHandle;
    // Starts the process with `feed` (inheritable, and still the caller's) as the pipe it reads. Its
    // process handle, the caller's to close, or null (-1).
    using Launch = std::function<Handle(Handle feed)>;

    virtual ~PanelChild() = default;
    // Writes `line`, or gives up on it (the pipe is no use then): not read within `unread_ms`, `stop`
    // was set, or the process ended.
    virtual bool Send(const std::string& line, const StopEvent& stop, uint32_t unread_ms) = 0;
    // Closes the pipe, and waits up to `ms` for the process to end by itself.
    virtual void Finish(uint32_t ms) = 0;
    virtual Handle Process() const = 0;
};
// Null when it can't; the log says why.
std::unique_ptr<PanelChild> StartPanelChild(const PanelChild::Launch& launch);

// Waits for the first of these, `child` (may be null) ending by itself included; kForever: no limit.
// True when `child` ended.
bool WaitForPanelChild(const StopEvent& stop, WakeEvent& wake, const PanelChild* child, uint32_t ms);

}  // namespace ombra
