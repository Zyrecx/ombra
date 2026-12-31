// Facts about this PC that a screen shows or starts from. machine_win.cpp and machine_linux.cpp.
#pragma once

#include <optional>
#include <string>

namespace ombra_ui {

struct MainDisplay {
    int width = 0, height = 0;  // pixels
    int hz = 0;
};
// The display that stands for the desktop: Windows' primary one. On Linux the first, since Wayland names none.
// For the UI thread.
std::optional<MainDisplay> FindMainDisplay();

double MemoryGb();  // 0 if the system won't say

double ProcessAgeMs();  // since the system created this process; Linux counts it in steps of 10 ms. 0 if it won't say

std::wstring HomeFolder();  // may end in a separator; empty if there is none

// A system-wide install of a runtime such as Java or Python, as opposed to a launcher's own bundled copy.
bool IsSharedRuntimeLocation(const std::wstring& path);

}  // namespace ombra_ui
