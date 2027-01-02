// The system's side of update.h: update_win.cpp and update_linux.cpp.
#pragma once

#include "ombra/update.h"

#include <cstdint>
#include <string>

namespace ombra::update_detail {

// Whether this system's Ombra comes with a setup program that an update can run. Without one the updater only
// says that a version exists, and nothing is downloaded.
#ifdef _WIN32
inline constexpr bool kRunsSetup = true;
#else
inline constexpr bool kRunsSetup = false;
#endif

InstallKind ThisInstallKind();
// Starts a verified installer that waits for this process to end, its log going to `log` (empty: none).
// 0, or the system's error.
uint32_t StartSetup(const std::wstring& installer, const std::wstring& log);
// Sends the error report for a setup that ran at `attempted_unix` and left the old version.
void ReportSetupLeftOldVersion(const std::wstring& setup_log, int64_t attempted_unix);

}  // namespace ombra::update_detail
