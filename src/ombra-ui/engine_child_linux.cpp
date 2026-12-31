#include "ombra-ui/draw_gpu_linux.h"
#include "ombra-ui/engine_child.h"

#include "ombra/util.h"

#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern "C" {  // some glibc versions leave it out of the header, and the link fails
#include <sys/pidfd.h>
}

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <thread>

namespace ombra_ui {

EngineChildResult RunEngineChild(const std::wstring& program, const std::vector<std::wstring>& args, std::chrono::milliseconds wait) {
    std::vector<std::string> narrow{ombra::NarrowUtf8(program)};
    for (const std::wstring& arg : args) narrow.push_back(ombra::NarrowUtf8(arg));
    std::vector<char*> argv;
    for (std::string& arg : narrow) argv.push_back(arg.data());
    argv.push_back(nullptr);

    posix_spawn_file_actions_t files;
    posix_spawn_file_actions_init(&files);
    posix_spawn_file_actions_addopen(&files, STDIN_FILENO, "/dev/null", O_RDWR, 0);
    posix_spawn_file_actions_adddup2(&files, STDIN_FILENO, STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&files, STDIN_FILENO, STDERR_FILENO);
    posix_spawn_file_actions_addclosefrom_np(&files, STDERR_FILENO + 1);
    posix_spawnattr_t how;
    posix_spawnattr_init(&how);
    posix_spawnattr_setflags(&how, POSIX_SPAWN_SETSID);  // the terminal this was started from doesn't end it
    pid_t pid   = 0;
    int   error = 0;
    const std::vector<char*> environment = ChildEnvironment();
    // On a thread of its own: it takes that thread's priority, which can't be raised again.
    std::thread([&] {
        [[maybe_unused]] const int now = nice(5);
        error = posix_spawn(&pid, narrow.front().c_str(), &files, &how, argv.data(), environment.data());
    }).join();
    posix_spawnattr_destroy(&how);
    posix_spawn_file_actions_destroy(&files);

    EngineChildResult result;
    if (error) {
        result.error = std::string("posix_spawn failed (") + std::strerror(error) + ")";
        return result;
    }
    const auto until = std::chrono::steady_clock::now() + wait;
    if (const int process = pidfd_open(pid, 0); process >= 0) {
        pollfd ended{process, POLLIN, 0};
        int    got = 0;
        do {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(until - std::chrono::steady_clock::now());
            got = poll(&ended, 1, static_cast<int>((std::max)(left.count(), std::chrono::milliseconds::rep{0})));
        } while (got < 0 && errno == EINTR);
        close(process);
        result.running = got == 0;
    }
    const auto collect = [pid](int& status) {
        pid_t ended = 0;
        do ended = waitpid(pid, &status, 0);
        while (ended < 0 && errno == EINTR);
        return ended == pid;
    };
    if (result.running) {  // still collected once it ends, or it stays in the process list
        std::thread([collect] {
            int status = 0;
            collect(status);
        }).detach();
        return result;
    }
    int status = 0;
    if (collect(status) && WIFEXITED(status)) result.exit_code = WEXITSTATUS(status);
    return result;
}

}  // namespace ombra_ui
