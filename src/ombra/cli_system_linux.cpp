#include "ombra/cli_system.h"

#include "ombra/brand.h"
#include "ombra/proc_linux.h"
#include "ombra/util.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <climits>
#include <csignal>
#include <cstring>
#include <filesystem>

#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern "C" {  // some glibc versions leave it out of the header, and the link fails
#include <sys/pidfd.h>
}

namespace ombra::cli {

namespace {

std::string       g_last_words;  // set before the handler is, and left alone while it may run
std::atomic<bool> g_pressed{false};
struct sigaction  g_before{};    // what Ctrl+C did until then
static_assert(std::atomic<bool>::is_always_lock_free);  // a signal handler may use it

void NotePressed(int) { g_pressed = true; }

void SayLastWords(int signal) {
    [[maybe_unused]] const ssize_t said = write(STDERR_FILENO, g_last_words.data(), g_last_words.size());
    raise(signal);  // SA_RESETHAND: this time it ends the process, once the handler returns
}

void HandleCtrlC(void (*handler)(int), int flags) {
    sigaction(SIGINT, nullptr, &g_before);
    if (g_before.sa_handler == SIG_IGN) return;  // a script's background command: its Ctrl+C isn't ours
    struct sigaction action{};
    action.sa_handler = handler;
    action.sa_flags   = flags;
    sigemptyset(&action.sa_mask);
    sigaction(SIGINT, &action, nullptr);
}

}  // namespace

std::string  Utf8(const std::wstring& w) { return NarrowUtf8(w); }
std::wstring Wide(const std::string& s) { return WideFromUtf8(s); }

void Emit(Stream to, const std::wstring& text) {
    const int         fd    = to == Stream::kOut ? STDOUT_FILENO : STDERR_FILENO;
    const std::string bytes = NarrowUtf8(text);
    for (size_t sent = 0; sent < bytes.size();) {
        const ssize_t n = write(fd, bytes.data() + sent, bytes.size() - sent);
        if (n > 0) {
            sent += static_cast<size_t>(n);
        } else if (n < 0 && errno == EAGAIN) {  // whoever reads it made it non-blocking
            pollfd room{fd, POLLOUT, 0};
            poll(&room, 1, -1);
        } else if (n == 0 || errno != EINTR) {
            return;
        }
    }
}

std::tm LocalNow() { return LocalTimeOf(std::chrono::system_clock::now()); }

std::wstring FullPath(const std::wstring& path) {
    std::error_code error;
    const auto      full = std::filesystem::absolute(NarrowUtf8(path), error);
    if (error) return path;
    const auto resolved = std::filesystem::weakly_canonical(full, error);  // ".." after a link, as the shell means it
    return WideFromUtf8((error ? full : resolved).string());
}

OnCtrlC::OnCtrlC(const std::wstring& last_words) {
    g_last_words = NarrowUtf8(last_words);
    HandleCtrlC(SayLastWords, SA_RESETHAND);
}
OnCtrlC::OnCtrlC() {
    g_pressed = false;
    HandleCtrlC(NotePressed, SA_RESTART);
}
OnCtrlC::~OnCtrlC() { sigaction(SIGINT, &g_before, nullptr); }
bool OnCtrlC::Pressed() { return g_pressed; }

EngineProcess EngineProcess::Start(std::wstring& error) {
    EngineProcess started;
    std::string   engine = NarrowUtf8(ProcessImagePath(getpid()));
    if (engine.empty()) {
        error = L"can't find " OMBRA_PRODUCT_NAME "'s folder";
        return started;
    }
    engine.replace(engine.rfind('/') + 1, std::string::npos, OMBRA_ENGINE_EXE);
    char* const argv[] = {engine.data(), nullptr};

    posix_spawn_file_actions_t files;
    posix_spawn_file_actions_init(&files);
    posix_spawn_file_actions_addopen(&files, STDIN_FILENO, "/dev/null", O_RDWR, 0);
    posix_spawn_file_actions_adddup2(&files, STDIN_FILENO, STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&files, STDIN_FILENO, STDERR_FILENO);
    posix_spawn_file_actions_addclosefrom_np(&files, STDERR_FILENO + 1);
    posix_spawnattr_t how;
    posix_spawnattr_init(&how);
    posix_spawnattr_setflags(&how, POSIX_SPAWN_SETSID);
    pid_t     pid = 0;
    const int why = posix_spawn(&pid, engine.c_str(), &files, &how, argv, environ);
    posix_spawnattr_destroy(&how);
    posix_spawn_file_actions_destroy(&files);
    if (why) {
        error = L"couldn't start " + WideFromUtf8(engine) + L" (" + WideFromUtf8(std::strerror(why)) + L")";
        return started;
    }
    started.handle_ = pidfd_open(pid, 0);
    started.pid_    = static_cast<unsigned long>(pid);
    return started;
}

EngineProcess EngineProcess::Open(unsigned long pid) {
    EngineProcess engine;
    if (pid) engine.handle_ = pidfd_open(static_cast<pid_t>(pid), 0);
    return engine;
}

EngineProcess::~EngineProcess() {
    if (handle_ >= 0) close(handle_);
}

bool EngineProcess::WaitForEnd(unsigned long timeout_ms) const {
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(until - std::chrono::steady_clock::now()).count();
        pollfd     ended{handle_, POLLIN, 0};
        const int  got = poll(&ended, 1, static_cast<int>(std::clamp<long long>(left, 0, INT_MAX)));
        if (got > 0) return true;
        if (got == 0 || errno != EINTR) return false;
    }
}

std::wstring EngineProcess::HowItEnded() const {
    int   status = 0;
    pid_t ended  = 0;
    do ended = waitpid(static_cast<pid_t>(pid_), &status, 0);
    while (ended < 0 && errno == EINTR);
    if (ended <= 0) return L"no exit code";
    return WIFSIGNALED(status) ? L"signal " + std::to_wstring(WTERMSIG(status)) : L"exit code " + std::to_wstring(WEXITSTATUS(status));
}

}  // namespace ombra::cli
