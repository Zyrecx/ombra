// What starting the engine and its watchers ask of the system: engine_system_win.cpp and engine_system_linux.cpp.
#pragma once

#include "ombra/audio_targets.h"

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

}  // namespace ombra
