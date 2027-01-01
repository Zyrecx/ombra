// The helpers that are the same everywhere; util_win.cpp and util_linux.cpp hold the rest.
#include "ombra/util.h"

namespace ombra {

uint64_t NowMs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

bool FolderTakesFile(const std::wstring& path, uint64_t bytes) { return CheckFolder(path, bytes).refusal.empty(); }

std::wstring PickWritablePath(const std::wstring& path, const std::wstring& fallback, uint64_t bytes) {
    if (FolderTakesFile(path, bytes)) return path;
    if (!fallback.empty() && FolderTakesFile(fallback, bytes)) return fallback;
    return {};
}

}  // namespace ombra
