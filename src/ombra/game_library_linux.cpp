// The Games list's system half on Linux: Steam alone, as the other launchers have no Linux version.
#include "ombra/game_library.h"
#include "ombra/game_library_system.h"

#include "ombra/files.h"
#include "ombra/paths_platform.h"
#include "ombra/util.h"

#include <algorithm>
#include <filesystem>
#include <string>
#include <system_error>

namespace ombra {

LauncherRoots DefaultLauncherRoots() {
    LauncherRoots     r;
    const std::string home = paths_detail::UserHome();
    if (home.empty()) return r;
    // The first is usually a link to the second. Resolved, so that one install counts once, and its games have the
    // paths their processes report.
    for (const char* place : {".steam/steam", ".local/share/Steam"}) {
        std::error_code             ec;
        const std::filesystem::path root = std::filesystem::canonical(std::filesystem::path(home) / place, ec);
        if (ec) continue;
        const std::wstring text = PathText(root);
        if (std::find(r.steam_roots.begin(), r.steam_roots.end(), text) == r.steam_roots.end()) r.steam_roots.push_back(text);
    }
    return r;
}

namespace game_library_system {

std::wstring ResolveFolder(const std::wstring& folder) {
    std::error_code             ec;
    const std::filesystem::path real = std::filesystem::canonical(NarrowUtf8(folder), ec);
    return ec ? folder : PathText(real);
}

std::vector<GameEntry> ScanRegistry() { return {}; }

}  // namespace game_library_system

}  // namespace ombra
