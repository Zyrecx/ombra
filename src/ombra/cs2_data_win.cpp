#include <winsock2.h>
#include <ws2tcpip.h>

#include "ombra/cs2_data_platform.h"

#include "ombra/util.h"

namespace ombra::cs2_data_detail {

const uint16_t kFirstPort = 39730;  // Windows hands out 49152 and up

// Winsock for as long as it lives: nothing else in the engine uses it.
struct LoopbackPort::Impl {
    WSADATA   data{};
    const int start = WSAStartup(MAKEWORD(2, 2), &data);
    SOCKET    s     = INVALID_SOCKET;

    void Close() {
        if (s != INVALID_SOCKET) closesocket(s);
        s = INVALID_SOCKET;
    }
    ~Impl() {
        Close();
        if (start == 0) WSACleanup();
    }

    // 0 or the Winsock error.
    int Bind(uint16_t port) {
        if (start != 0) return start;
        s = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
        if (s == INVALID_SOCKET) return WSAGetLastError();
        const BOOL on = TRUE;
        if (setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&on), sizeof(on)) != 0)
            return WSAGetLastError();
        sockaddr_in at{};
        at.sin_family      = AF_INET;
        at.sin_port        = htons(port);
        at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        return bind(s, reinterpret_cast<const sockaddr*>(&at), sizeof(at)) == 0 ? 0 : WSAGetLastError();
    }
};

LoopbackPort::LoopbackPort() : impl_(std::make_unique<Impl>()) {}
LoopbackPort::~LoopbackPort() = default;

LoopbackPort::Opened LoopbackPort::Open(uint16_t port) {
    impl_->Close();
    error_ = impl_->Bind(port);
    if (error_ == 0) return Opened::kYes;
    impl_->Close();
    return error_ == WSAEADDRINUSE || error_ == WSAEACCES ? Opened::kTaken : Opened::kFailed;
}

uint16_t LoopbackPort::Number() const {
    sockaddr_in at{};
    int         size = sizeof(at);
    return getsockname(impl_->s, reinterpret_cast<sockaddr*>(&at), &size) == 0 ? ntohs(at.sin_port) : uint16_t{0};
}

bool LoopbackPort::HandOver(uint32_t pid, std::string& socket, std::string& error) {
    WSAPROTOCOL_INFOW info{};
    if (listen(impl_->s, 8) != 0 || WSADuplicateSocketW(impl_->s, pid, &info) != 0) {
        error = "couldn't listen for Counter-Strike 2 (error " + std::to_string(WSAGetLastError()) + ")";
        return false;
    }
    socket = HexOf(&info, sizeof(info));
    return true;  // that process has its own handle to the socket now; this one closes
}

}  // namespace ombra::cs2_data_detail
