// What the Games list's launcher scans ask of the system, beside DefaultLauncherRoots, and the path
// helpers its system half shares. Only game_library.cpp and its system half include this.
#pragma once

#include "ombra/games.h"

#include <filesystem>
#include <string>
#include <vector>

namespace ombra::game_library_system {

// The installs launchers keep in the registry; called when LauncherRoots::scan_registry is set.
std::vector<GameEntry> ScanRegistry();

// The path a process in `folder` reports: on Linux with its links resolved, where it exists.
std::wstring ResolveFolder(const std::wstring& folder);

// The system's own separators, no trailing one: how a path is shown and stored.
std::wstring TidyPath(std::wstring p);
bool         IsDir(const std::wstring& p);
bool         IsFile(const std::filesystem::path& p);
std::wstring LastComponent(const std::wstring& p);

}  // namespace ombra::game_library_system
