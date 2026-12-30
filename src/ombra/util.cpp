// The helpers that are the same everywhere; util_win.cpp and util_linux.cpp hold the rest.
#include "ombra/util.h"

namespace ombra {

bool FolderTakesFile(const std::wstring& path, uint64_t bytes) { return CheckFolder(path, bytes).refusal.empty(); }

std::wstring PickWritablePath(const std::wstring& path, const std::wstring& fallback, uint64_t bytes) {
    if (FolderTakesFile(path, bytes)) return path;
    if (!fallback.empty() && FolderTakesFile(fallback, bytes)) return fallback;
    return {};
}

}  // namespace ombra
