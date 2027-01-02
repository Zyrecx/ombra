// What the pipe's requests (engine_pipe.cpp) ask of the system itself: engine_pipe_win.cpp and engine_pipe_linux.cpp answer.
#pragma once

#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace ombra {

// For the audio "Add app" picker (list_processes): the running programs by image name, each once, since
// per-app audio targets match by exe name, not pid. Only those with a capturable window, as
// EnumerateCapturableWindows lists them: the rest is mostly services, which would bury the ones worth
// picking. As {name, full path}, sorted.
std::vector<std::pair<std::string, std::string>> ListRunningProcessesUtf8();

// Starts a fresh resident engine that waits for this process to exit (kSelfRestartEnv, engine_pipe.h).
// `handed_over` is added to its environment alone. False when it can't; the log says why.
using EnvironmentValues = std::vector<std::pair<std::wstring, std::wstring>>;
bool StartSuccessorEngine(EnvironmentValues handed_over);
// This process's environment with `values` set, whatever they were.
#ifdef __linux__
std::vector<std::string> EnvironmentWith(const EnvironmentValues& values);  // "NAME=value" each
#else
std::wstring EnvironmentWith(const EnvironmentValues& values);  // as CreateProcessW takes it
#endif

// Starts the benchmark (`ombra.exe capturebench`) in its own console, allowed to take the foreground.
// What it returns blocks until the benchmark ends and says whether it succeeded, and must be called
// once; empty when it couldn't start, as always on Linux so far.
std::function<bool()> StartCapturebench();

struct SystemMemory {
    double total_mb = 0;
    double load_pct = 0;  // in use, by every program
};
std::optional<SystemMemory> ReadSystemMemory();

}  // namespace ombra
