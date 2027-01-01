// The controller's system half on Linux. TODO: Wayland tells no program which window is in front; each
// desktop needs its own way, as SnapshotTargetWindows does. Until then no program is ever in front.
#include "ombra/controller.h"
#include "ombra/controller_system.h"

#include <cstdio>

namespace ombra {

// A Linux program carries no name of its own; callers take the file's.
std::wstring ReadVersionResourceName(const std::wstring&) { return {}; }

namespace controller_system {

std::shared_ptr<void> WatchForeground(std::function<void(uint64_t window)>) { return nullptr; }
uint64_t              ForegroundWindow() { return 0; }

uint32_t     ProcessOf(uint64_t) { return 0; }
std::wstring ImageOf(uint32_t) { return {}; }
std::wstring ClassOf(uint64_t) { return {}; }
bool         CoversMonitor(uint64_t) { return false; }

std::optional<AdapterId> RenderAdapterOf(uint32_t) { return std::nullopt; }

std::string AdapterText(const AdapterId& adapter) {
    char text[32];
    std::snprintf(text, sizeof(text), "%016llX", static_cast<unsigned long long>(adapter.value));
    return text;
}

}  // namespace controller_system

}  // namespace ombra
