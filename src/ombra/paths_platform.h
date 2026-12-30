// What paths.cpp asks of the system, beside ResolveInstancePaths and FallbackClipsDir, which
// paths_win.cpp and paths_linux.cpp define whole.
#pragma once

#include <string>

namespace ombra::paths_detail {

std::wstring HomeOverride();  // OMBRA_HOME, or empty
bool         Exists(const std::wstring& path);
#ifdef __linux__
std::string  UserHome();  // $HOME, else the account's own; empty if neither is known
#endif

}  // namespace ombra::paths_detail
