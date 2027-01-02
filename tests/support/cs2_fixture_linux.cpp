#include "support/cs2_fixture.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

namespace ombra::test {

PortHolder::PortHolder(uint16_t port) {
    const int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    socket_      = static_cast<uintptr_t>(fd);
    const int on = 1;  // as servers do, and as Ombra does: the port is still this one's
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    sockaddr_in at{};
    at.sin_family      = AF_INET;
    at.sin_port        = htons(port);
    at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ok = bind(fd, reinterpret_cast<const sockaddr*>(&at), sizeof(at)) == 0 && listen(fd, 1) == 0;
}

PortHolder::~PortHolder() { close(static_cast<int>(socket_)); }

}  // namespace ombra::test
