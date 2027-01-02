// What starting the engine and its watchers ask of the system: engine_system_win.cpp and engine_system_linux.cpp.
#pragma once

#include "ombra/audio_targets.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace ombra {

// The system's build for the log: "26100.4061", or the kernel's release. "unknown" when it can't be read.
std::wstring OsBuildString();

// The variable's value, which this process's children no longer get; empty when it isn't set.
std::wstring TakeEnvVar(const wchar_t* name);

// Waits, without limit, for the engine `pid` to end. False at once when there is none: that process is
// gone, or runs another program (a reused number).
bool WaitForEngineProcess(unsigned long pid);

// Every running process with its parent and its program's file name, for FindTargetRootPid. Empty: it
// couldn't be asked.
std::optional<std::vector<RunningProcess>> SnapshotProcesses();

// What the user is doing now, for an update that must not interrupt. What can't be told reads as busy:
// no idle time.
struct UserActivity {
    uint32_t idle_ms         = 0;      // since the last keyboard or mouse input
    bool     busy_fullscreen = false;  // a fullscreen program or a presentation
};
UserActivity ReadUserActivity();

// Once, on the engine's main thread, before it opens capture: what Windows' capture needs there.
void StartSystemApis();

// The same for another thread that asks about sound outputs, as long as this lives.
class SystemApiScope {
public:
    SystemApiScope();
    ~SystemApiScope();
    bool Ready() const { return entered_; }  // false: asking about sound outputs would fail
    SystemApiScope(const SystemApiScope&)            = delete;
    SystemApiScope& operator=(const SystemApiScope&) = delete;

private:
    bool entered_ = false;
};

}  // namespace ombra
