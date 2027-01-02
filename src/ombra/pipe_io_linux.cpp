// The engine's pipe on Linux: a Unix stream socket in the user's private runtime folder (paths.h).
#include "ombra/pipe_io.h"

#include "ombra/paths.h"
#include "ombra/util.h"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstring>

#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace ombra {

namespace {

// Waits until `fd` (-1: nothing) is ready for `events` or has dropped. False: the time is up, or `stop`.
bool WaitFor(int fd, short events, const Deadline& deadline, int stop) {
    pollfd waits[] = {{fd, events, 0}, {stop, POLLIN, 0}};  // poll skips a negative one
    for (;;) {
        const unsigned long left = deadline.Left();
        const int timeout = left == kNoTimeLimit ? -1 : static_cast<int>(std::min<unsigned long>(left, INT_MAX));
        const int ready   = poll(waits, 2, timeout);
        if (ready > 0) return waits[0].revents != 0;
        if (ready < 0 && errno != EINTR) return false;
        if (ready == 0 && deadline.Left() == 0) return false;
    }
}

}  // namespace

// A shared lock is refused only while an engine holds its own. Held for a moment here, it could refuse an
// engine just starting, which tries again (engine.cpp).
bool EngineInstanceRunning() {
    const int fd = open(NarrowUtf8(Instance().instance_mutex).c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    int refused = 0;
    do refused = flock(fd, LOCK_SH | LOCK_NB);
    while (refused != 0 && errno == EINTR);
    const bool running = refused != 0 && errno == EWOULDBLOCK;
    close(fd);
    return running;
}

struct StopSignal::Impl {
    int fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);  // never read, so once set it stays so
};
StopSignal::StopSignal() : impl_(std::make_unique<Impl>()) {}
StopSignal::~StopSignal() {
    if (impl_->fd >= 0) close(impl_->fd);
}
bool StopSignal::Ok() const { return impl_->fd >= 0; }
void StopSignal::Set() { eventfd_write(impl_->fd, 1); }
bool StopSignal::Wait(unsigned long timeout_ms) const {
    pollfd         wait{impl_->fd, POLLIN, 0};
    const Deadline deadline(timeout_ms);
    WaitFor(-1, 0, deadline, impl_->fd);
    return poll(&wait, 1, 0) > 0;
}

struct EnginePipe::Impl {
    int fd = -1;
};
EnginePipe::EnginePipe() : impl_(std::make_unique<Impl>()) {}
EnginePipe::~EnginePipe() { Close(); }

void EnginePipe::Close() {
    if (impl_->fd >= 0) close(impl_->fd);
    impl_->fd = -1;
}

bool EnginePipe::IsOpen() const { return impl_->fd >= 0; }

EnginePipe::Opened EnginePipe::Open(OsError* error) {
    Close();
    const auto failed = [&](int why) {
        if (error) *error = why;
        // No file: no engine has started. Refused: the file of one that is gone. A full queue is EAGAIN.
        if (why == ENOENT || why == ECONNREFUSED) return Opened::Absent;
        return why == EAGAIN ? Opened::Busy : Opened::Failed;
    };
    const std::string path = NarrowUtf8(Instance().pipe_name);
    sockaddr_un       to{};
    to.sun_family = AF_UNIX;
    if (path.size() >= sizeof(to.sun_path)) return failed(ENAMETOOLONG);
    std::memcpy(to.sun_path, path.c_str(), path.size() + 1);
    // Not blocking: with the engine's queue full, connect would wait for as long as that lasts.
    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return errno == EAGAIN ? failed(ENOBUFS) : failed(errno);
    if (connect(fd, reinterpret_cast<const sockaddr*>(&to), sizeof(to)) != 0) {
        const int why = errno;
        close(fd);
        return failed(why);
    }
    impl_->fd = fd;
    return Opened::Yes;
}

unsigned long EnginePipe::EnginePid() const {
    ucred     who{};  // whoever called listen()
    socklen_t size = sizeof(who);
    return IsOpen() && getsockopt(impl_->fd, SOL_SOCKET, SO_PEERCRED, &who, &size) == 0 && who.pid > 0
               ? static_cast<unsigned long>(who.pid) : 0;
}

void EnginePipe::WaitToRetry(Opened) { usleep(20'000); }  // nothing tells when a socket starts to listen

bool EnginePipe::Write(const std::string& data, unsigned long timeout_ms, const StopSignal* stop) {
    const Deadline deadline(timeout_ms);
    size_t         sent = 0;
    while (sent < data.size()) {
        // Without MSG_NOSIGNAL an engine that has gone would end this program.
        const ssize_t n = send(impl_->fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n >= 0) {
            sent += static_cast<size_t>(n);
            // An engine that reads a little at a time must not outlast either.
            if (sent < data.size() && (deadline.Left() == 0 || (stop && stop->Wait(0)))) return false;
        } else if (errno == EINTR) continue;
        else if (errno != EAGAIN || !WaitFor(impl_->fd, POLLOUT, deadline, stop ? stop->impl_->fd : -1)) return false;
    }
    return true;
}

size_t EnginePipe::Read(char* to, size_t size, unsigned long timeout_ms, const StopSignal* stop) {
    const Deadline deadline(timeout_ms);
    for (;;) {
        // Before any wait: what has arrived counts, also with no time left or from an engine that has gone.
        const ssize_t n = recv(impl_->fd, to, size, MSG_DONTWAIT);
        if (n >= 0) return static_cast<size_t>(n);
        if (errno == EINTR) continue;
        if (errno != EAGAIN || !WaitFor(impl_->fd, POLLIN, deadline, stop ? stop->impl_->fd : -1)) return 0;
    }
}

}  // namespace ombra
