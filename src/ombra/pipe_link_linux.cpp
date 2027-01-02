#include "ombra/pipe_link.h"

#include "ombra/brand.h"
#include "ombra/log.h"
#include "ombra/paths.h"
#include "ombra/proc_linux.h"
#include "ombra/util.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstring>
#include <utility>

#include <fcntl.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace ombra {

namespace {

using Clock = std::chrono::steady_clock;

enum class Woken { kReady, kWake, kStopped, kTimeout };

// Waits until `fd` is ready for `events` or has dropped, `wake` (-1: none) or `stop` is set, or the time is up.
Woken WaitFor(int fd, short events, int stop, int wake, unsigned long timeout_ms) {
    const auto until = Clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        int wait_ms = -1;
        if (timeout_ms != WakeEvent::kForever) {
            const auto left = std::chrono::ceil<std::chrono::milliseconds>(until - Clock::now()).count();
            wait_ms         = static_cast<int>(std::clamp<long long>(left, 0, INT_MAX));
        }
        pollfd    waits[] = {{fd, events, 0}, {stop, POLLIN, 0}, {wake, POLLIN, 0}};  // poll skips a negative one
        const int ready   = poll(waits, 3, wait_ms);
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0 || waits[1].revents) return Woken::kStopped;
        if (waits[0].revents) return Woken::kReady;
        if (waits[2].revents) return Woken::kWake;
        if (wait_ms == 0) return Woken::kTimeout;
    }
}

}  // namespace

// flock belongs to the open file, so a second open in this process is refused too. The file stays: one
// removed here could be another engine's by then.
EngineInstanceLock EngineInstanceLock::Acquire() {
    EngineInstanceLock lock;
    const std::string  path = NarrowUtf8(Instance().instance_mutex);
    const int          fd   = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) {
        Log::Error("pipe: could not open %s (%s)", path.c_str(), std::strerror(errno));
        return lock;
    }
    int refused = 0;
    do refused = flock(fd, LOCK_EX | LOCK_NB);
    while (refused != 0 && errno == EINTR);
    if (refused != 0) {
        if (errno == EWOULDBLOCK) Log::Info("pipe: another " OMBRA_PRODUCT_NAME " engine instance already owns %s", path.c_str());
        else Log::Error("pipe: could not lock %s (%s)", path.c_str(), std::strerror(errno));
        close(fd);
        return lock;
    }
    lock.handle_ = fd;
    return lock;
}

void EngineInstanceLock::Release() { PipeLink::Close(std::exchange(handle_, WakeEvent::kNoHandle)); }

struct PipeLink::Io {};  // a socket needs nothing kept between calls

PipeLink::PipeLink(WakeEvent::NativeHandle connection, const StopEvent& stop)
    : connection_(connection), stop_(stop) {}

PipeLink::~PipeLink() { Close(connection_); }

void PipeLink::Close(WakeEvent::NativeHandle connection) {
    if (connection >= 0) close(connection);
}

size_t PipeLink::Read(char* to, size_t size, unsigned long timeout_ms, WakeEvent* wake, const std::function<bool()>& on_wake) {
    const auto until = Clock::now() + std::chrono::milliseconds(timeout_ms);
    while (!stop_.IsSet()) {
        const ssize_t n = recv(connection_, to, size, MSG_DONTWAIT);
        if (n >= 0) return static_cast<size_t>(n);
        if (errno == EINTR) continue;
        if (errno != EAGAIN) return 0;
        unsigned long left = timeout_ms;
        if (timeout_ms != WakeEvent::kForever) {
            const auto ms = std::chrono::ceil<std::chrono::milliseconds>(until - Clock::now()).count();
            left          = static_cast<unsigned long>(std::max<long long>(ms, 0));
        }
        switch (WaitFor(connection_, POLLIN, stop_.Native(), wake ? wake->Native() : WakeEvent::kNoHandle, left)) {
            case Woken::kReady: break;
            case Woken::kWake:
                wake->Wait(0);  // poll leaves it set
                if (!on_wake()) return 0;
                break;
            case Woken::kStopped:
            case Woken::kTimeout: return 0;
        }
    }
    return 0;
}

