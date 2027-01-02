#include "ombra/cs2_data_platform.h"

#include <cerrno>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

namespace ombra::cs2_data_detail {

const uint16_t kFirstPort = 29730;  // Linux hands out 32768 and up; Steam and its games use 27000 to 27100

struct LoopbackPort::Impl {
    int fd = -1;

    void Close() {
        if (fd >= 0) close(fd);
        fd = -1;
    }
    ~Impl() { Close(); }

    // 0 or errno.
    int Listen(uint16_t port) {
        fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) return errno;
        // Else the port is refused for a minute after a connection to it ended. It also lets two programs bind
        // one port, until one listens: so this listens at once, and the other's bind or listen fails.
        const int on = 1;
        if (port != 0 && setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)) != 0) return errno;
        sockaddr_in at{};
        at.sin_family      = AF_INET;
        at.sin_port        = htons(port);
        at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (bind(fd, reinterpret_cast<const sockaddr*>(&at), sizeof(at)) != 0) return errno;
        return listen(fd, 8) == 0 ? 0 : errno;
    }
};

LoopbackPort::LoopbackPort() : impl_(std::make_unique<Impl>()) {}
LoopbackPort::~LoopbackPort() = default;

LoopbackPort::Opened LoopbackPort::Open(uint16_t port) {
    impl_->Close();
    error_ = impl_->Listen(port);
    if (error_ == 0) return Opened::kYes;
    impl_->Close();
    return error_ == EADDRINUSE ? Opened::kTaken : Opened::kFailed;
}

uint16_t LoopbackPort::Number() const {
    sockaddr_in at{};
    socklen_t   size = sizeof(at);
    return getsockname(impl_->fd, reinterpret_cast<sockaddr*>(&at), &size) == 0 ? ntohs(at.sin_port) : uint16_t{0};
}

// A descriptor means nothing in another process: it has to be sent over the add-on's connection, which can't
// carry one yet.
bool LoopbackPort::HandOver(uint32_t, std::string&, std::string& error) {
    error = "add-ons can't read Counter-Strike 2's match data on Linux yet";
    return false;
}

}  // namespace ombra::cs2_data_detail
