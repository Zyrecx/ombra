// What /proc says about a process. Linux only.
#pragma once

#include <optional>
#include <string>

#include <sys/types.h>

namespace ombra {

// The program process `pid` runs, or empty: it has ended, or is another user's. A Windows game's is Wine's loader.
// One replaced or removed since (an update) keeps the name it was started by.
std::wstring ProcessImagePath(pid_t pid);

// The process that started it, or took it over: 0 for none. Empty: `pid` is gone.
std::optional<pid_t> ParentProcess(pid_t pid);

// How long ago process `pid` started, in steps of the kernel's clock tick (10 ms). Empty: it is gone.
std::optional<double> ProcessAgeSeconds(pid_t pid);

}  // namespace ombra
