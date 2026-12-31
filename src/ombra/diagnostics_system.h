// What diagnostics.cpp needs from the system: diagnostics_win.cpp and diagnostics_linux.cpp, which also hold
// MachineScrubContext and MachineInfo (diagnostics.h).
#pragma once

#include <ctime>
#include <string>

namespace ombra {

// A whole file, up to 256 MB, also while the engine is writing or deleting it; empty when it can't be read.
std::string ReadWhileWritten(const std::wstring& path);

// The user's Downloads folder, empty if there is none.
std::wstring DownloadsFolder();

std::tm LocalTimeNow();

}  // namespace ombra
