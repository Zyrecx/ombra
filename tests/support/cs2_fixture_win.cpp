#include "support/cs2_fixture.h"

#include <winsock2.h>
#include <windows.h>

#include <cstdlib>

namespace ombra::test {

namespace {

sockaddr_in Loopback(uint16_t port) {
    sockaddr_in at{};
    at.sin_family      = AF_INET;
    at.sin_port        = htons(port);
    at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return at;
}

}  // namespace

Cs2Client::Cs2Client() : socket_(INVALID_SOCKET) {
    WSADATA data;
    WSAStartup(MAKEWORD(2, 2), &data);
}

Cs2Client::~Cs2Client() {
    Close();
    WSACleanup();
}

void Cs2Client::Close() {
    if (socket_ != INVALID_SOCKET) closesocket(socket_);
    socket_ = INVALID_SOCKET;
    data_.clear();
}

bool Cs2Client::Connect(uint16_t port) {
    const ULONGLONG   end = GetTickCount64() + 10000;
    const sockaddr_in at  = Loopback(port);
    do {
        Close();
        socket_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (connect(socket_, reinterpret_cast<const sockaddr*>(&at), sizeof(at)) == 0) {
            const DWORD wait = 5000;
            setsockopt(socket_, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&wait), sizeof(wait));
            const BOOL now = TRUE;  // split posts arrive split
            setsockopt(socket_, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&now), sizeof(now));
            return true;
        }
        Sleep(20);
    } while (GetTickCount64() < end);
    Close();
    return false;
}

bool Cs2Client::Send(const std::string& bytes) {
    size_t sent = 0;
    while (sent < bytes.size()) {
        const int n = send(socket_, bytes.data() + sent, static_cast<int>(bytes.size() - sent), 0);
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

int Cs2Client::Answer() {
    for (;;) {
        const size_t end = data_.find("\r\n\r\n");  // no answer has a body
        if (end != std::string::npos) {
            const int status = data_.rfind("HTTP/1.1 ", 0) == 0 ? std::atoi(data_.c_str() + 9) : -1;
            data_.erase(0, end + 4);
            return status;
        }
        char      buf[1024];
        const int n = recv(socket_, buf, sizeof(buf), 0);
        if (n <= 0) return 0;
        data_.append(buf, static_cast<size_t>(n));
    }
}

bool Cs2Client::Closed() {
    char      buf[16];
    const int n = recv(socket_, buf, sizeof(buf), 0);
    return n == 0 || (n < 0 && WSAGetLastError() != WSAETIMEDOUT);
}

PortHolder::PortHolder(uint16_t port) {
    WSADATA data;
    WSAStartup(MAKEWORD(2, 2), &data);
    socket_                = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    const sockaddr_in at   = Loopback(port);
    ok = bind(socket_, reinterpret_cast<const sockaddr*>(&at), sizeof(at)) == 0 && listen(socket_, 1) == 0;
}

PortHolder::~PortHolder() {
    closesocket(socket_);
    WSACleanup();
}

}  // namespace ombra::test
