#include "ombra/engine_pipe_system.h"

#include "ombra/engine_pipe.h"
#include "ombra/log.h"
#include "ombra/proc_linux.h"
#include "ombra/util.h"

#include <spawn.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <fstream>

namespace ombra {

// TODO: with the list of windows (capture_picker_linux.cpp), which says which programs are worth picking.
std::vector<std::pair<std::string, std::string>> ListRunningProcessesUtf8() { return {}; }

std::vector<std::string> EnvironmentWith(const EnvironmentValues& values) {
    std::vector<std::string> out, added;
    for (const auto& [name, value] : values) added.push_back(NarrowUtf8(name) + "=" + NarrowUtf8(value));
    for (char** at = environ; at && *at; ++at) {
        const std::string entry    = *at;
        const auto        replaces = [&](const std::string& a) { return entry.starts_with(a.substr(0, a.find('=') + 1)); };
        if (std::none_of(added.begin(), added.end(), replaces)) out.push_back(entry);
    }
    out.insert(out.end(), added.begin(), added.end());
    return out;
}

bool StartSuccessorEngine(EnvironmentValues handed_over) {
    std::string program = NarrowUtf8(ProcessImagePath(getpid()));
    if (program.empty()) {
        Log::Warn("self-restart: this program's own path is unknown -- not restarting");
        return false;
    }
    // Its own copy of the environment carries our pid, so no other child spawned meanwhile sees it.
    handed_over.emplace_back(kSelfRestartEnv, std::to_wstring(getpid()));
    std::vector<std::string> entries = EnvironmentWith(handed_over);
    std::vector<char*>       environment;
    for (std::string& entry : entries) environment.push_back(entry.data());
    environment.push_back(nullptr);
    char* const argv[] = {program.data(), nullptr};

    posix_spawn_file_actions_t files;
    posix_spawn_file_actions_init(&files);
    posix_spawn_file_actions_addclosefrom_np(&files, STDERR_FILENO + 1);
    posix_spawnattr_t how;
    posix_spawnattr_init(&how);
    posix_spawnattr_setflags(&how, POSIX_SPAWN_SETSID);  // the terminal this was started from doesn't end it
    pid_t     pid   = 0;
    const int error = posix_spawn(&pid, program.c_str(), &files, &how, argv, environment.data());
    posix_spawnattr_destroy(&how);
    posix_spawn_file_actions_destroy(&files);
    if (error) Log::Warn("self-restart: posix_spawn failed (%s) -- not restarting", std::strerror(error));
    return error == 0;
}

// TODO: the benchmark draws and captures, which the engine doesn't do here yet.
std::function<bool()> StartCapturebench() { return {}; }

std::optional<SystemMemory> ReadSystemMemory() {
    std::ifstream facts("/proc/meminfo");
    std::string   name, unit;
    double        kb = 0, total = 0, available = -1;
    while ((total <= 0 || available < 0) && facts >> name >> kb) {
        std::getline(facts, unit);  // " kB", or nothing for a count
        if (name == "MemTotal:") total = kb;
        else if (name == "MemAvailable:") available = kb;
    }
    if (total <= 0 || available < 0) return std::nullopt;
    return SystemMemory{total / 1024.0, 100.0 * (1.0 - std::min(available / total, 1.0))};
}

}  // namespace ombra