bool PipeLink::Write(const std::string& data, unsigned long timeout_ms) {
    size_t written = 0;
    while (written < data.size()) {
        if (stop_.IsSet()) return false;
        // Without MSG_NOSIGNAL a client that has gone would end the engine.
        const ssize_t n = send(connection_, data.data() + written, data.size() - written, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n >= 0) {
            written += static_cast<size_t>(n);
            continue;
        }
        if (errno == EINTR) continue;
        if (errno != EAGAIN || WaitFor(connection_, POLLOUT, stop_.Native(), WakeEvent::kNoHandle, timeout_ms) != Woken::kReady)
            return false;
    }
    return true;
}

std::wstring PipeLink::ClientImage(uint32_t& pid) const {
    ucred     who{};
    socklen_t size = sizeof(who);
    pid            = 0;
    if (getsockopt(connection_, SOL_SOCKET, SO_PEERCRED, &who, &size) != 0 || who.pid <= 0) return {};
    pid = static_cast<uint32_t>(who.pid);
    return ProcessImagePath(who.pid);
}

bool PipeListener::Open() {
    const std::string path = NarrowUtf8(Instance().pipe_name);
    sockaddr_un       at{};
    at.sun_family = AF_UNIX;
    if (path.size() >= sizeof(at.sun_path)) {
        Log::Error("pipe: %s is too long a path for a socket", path.c_str());
        return false;
    }
    std::memcpy(at.sun_path, path.c_str(), path.size() + 1);
    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    // The socket's own mode is the file's (less the umask) from the moment bind makes it.
    bool ok = fd >= 0 && fchmod(fd, 0600) == 0;
    if (ok) {
        unlink(path.c_str());  // one left by an engine that died: the lock says none is running
        ok = bind(fd, reinterpret_cast<const sockaddr*>(&at), sizeof(at)) == 0 && listen(fd, SOMAXCONN) == 0;
    }
    if (!ok) {
        Log::Error("pipe: could not listen on %s (%s)", path.c_str(), std::strerror(errno));
        PipeLink::Close(fd);
        return false;
    }
    handle_ = fd;
    return true;
}

void PipeListener::Close() {
    if (handle_ < 0) return;
    unlink(NarrowUtf8(Instance().pipe_name).c_str());
    PipeLink::Close(std::exchange(handle_, WakeEvent::kNoHandle));
}

WakeEvent::NativeHandle PipeListener::Accept(const StopEvent& stop) {
    bool told = false;
    while (!stop.IsSet()) {
        const int fd = accept4(handle_, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
        if (fd >= 0) {
            // The file's mode already keeps other users out; root passes any mode.
            ucred     who{};
            socklen_t size = sizeof(who);
            if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &who, &size) == 0 && who.uid == geteuid()) return fd;
            Log::Warn("pipe: refused a client of user %u", static_cast<unsigned>(who.uid));
            close(fd);
        } else if (errno == EAGAIN) {
            WaitFor(handle_, POLLIN, stop.Native(), WakeEvent::kNoHandle, WakeEvent::kForever);
        } else if (errno == EMFILE || errno == ENFILE || errno == ENOBUFS || errno == ENOMEM) {
            // The client still waits, so the socket stays ready: without a pause this would spin until
            // something is freed. 100 ms is a guess, not measured.
            if (!std::exchange(told, true)) Log::Warn("pipe: could not take a client (%s)", std::strerror(errno));
            WaitFor(-1, 0, stop.Native(), WakeEvent::kNoHandle, 100);
        } else if (errno != EINTR && errno != ECONNABORTED && errno != EPROTO && errno != EPERM) {
            Log::Error("pipe: accept failed (%s)", std::strerror(errno));
            return WakeEvent::kNoHandle;
        }
    }
    return WakeEvent::kNoHandle;
}

bool IsSiblingImage(const std::wstring& exe, const wchar_t* name) {
    if (exe.empty()) return false;
    std::string self = NarrowUtf8(ProcessImagePath(getpid()));
    if (self.empty()) return false;
    self.erase(self.rfind('/') + 1);
    struct stat want{}, got{};
    return stat((self + NarrowUtf8(name)).c_str(), &want) == 0 && stat(NarrowUtf8(exe).c_str(), &got) == 0 &&
           want.st_dev == got.st_dev && want.st_ino == got.st_ino;
}

}  // namespace ombra
