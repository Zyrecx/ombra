// The `ombra.exe export` behind an add-on's frame pass: it writes the run's clip again, and each picture
// goes through the add-on on the way (frame_pass.h is that process's side).
#pragma once

#include "ombra/wake_event.h"

#include <cstdint>
#include <memory>
#include <string>

namespace ombra {

class FramePassExport {
public:
    struct Ask {
        std::string  id;           // the add-on's, for the log
        std::wstring exe;          // ombra.exe
        std::wstring clip;
        std::wstring out;          // the path of the file `writer` writes
        double       end_s = 0;    // where in `clip` to stop
        uint32_t     fps   = 0;    // the rate the add-on hands pictures back at
        bool         patient = false;  // a developer's add-on may sit at a breakpoint
    };
    // `writer` is closed either way; `addon`, the add-on's process with PROCESS_DUP_HANDLE, stays the
    // caller's. `connection`: the add-on's end, as the number it uses. Null with `error` set (one
    // sentence) when it couldn't start, and nothing is left running.
    static std::shared_ptr<FramePassExport> Start(const Ask& ask, WakeEvent::NativeHandle writer,
                                                  WakeEvent::NativeHandle addon, uint64_t& connection,
                                                  std::string& error);
    // Ends the export if it still runs.
    ~FramePassExport();
    FramePassExport(const FramePassExport&)            = delete;
    FramePassExport& operator=(const FramePassExport&) = delete;

    // False when it still runs after `timeout_ms`. Another thread may Kill it meanwhile.
    bool Wait(uint32_t timeout_ms) const;
    // Once it has ended.
    uint32_t ExitCode() const;
    // Ends it and waits, 5 s at most, until it has let go of its file.
    void Kill();

private:
    FramePassExport(WakeEvent::NativeHandle process, WakeEvent::NativeHandle job) : process_(process), job_(job) {}

    const WakeEvent::NativeHandle process_;
    const WakeEvent::NativeHandle job_;  // ends it with Ombra
};

}  // namespace ombra
