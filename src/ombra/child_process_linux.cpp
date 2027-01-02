#include "ombra/child_process.h"
#include "ombra/child_process_platform.h"

#include "ombra/proc_linux.h"
#include "ombra/util.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <climits>
#include <csignal>
#include <cstring>
#include <thread>

#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern "C" {  // some glibc versions leave it out of the header, and the link fails
#include <sys/pidfd.h>
}

namespace ombra {

namespace child_process_detail {

void WriteToStdout(const std::string& text) {
    for (size_t at = 0; at < text.size();) {
        const ssize_t n = write(STDOUT_FILENO, text.data() + at, text.size() - at);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return;
        at += static_cast<size_t>(n);
    }
}

void EndThisProcess(int exit_code) { _exit(exit_code); }

}  // namespace child_process_detail

namespace {

// What is in the pipe now, which holds 64 KB; what passes the cap is dropped. Bounded, so a child that never stops
// writing can't keep RunThisExe from its deadline. False once nothing more can come.
bool Drain(int fd, std::string& output) {
    char buf[4096];
    for (int reads = 0; reads < 64; ++reads) {
        const ssize_t got = read(fd, buf, sizeof(buf));
        if (got < 0 && errno == EINTR) continue;
        if (got < 0) return errno == EAGAIN;
        if (got == 0) return false;
        if (output.size() < (256u << 10)) output.append(buf, static_cast<size_t>(got));
    }
    return true;
}

}  // namespace

ChildRun RunThisExe(const std::vector<std::wstring>& args, WakeEvent::NativeHandle stop, uint32_t timeout_ms, bool below_normal) {
    using Clock = std::chrono::steady_clock;
    const auto started = Clock::now();
    ChildRun   run;
    std::vector<std::string> narrow{NarrowUtf8(ProcessImagePath(getpid()))};
    if (narrow.front().empty()) {
        run.error = "this program's own path is unknown";
        return run;
    }
    for (const std::wstring& arg : args) narrow.push_back(NarrowUtf8(arg));
    std::vector<char*> argv;
    for (std::string& arg : narrow) argv.push_back(arg.data());
    argv.push_back(nullptr);
    int ends[2];
    if (pipe2(ends, O_CLOEXEC) != 0) {
        run.error = "pipe2 failed";
        return run;
    }
    fcntl(ends[0], F_SETFL, O_NONBLOCK);  // the read end alone: the child's writes wait for room

    posix_spawn_file_actions_t files;
    posix_spawn_file_actions_init(&files);
    posix_spawn_file_actions_addopen(&files, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&files, ends[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&files, ends[1], STDERR_FILENO);
    posix_spawn_file_actions_addclosefrom_np(&files, STDERR_FILENO + 1);
    // With SIGPIPE held back, a line written after this process has gone is an error the child ignores, not its end.
    posix_spawnattr_t how;
    posix_spawnattr_init(&how);
    posix_spawnattr_setflags(&how, POSIX_SPAWN_SETSIGMASK);
    sigset_t held;
    sigemptyset(&held);
    sigaddset(&held, SIGPIPE);
    posix_spawnattr_setsigmask(&how, &held);
    pid_t      pid   = 0;
    int        error = 0;
    const auto spawn = [&] { error = posix_spawn(&pid, narrow.front().c_str(), &files, &how, argv.data(), environ); };
    // A program starts at the priority of the thread that starts it, and a thread that lowered its own
    // can't raise it again: so one made for this.
    if (below_normal) {
        std::thread([&] {
            [[maybe_unused]] const int now = nice(5);  // on Linux only this thread's
            spawn();
        }).join();
    } else {
        spawn();
    }
    posix_spawnattr_destroy(&how);
    posix_spawn_file_actions_destroy(&files);
    close(ends[1]);
    const int process = error ? -1 : pidfd_open(pid, 0);
    if (process < 0) {
        if (!error) {  // started, but nothing to wait on
            kill(pid, SIGKILL);
            waitpid(pid, nullptr, 0);
        }
        close(ends[0]);
        run.error = "couldn't start ombra " + (args.empty() ? std::string() : narrow[1]) + " (" +
                    std::strerror(error ? error : errno) + ")";
        return run;
    }

    // Until it has ended, not until its output closes: something it started may keep that open.
    auto       deadline = started + std::chrono::milliseconds(timeout_ms);
    bool       reading = true, killed = false;
    for (;;) {
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now()).count();
        pollfd     waits[3] = {{process, POLLIN, 0}, {reading ? ends[0] : -1, POLLIN, 0}, {killed ? -1 : stop, POLLIN, 0}};
        const int  woken = left > 0 ? poll(waits, 3, static_cast<int>(std::min<long long>(left, INT_MAX))) : 0;
        if (woken < 0 && errno == EINTR) continue;
        if (waits[1].revents) reading = Drain(ends[0], run.output);
        if (waits[0].revents) break;
        if (woken > 0 && !waits[2].revents) continue;
        if (woken == 0 && Clock::now() < deadline) continue;
        if (killed) {  // stuck in the kernel
            run.lingering = true;
            break;
        }
        run.stopped   = woken > 0;
        run.timed_out = !run.stopped;
        kill(pid, SIGKILL);
        killed   = true;
        deadline = Clock::now() + std::chrono::seconds(5);
    }
    Drain(ends[0], run.output);
    close(ends[0]);
    if (run.lingering) {
        run.exit_code = 1;
        std::thread([pid] { waitpid(pid, nullptr, 0); }).detach();  // collected whenever it does end
    } else {
        int status = 0;
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        run.exit_code = static_cast<uint32_t>(WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status));
    }
    close(process);
    run.elapsed_ms = static_cast<uint32_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count());
    return run;
}

}  // namespace ombra
