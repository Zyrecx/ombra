#include "ombra/diagnostics.h"
#include "ombra/diagnostics_system.h"
#include "ombra/util.h"

#include <pwd.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <vector>

namespace ombra {

namespace {

namespace fs = std::filesystem;

std::string Env(const char* name) {
    const char* value = std::getenv(name);
    return value ? value : "";
}

std::string FirstLine(const fs::path& path) {
    std::ifstream file(path);
    std::string   line;
    std::getline(file, line);
    return line;
}

// The value of `key` in a file of KEY="value" lines (os-release, user-dirs.dirs), "" if it isn't there.
std::string ShellValue(const fs::path& path, const std::string& key) {
    std::ifstream file(path);
    for (std::string line; std::getline(file, line);) {
        if (line.rfind(key + "=", 0) != 0) continue;
        std::string value = line.substr(key.size() + 1);
        if (value.size() >= 2 && value.front() == '"' && value.back() == '"') value = value.substr(1, value.size() - 2);
        return value;
    }
    return {};
}

std::string HomeDir() {
    std::string home = Env("HOME");
    if (home.empty())
        if (const passwd* me = getpwuid(getuid()); me && me->pw_dir) home = me->pw_dir;
    while (home.size() > 1 && home.back() == '/') home.pop_back();
    return home;
}

// The card's name in the PCI ID list, which most desktops install; "" without one.
std::string PciName(unsigned vendor, unsigned device) {
    std::ifstream file("/usr/share/hwdata/pci.ids");
    if (!file) file.open("/usr/share/misc/pci.ids");
    char vendor_id[16], device_id[16];
    std::snprintf(vendor_id, sizeof(vendor_id), "%04x  ", vendor);
    std::snprintf(device_id, sizeof(device_id), "\t%04x  ", device);
    bool ours = false;
    for (std::string line; std::getline(file, line);) {
        if (line.empty() || line[0] == '#') continue;
        if (line[0] != '\t') {
            if (ours) break;
            ours = line.rfind(vendor_id, 0) == 0;
        } else if (ours && line.rfind(device_id, 0) == 0) {
            return line.substr(7);
        }
    }
    return {};
}

}  // namespace

std::string ReadWhileWritten(const std::wstring& path) {
    std::ifstream file(fs::path(NarrowUtf8(path)), std::ios::binary);
    std::string   data;
    char          chunk[64 * 1024];
    while (data.size() < 256u * 1024 * 1024 && (file.read(chunk, sizeof(chunk)), file.gcount() > 0))
        data.append(chunk, static_cast<size_t>(file.gcount()));
    return data;
}

std::wstring DownloadsFolder() {
    const std::string home = HomeDir();
    if (home.empty() || home[0] != '/') return {};
    std::string config = Env("XDG_CONFIG_HOME");
    if (config.empty() || config[0] != '/') config = home + "/.config";
    std::string dir = ShellValue(config + "/user-dirs.dirs", "XDG_DOWNLOAD_DIR");
    if (dir.rfind("$HOME", 0) == 0) dir = home + dir.substr(5);
    while (dir.size() > 1 && dir.back() == '/') dir.pop_back();
    if (dir.empty() || dir[0] != '/') dir = home + "/Downloads";
    std::error_code error;
    fs::create_directories(dir, error);
    return fs::is_directory(dir, error) ? WideFromUtf8(dir) : std::wstring();
}

std::tm LocalTimeNow() {
    const std::time_t now = std::time(nullptr);
    std::tm           t{};
    localtime_r(&now, &t);
    return t;
}

ScrubContext MachineScrubContext() {
    ScrubContext ctx;
    if (const passwd* me = getpwuid(getuid()); me && me->pw_name) ctx.names.push_back({me->pw_name, "<user>"});
    const std::string home = HomeDir();
    if (const size_t slash = home.rfind('/'); slash != std::string::npos && slash + 1 < home.size())
        ctx.names.push_back({home.substr(slash + 1), "<user>"});
    char computer[256] = {};
    if (gethostname(computer, sizeof(computer) - 1) == 0) ctx.names.push_back({computer, "<computer>"});
    return ctx;
}

std::string MachineInfo() {
    std::string system = ShellValue("/etc/os-release", "PRETTY_NAME");
    if (system.empty()) system = "unknown";
    std::string s = "Linux system " + system;
    utsname     kernel{};
    if (uname(&kernel) == 0) s += std::string(", kernel ") + kernel.release;
    if (const std::string desktop = Env("XDG_CURRENT_DESKTOP"); !desktop.empty()) s += ", " + desktop;
    if (const std::string session = Env("XDG_SESSION_TYPE"); !session.empty()) s += " (" + session + ")";
    s += "\n";

    // /sys/class/drm holds card1 and also its outputs, card1-HDMI-A-1.
    std::vector<fs::path> cards;
    std::error_code       error;
    for (fs::directory_iterator it("/sys/class/drm", error), end; !error && it != end; it.increment(error)) {
        const std::string name = it->path().filename().string();
        if (name.rfind("card", 0) == 0 && name.find('-') == std::string::npos) cards.push_back(it->path() / "device");
    }
    std::sort(cards.begin(), cards.end());
    unsigned index = 0;
    for (const fs::path& card : cards) {
        const unsigned vendor = static_cast<unsigned>(std::strtoul(FirstLine(card / "vendor").c_str(), nullptr, 16));
        const unsigned device = static_cast<unsigned>(std::strtoul(FirstLine(card / "device").c_str(), nullptr, 16));
        if (!vendor) continue;  // a virtual card
        std::string name = PciName(vendor, device);
        char        line[400];
        if (name.empty()) {
            std::snprintf(line, sizeof(line), "PCI %04X:%04X", vendor, device);
            name = line;
        }
        std::string       driver  = fs::read_symlink(card / "driver", error).filename().string();
        const std::string version = driver.empty() ? "" : FirstLine("/sys/module/" + driver + "/version");
        if (driver.empty()) driver = "?";
        if (!version.empty()) driver += " " + version;
        std::snprintf(line, sizeof(line), "GPU %u: %s  vendor 0x%04X  driver %s\n", index++, name.c_str(), vendor,
                      driver.c_str());
        s += line;
    }
    return s;
}

}  // namespace ombra
