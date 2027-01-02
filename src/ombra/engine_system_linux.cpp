#include "ombra/engine_system.h"

#include "ombra/proc_linux.h"
#include "ombra/util.h"

#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <filesystem>
#include <string_view>
#include <system_error>

#include <poll.h>
#include <sys/utsname.h>
#include <unistd.h>
extern "C" {  // some glibc versions leave it out of the header, and the link fails
#include <sys/pidfd.h>
}

namespace ombra {

std::wstring OsBuildString() {
    utsname kernel{};
    return uname(&kernel) == 0 ? WideFromUtf8(kernel.release) : L"unknown";
}

std::wstring TakeEnvVar(const wchar_t* name) {
    const std::string  narrow = NarrowUtf8(name);
    const std::wstring value  = EnvVar(narrow.c_str());
    unsetenv(narrow.c_str());
    return value;
}

bool WaitForEngineProcess(unsigned long pid) {
    const int engine = pid ? pidfd_open(static_cast<pid_t>(pid), 0) : -1;
    if (engine < 0) return false;
    const std::wstring mine = ProcessImagePath(getpid());
    const bool         same = !mine.empty() && mine == ProcessImagePath(static_cast<pid_t>(pid));
    if (same) {
        pollfd ended{engine, POLLIN, 0};
        while (poll(&ended, 1, -1) < 0 && errno == EINTR) {}
    }
    close(engine);
    return same;
}

std::optional<std::vector<RunningProcess>> SnapshotProcesses() {
    std::error_code                     ec;
    std::filesystem::directory_iterator at("/proc", ec);
    if (ec) return std::nullopt;
    std::vector<RunningProcess> out;
    for (; !ec && at != std::filesystem::directory_iterator(); at.increment(ec)) {
        const std::string name = at->path().filename().string();
        pid_t             pid  = 0;
        const auto [end, error] = std::from_chars(name.data(), name.data() + name.size(), pid);
        if (error != std::errc() || end != name.data() + name.size()) continue;
        const std::optional<pid_t> parent = ParentProcess(pid);
        if (!parent) continue;  // ended meanwhile
        // Another user's program can't be asked; it stays without a name.
        const std::wstring program = ProcessImagePath(pid);
        out.push_back({static_cast<uint32_t>(pid), static_cast<uint32_t>(*parent), program.substr(program.rfind(L'/') + 1)});
    }
    if (ec) return std::nullopt;  // it stopped partway
    return out;
}

// TODO: the desktop's idle time (ext-idle-notify). Until then an update waits to be asked for.
UserActivity ReadUserActivity() { return {}; }

void StartSystemApis() {}
SystemApiScope::SystemApiScope() : entered_(true) {}
SystemApiScope::~SystemApiScope() = default;

}  // namespace ombra
