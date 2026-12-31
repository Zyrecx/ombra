// Runs the engine's program for one job ("send-logs") and waits for it. The job isn't tied to this process:
// it finishes also if the overlay closes meanwhile. engine_child_win.cpp and engine_child_linux.cpp.
#pragma once

#include <chrono>
#include <optional>
#include <string>
#include <vector>

namespace ombra_ui {

struct EngineChildResult {
    std::string        error;  // why it couldn't be started; empty: it was
    std::optional<int> exit_code;  // empty: still running after `wait`, or ended without one
    bool               running = false;
};
// Blocks: for a worker thread. No argument may hold a quote. Without a window, at a lower priority.
EngineChildResult RunEngineChild(const std::wstring& program, const std::vector<std::wstring>& args, std::chrono::milliseconds wait);

}  // namespace ombra_ui
