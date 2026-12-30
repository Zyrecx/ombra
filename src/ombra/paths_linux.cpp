#include "ombra/brand.h"
#include "ombra/paths.h"
#include "ombra/paths_platform.h"
#include "ombra/util.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

#include <pwd.h>
#include <unistd.h>

namespace ombra {

namespace {

constexpr char kDirName[] = "ombra";

std::string Env(const char* name) {
    const char* v = std::getenv(name);
    return v ? v : "";
}

using paths_detail::UserHome;

// An XDG base folder: the variable, or `fallback` under the home folder. The spec says to ignore a
// relative one. Empty if neither is there.
std::string XdgDir(const char* variable, const char* fallback) {
    std::string dir = Env(variable);
    if (!dir.empty() && dir.front() == '/') return dir;
    const std::string home = UserHome();
    return home.empty() ? std::string() : home + "/" + fallback;
}

std::string OmbraDirIn(const std::string& base) { return base.empty() ? std::string() : base + "/" + kDirName; }

// Where the socket and the lock live: private to this user, emptied at sign-out.
std::string RuntimeDir() {
    std::string dir = Env("XDG_RUNTIME_DIR");
    if (!dir.empty() && dir.front() == '/') return dir;
    return "/run/user/" + std::to_string(getuid());
}

std::string FullPathWithoutTrailingSlash(const std::string& path) {
    std::error_code ec;
    const std::filesystem::path full = std::filesystem::absolute(path, ec);
    std::string out = (ec ? std::filesystem::path(path) : full).lexically_normal().string();
    while (out.size() > 1 && out.back() == '/') out.pop_back();
    return out;
}

uint64_t Fnv1a64(const std::string& s) {
    uint64_t h = 1469598103934665603ull;
    for (const char c : s) h = (h ^ static_cast<unsigned char>(c)) * 1099511628211ull;
    return h;
}

// The Videos folder as the desktop names it (user-dirs.dirs: XDG_VIDEOS_DIR="$HOME/Videos"), else ~/Videos.
std::string VideosDir() {
    const std::string home = UserHome();
    const std::string key  = "XDG_VIDEOS_DIR=\"";
    std::ifstream     file(XdgDir("XDG_CONFIG_HOME", ".config") + "/user-dirs.dirs");
    for (std::string line; std::getline(file, line);) {
        if (!line.starts_with(key)) continue;
        std::string dir = line.substr(key.size());
        dir             = dir.substr(0, dir.find('"'));
        if (dir.starts_with("$HOME/")) dir = home + dir.substr(5);
        while (dir.size() > 1 && dir.back() == '/') dir.pop_back();
        if (dir.starts_with("/") && dir != home) return dir;  // the home folder itself means "none"
    }
    return home.empty() ? std::string() : home + "/Videos";
}

}  // namespace

InstancePaths ResolveInstancePaths(const std::wstring& home) {
    InstancePaths     p;
    const std::string runtime = RuntimeDir() + "/ombra-engine";
    if (home.empty()) {
        p.config_dir     = WideFromUtf8(OmbraDirIn(XdgDir("XDG_CONFIG_HOME", ".config")));
        p.data_dir       = WideFromUtf8(OmbraDirIn(XdgDir("XDG_DATA_HOME", ".local/share")));
        p.pipe_name      = WideFromUtf8(runtime + ".sock");
        p.instance_mutex = WideFromUtf8(runtime + ".lock");
        return p;
    }

    const std::string dir = FullPathWithoutTrailingSlash(NarrowUtf8(home));
    char suffix[24];
    std::snprintf(suffix, sizeof(suffix), "-%016llx", static_cast<unsigned long long>(Fnv1a64(dir)));
    p.config_dir     = WideFromUtf8(dir);
    p.data_dir       = p.config_dir;
    p.pipe_name      = WideFromUtf8(runtime + suffix + ".sock");
    p.instance_mutex = WideFromUtf8(runtime + suffix + ".lock");
    p.isolated       = true;
    return p;
}

std::wstring FallbackClipsDir() {
    if (Instance().isolated) return JoinPath(Instance().data_dir, L"fallback-clips");
    const std::string videos = VideosDir();
    return videos.empty() ? std::wstring() : WideFromUtf8(videos + "/" OMBRA_PRODUCT_NAME);
}

std::wstring ProgramBeside(const std::wstring& name) {
    std::error_code             ec;
    const std::filesystem::path program = std::filesystem::read_symlink("/proc/self/exe", ec);
    return ec ? std::wstring() : WideFromUtf8(program.parent_path().string() + "/" + NarrowUtf8(name));
}

std::string ProgramFile(const std::string& name) {
    std::error_code             ec;
    const std::filesystem::path program = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (ec) return {};
    const std::filesystem::path dir = program.parent_path();
    for (const std::filesystem::path& file : {dir / name, dir.parent_path() / "share/ombra" / name}) {
        if (std::filesystem::is_regular_file(file, ec)) return file.string();
    }
    return {};
}

namespace paths_detail {

std::wstring HomeOverride() { return WideFromUtf8(Env("OMBRA_HOME")); }

bool Exists(const std::wstring& path) { return access(NarrowUtf8(path).c_str(), F_OK) == 0; }

std::string UserHome() {
    std::string home = Env("HOME");
    if (home.empty()) {
        if (const passwd* user = getpwuid(getuid()); user && user->pw_dir) home = user->pw_dir;
    }
    return home;
}

}  // namespace paths_detail

}  // namespace ombra
