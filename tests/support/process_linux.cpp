#include "support/process.h"

#include "ombra/util.h"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
extern "C" {  // some glibc versions leave it out of the header, and the link fails
#include <sys/pidfd.h>
}

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <sstream>
#include <vector>

namespace ombra::test {

namespace {

// Spaces separate, double quotes hold together. No escapes: nothing here passes a quote.
std::vector<std::string> SplitCommandLine(const std::string& line) {
    std::vector<std::string> args;
    std::string              arg;
    bool                     quoted = false, open = false;
    for (const char c : line) {
        if (c == '"') {
            quoted = !quoted;
            open   = true;
        } else if (c == ' ' && !quoted) {
            if (open) args.push_back(std::move(arg));
            arg.clear();
            open = false;
        } else {
            arg += c;
            open = true;
        }
    }
    if (open) args.push_back(std::move(arg));
    return args;
}

}  // namespace

std::wstring FindTool(const std::wstring& name) {
    const std::string dir  = NarrowUtf8(EnvVar("OMBRA_FFMPEG_DIR"));
    std::istringstream dirs(dir.empty() ? NarrowUtf8(EnvVar("PATH")) : dir);
    for (std::string at; std::getline(dirs, at, dir.empty() ? ':' : '\0');) {
        const std::string path = at + "/" + NarrowUtf8(name);
        struct stat st;
        if (stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode) && access(path.c_str(), X_OK) == 0) return WideFromUtf8(path);
    }
    return L"";
}

ProcessResult RunProcess(const std::wstring& command_line, unsigned long timeout_ms) {
    ProcessResult            result;
    std::vector<std::string> args = SplitCommandLine(NarrowUtf8(command_line));
    if (args.empty()) return result;
    std::vector<char*> argv;
    for (std::string& arg : args) argv.push_back(arg.data());
    argv.push_back(nullptr);

    int out[2], err[2];
    if (pipe2(out, O_CLOEXEC) != 0) return result;
    if (pipe2(err, O_CLOEXEC) != 0) {
        close(out[0]);
        close(out[1]);
        return result;
    }
    posix_spawn_file_actions_t files;
    posix_spawn_file_actions_init(&files);
    posix_spawn_file_actions_addopen(&files, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&files, out[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&files, err[1], STDERR_FILENO);
    pid_t     pid   = 0;
    const int error = posix_spawn(&pid, argv[0], &files, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&files);
    close(out[1]);
    close(err[1]);
    if (error) {
        close(out[0]);
        close(err[0]);
        return result;
    }
    result.launched = true;

    // Until both pipes are closed and it has ended. poll() skips a negative descriptor.
    auto   until    = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    pollfd waits[3] = {{out[0], POLLIN, 0}, {err[0], POLLIN, 0}, {pidfd_open(pid, 0), POLLIN, 0}};
    if (waits[2].fd < 0) {  // no way to time it: a failed run, not one that may never return
        result.err = "pidfd_open failed";
        kill(pid, SIGKILL);
    }
    std::string* const sinks[2] = {&result.out, &result.err};
    while (std::any_of(std::begin(waits), std::end(waits), [](const pollfd& w) { return w.fd >= 0; })) {
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(until - std::chrono::steady_clock::now()).count();
        const int  got  = left > 0 ? poll(waits, 3, static_cast<int>(left)) : 0;
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) {
            if (result.timed_out) break;  // something it started still holds a pipe
            result.timed_out = true;
            kill(pid, SIGKILL);
            until = std::chrono::steady_clock::now() + std::chrono::seconds(1);  // for what it had written
            continue;
        }
        for (int i = 0; i < 3; ++i) {
            if (waits[i].fd < 0 || !waits[i].revents) continue;
            if (i < 2) {
                char          buf[65536];
                const ssize_t n = read(waits[i].fd, buf, sizeof(buf));
                if (n < 0 && errno == EINTR) continue;
                if (n > 0) {
                    sinks[i]->append(buf, static_cast<size_t>(n));
                    continue;
                }
            }
            close(waits[i].fd);
            waits[i].fd = -1;
        }
    }
    for (const pollfd& w : waits)
        if (w.fd >= 0) close(w.fd);

    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    result.exit_code = static_cast<unsigned long>(WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status));
    return result;
}

}  // namespace ombra::test
