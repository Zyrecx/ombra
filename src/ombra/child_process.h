// Runs this executable again as a short-lived child (`ombra.exe <verb>`) and reads what it prints.
// For work the engine must survive or must not load: a graphics driver's encoder that may hang or
// crash (amf_probe.h, qsv_probe.h), the network (http.h).
#pragma once

#include "ombra/wake_event.h"

#include <cstdint>
#include <string>
#include <vector>

namespace ombra {

struct ChildRun {
    std::string output;             // stdout and stderr, capped at 256 KB; what came before a kill too
    std::string error;              // why the child never ran; empty when it did
    bool        timed_out = false;  // ended by us
    bool        stopped   = false;  // likewise, for `stop`
    bool        lingering = false;  // still alive 5 s after it was ended (stuck in a driver call)
    uint32_t    exit_code = 0;
    uint32_t    elapsed_ms = 0;
};

// Hidden, and blocks until the child exits, `timeout_ms` passes or `stop` is signalled: an
// event's Native(), or null (-1) for none. `below_normal`: at that priority, not this process's own.
// The child inherits the environment (OMBRA_HOME) and no handle but its output. On Linux a child that a signal
// ended has exit code 128 and its number.
ChildRun RunThisExe(const std::vector<std::wstring>& args, WakeEvent::NativeHandle stop, uint32_t timeout_ms, bool below_normal = false);

#ifdef _WIN32
// Waits for any child to end, without a limit, and closes `process`. True when its exit code is 0.
bool WaitForSuccess(WakeEvent::NativeHandle process);
#endif

// The child's side. Writes one line to stdout at once, so it survives a crash or kill right after.
void WriteChildLine(const std::string& line);

// The child's deadline, measured by progress rather than one budget for the whole run: a slow PC
// that keeps moving gets up to `cap_ms`, a step that stops moving ends after `stall_ms`. Writes
// "timeout=stall" or "timeout=cap", then `line`, and ends the process with exit code 1.
void EndChildWhenStuck(uint32_t stall_ms, uint32_t cap_ms, std::string line);
// Progress for that deadline. A step writes "try=<name>" and "step_ms=<ms since the child started>";
// a unit of work inside it (a frame) writes "frames=<count in this step>".
void ChildStep(const std::string& name);
void ChildProgress();

enum class ChildStuck { kNo, kStall, kCap };
// Pure, for tests: the deadline's verdict.
ChildStuck ChildStuckAfter(uint32_t since_start_ms, uint32_t since_progress_ms, uint32_t stall_ms, uint32_t cap_ms);

}  // namespace ombra
