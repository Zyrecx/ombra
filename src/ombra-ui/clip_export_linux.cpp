#include "ombra-ui/clip_export.h"
#include "ombra-ui/draw_gpu_linux.h"

#include "ombra/util.h"

#include <cerrno>
#include <csignal>
#include <system_error>
#include <thread>
#include <utility>

#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/eventfd.h>
#include <sys/wait.h>
#include <unistd.h>
extern "C" {  // some glibc versions leave it out of the header, and the link fails
#include <sys/pidfd.h>
}

namespace ombra_ui {

namespace {

// What the export finds its ends as, after its input, output and errors.
constexpr int kCancelFd = 3, kOverlayFd = 4;

struct Fd {
    int fd = -1;
    Fd() = default;
    // Above every number the export gets, so handing one over can't close another first.
    explicit Fd(int from) : fd(from < 0 ? -1 : fcntl(from, F_DUPFD_CLOEXEC, kOverlayFd + 1)) {
        const int error = errno;
        if (from >= 0) close(from);
        errno = error;
    }
    Fd(Fd&& other) noexcept : fd(std::exchange(other.fd, -1)) {}
    Fd& operator=(Fd&& other) noexcept {
        std::swap(fd, other.fd);
        return *this;
    }
    ~Fd() {
        if (fd >= 0) close(fd);
    }
    explicit operator bool() const { return fd >= 0; }
};

bool MakePipe(Fd& read, Fd& write) {
    int ends[2];
    if (pipe2(ends, O_CLOEXEC) != 0) return false;
    read  = Fd(ends[0]);
    write = Fd(ends[1]);
    return read && write;
}

std::string Failed(const char* what, int error) {
    return std::string(what) + " failed (" + std::generic_category().message(error) + ")";
}

}  // namespace

struct ClipExportControl::Impl {
    Fd cancel;   // an eventfd: readable = stop
    Fd overlay;  // the pipe's write end, never written: closing it says the overlay has closed
};
ClipExportControl::ClipExportControl(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
ClipExportControl::~ClipExportControl() = default;
void ClipExportControl::Stop() { eventfd_write(impl_->cancel.fd, 1); }

struct ClipExportOutput::Impl {
    Fd                 read;
    pid_t              pid = 0;
    std::optional<int> status;  // once it has ended

    void Wait() {
        int now = 0;
        while (!status) {
            if (waitpid(pid, &now, 0) == pid) status = now;
            else if (errno != EINTR) break;
        }
    }
};
ClipExportOutput::ClipExportOutput(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
ClipExportOutput::~ClipExportOutput() {
    impl_->read = Fd();  // first: an export still writing must not wait for a reader
    impl_->Wait();       // or it stays in the process table for as long as this program runs
}

size_t ClipExportOutput::Read(char* to, size_t size) {
    ssize_t got = 0;
    do got = read(impl_->read.fd, to, size);
    while (got < 0 && errno == EINTR);
    return got > 0 ? static_cast<size_t>(got) : 0;
}

std::string ClipExportOutput::HowItEnded() {
    // Its output is closed, so it is on its way out.
    if (const Fd process{pidfd_open(impl_->pid, 0)}) {
        pollfd ended{process.fd, POLLIN, 0};
        if (poll(&ended, 1, 5000) == 0) return "still running";
    }
    impl_->Wait();
    if (!impl_->status) return "no exit code";
    const int status = *impl_->status;
    return WIFSIGNALED(status) ? "signal " + std::to_string(WTERMSIG(status)) : "exit code " + std::to_string(WEXITSTATUS(status));
}

ClipExportStart StartClipExport(const std::wstring& program, std::vector<std::wstring> args) {
    ClipExportStart start;
    Fd              read, write, overlay_read, overlay_write;
    Fd              cancel(eventfd(0, EFD_CLOEXEC));
    if (!cancel || !MakePipe(read, write) || !MakePipe(overlay_read, overlay_write)) {
        start.error = Failed("the pipe to it", errno);
        return start;
    }
    args.insert(args.begin(), program);
    for (const auto& [name, fd] : {std::pair{L"--cancel", kCancelFd}, std::pair{L"--overlay", kOverlayFd}}) {
        args.push_back(name);
        args.push_back(std::to_wstring(fd));
    }
    std::vector<std::string> narrow;
    for (const std::wstring& arg : args) narrow.push_back(ombra::NarrowUtf8(arg));
    std::vector<char*> argv;
    for (std::string& arg : narrow) argv.push_back(arg.data());
    argv.push_back(nullptr);

    posix_spawn_file_actions_t files;
    posix_spawn_file_actions_init(&files);
    posix_spawn_file_actions_addopen(&files, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&files, write.fd, STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&files, cancel.fd, kCancelFd);
    posix_spawn_file_actions_adddup2(&files, overlay_read.fd, kOverlayFd);
    posix_spawn_file_actions_addclosefrom_np(&files, kOverlayFd + 1);
    posix_spawnattr_t how;
    posix_spawnattr_init(&how);
    // Its own session: the terminal this was started from doesn't end it. With SIGPIPE held back, a line
    // written after the overlay has gone is an error it ignores and not its end.
    posix_spawnattr_setflags(&how, POSIX_SPAWN_SETSID | POSIX_SPAWN_SETSIGMASK);
    sigset_t held;
    sigemptyset(&held);
    sigaddset(&held, SIGPIPE);
    posix_spawnattr_setsigmask(&how, &held);
    pid_t     pid   = 0;
    int       error = 0;
    const std::vector<char*> environment = ChildEnvironment();
    // A program starts at the priority of the thread that starts it, and a thread that lowered its own can't
    // raise it again: so one made for this.
    std::thread([&] {
        [[maybe_unused]] const int now = nice(5);  // on Linux only this thread's
        error = posix_spawn(&pid, narrow.front().c_str(), &files, &how, argv.data(), environment.data());
    }).join();
    posix_spawnattr_destroy(&how);
    posix_spawn_file_actions_destroy(&files);
    if (error) {
        start.error = Failed("posix_spawn", error);
        return start;
    }
    start.control.reset(new ClipExportControl(std::unique_ptr<ClipExportControl::Impl>(
        new ClipExportControl::Impl{std::move(cancel), std::move(overlay_write)})));
    start.output.reset(new ClipExportOutput(
        std::unique_ptr<ClipExportOutput::Impl>(new ClipExportOutput::Impl{std::move(read), pid, {}})));
    return start;
}

}  // namespace ombra_ui
