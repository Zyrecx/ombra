#include "ombra/last_resort.h"
#include "ombra/files.h"
#include "ombra/log.h"
#include "ombra/paths.h"
#include "ombra/util.h"

#include <filesystem>
#include <fstream>
#include <mutex>

namespace fs = std::filesystem;

namespace ombra {

const char* RefusalName(FolderRefusal r) {
    switch (r) {
        case FolderRefusal::kFull:     return "full";
        case FolderRefusal::kMissing:  return "missing";
        case FolderRefusal::kReadOnly: return "read_only";
        default:                       return "blocked";
    }
}

FolderRefusal RefusalFromName(const std::string& s) {
    if (s == "full") return FolderRefusal::kFull;
    if (s == "missing") return FolderRefusal::kMissing;
    if (s == "read_only") return FolderRefusal::kReadOnly;
    return FolderRefusal::kBlocked;
}

namespace {
std::wstring ListPath() {
    const std::wstring& base = Instance().data_dir;
    return base.empty() ? std::wstring() : JoinPath(base, L"last_resort_folders.txt");
}
}  // namespace

void RememberLastResortDir(const std::wstring& dir) {
    static std::mutex mutex;  // each monitor's save runs on its own thread
    std::lock_guard<std::mutex> lock(mutex);
    const std::wstring path = ListPath();
    if (path.empty()) return;
    for (const std::wstring& known : UsedLastResortDirs())
        if (SamePath(known, dir)) return;
    std::ofstream out(fs::path(path), std::ios::binary | std::ios::app);
    out << NarrowUtf8(dir) << '\n';
    out.close();
    if (!out) Log::Warn("couldn't note \"%ls\" as a clip folder: the Clips screen won't list it", dir.c_str());
}

std::vector<std::wstring> UsedLastResortDirs() {
    std::vector<std::wstring> dirs;
    const std::wstring path = ListPath();
    if (path.empty()) return dirs;
    std::ifstream in(fs::path(path), std::ios::binary);
    for (std::string line; std::getline(in, line);)
        if (!line.empty()) dirs.push_back(WideFromUtf8(line));
    return dirs;
}

}  // namespace ombra
