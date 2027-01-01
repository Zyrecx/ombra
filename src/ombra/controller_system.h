// What BufferController asks of the system about the window in front and the program behind it. A window
// is WindowCandidate::id. Only controller.cpp and its system half include this.
#pragma once

#include "ombra/gpu_types.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace ombra::controller_system {

// Calls `changed` at every change of the window in front, on the calling thread, which must pump messages
// and also be the one that drops the watch. One watch at a time. Null where the system can't tell.
std::shared_ptr<void> WatchForeground(std::function<void(uint64_t window)> changed);
uint64_t              ForegroundWindow();  // 0: none

uint32_t     ProcessOf(uint64_t window);  // 0 when it's gone
std::wstring ImageOf(uint32_t pid);       // full path; empty when it can't be asked
std::wstring ClassOf(uint64_t window);
bool         CoversMonitor(uint64_t window);

// The adapter the process draws on now; nothing when it draws on none. Blocks for about a second.
std::optional<AdapterId> RenderAdapterOf(uint32_t pid);
std::string              AdapterText(const AdapterId& adapter);  // for the log

}  // namespace ombra::controller_system
