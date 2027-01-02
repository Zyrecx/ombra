#include "support/raw_pipe.h"

#include "ombra/paths.h"
#include "ombra/util.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>

#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace ombra::test {

namespace {

using Clock = std::chrono::steady_clock;

// Until something can be read or the server has gone; false when the time is up first.
bool WaitReadable(int fd, Clock::time_point until) {
    for (;;) {
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(until - Clock::now()).count();
        pollfd     wait{fd, POLLIN, 0};
        const int  ready = poll(&wait, 1, static_cast<int>(std::max<long long>(left, 0)));
        if (ready > 0) return true;
        if (ready == 0 || errno != EINTR) return false;
    }
}

}  // namespace

uint32_t ThisProcessId() { return static_cast<uint32_t>(getpid()); }

RawPipeClient::RawPipeClient() {
    const std::string path = NarrowUtf8(Instance().pipe_name);
    sockaddr_un       to{};
    to.sun_family = AF_UNIX;
    if (path.size() >= sizeof(to.sun_path)) return;
    std::memcpy(to.sun_path, path.c_str(), path.size() + 1);
    const auto until = Clock::now() + std::chrono::seconds(2);
    for (;;) {
        const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) return;
        if (connect(fd, reinterpret_cast<const sockaddr*>(&to), sizeof(to)) == 0) {
            end_ = fd;
            return;
        }
        const int why = errno;
        close(fd);
        if ((why != ENOENT && why != ECONNREFUSED && why != EINTR) || Clock::now() >= until) return;
        usleep(10'000);
    }
}

void RawPipeClient::CloseEnd(End end) { close(end); }

void RawPipeClient::Close() {
    if (Connected()) CloseEnd(end_);
    end_ = WakeEvent::kNoHandle;
}

bool RawPipeClient::WriteRaw(const std::string& data) {
    size_t sent = 0;
    while (sent < data.size()) {
        const ssize_t n = send(end_, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
        if (n >= 0) sent += static_cast<size_t>(n);
        else if (errno != EINTR) return false;
    }
    return true;
}

JsonValue RawPipeClient::Receive(unsigned long timeout_ms) {
    const auto until = Clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        const size_t nl = pending_.find('\n');
        if (nl != std::string::npos) {
            const std::string line = pending_.substr(0, nl);
            pending_.erase(0, nl + 1);
            try {
                return ParseJson(line);
            } catch (const std::string&) {
                return {};
            }
        }
        if (!WaitReadable(end_, until)) return {};
        char          buf[256];
        const ssize_t n = recv(end_, buf, sizeof(buf), 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return {};
        pending_.append(buf, static_cast<size_t>(n));
    }
}

bool RawPipeClient::ServerClosed(unsigned long timeout_ms) {
    const auto until = Clock::now() + std::chrono::milliseconds(timeout_ms);
    do {
        char          byte;
        const ssize_t n = recv(end_, &byte, 1, MSG_PEEK | MSG_DONTWAIT);
        if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) return true;
        usleep(5'000);  // unread bytes keep the socket readable, so poll can't wait for the end behind them
    } while (Clock::now() < until);
    return false;
}

HandedOver::HandedOver() {
    int ends[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends) != 0) return;
    server = ends[0];
    client = ends[1];
}

}  // namespace ombra::test
