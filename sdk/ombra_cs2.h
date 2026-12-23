// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Ombra contributors
//
// ombra_cs2.h: Counter-Strike 2's live match data (Valve's Game State Integration) for an Ombra
// add-on with scope "cs2_data". Use it beside ombra.h; links ws2_32.lib (MSVC picks it up from the
// pragma below). Include it before any <windows.h> of your own made without WIN32_LEAN_AND_MEAN.
//
//     ombra::Cs2Data cs2;
//     if (!cs2.Open(ombra)) return 1;            // ombra: your Connection, after Hello
//     ombra::Json state, event;
//     for (;;) {
//         if (cs2.Next(state, 500)) {
//             const ombra::Json& me = state["player"];
//             // ...me["state"]["round_kills"], state["round"]["phase"]...
//         }
//         while (ombra.PollEvent(event))
//             if (event["event"].String() == "stopping") return 0;
//         if (!ombra.ErrorCode().empty()) return 0;
//     }
//
// Ombra puts the config file CS2 needs in its folder and opens the port; CS2 posts to your add-on
// directly. CS2 reads that file when it starts, so nothing comes from a CS2 that was already
// running when the user allowed your add-on.
#pragma once

#include "ombra.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#if defined(_MSC_VER)
#pragma comment(lib, "ws2_32.lib")
#endif

#include <cstring>

namespace ombra {

class Cs2Data {
public:
    Cs2Data() = default;
    ~Cs2Data() { Close(); }
    Cs2Data(const Cs2Data&)            = delete;
    Cs2Data& operator=(const Cs2Data&) = delete;

    // Asks Ombra for the port CS2 posts to; once per run. False when there is none: the
    // connection's ErrorCode() and ErrorMessage() say why (CS2 isn't installed, another program
    // took the port).
    bool Open(Connection& ombra) {
        Close();
        const Json reply = ombra.Request("cs2_data");
        if (!Connection::Ok(reply)) return false;
        WSAPROTOCOL_INFOW info{};
        if (!FromHex(reply["socket"].String(), &info, sizeof(info))) return false;
        token_ = reply["token"].String();
        WSADATA data{};
        if (token_.empty() || WSAStartup(MAKEWORD(2, 2), &data) != 0) return false;
        started_  = true;
        listener_ = WSASocketW(FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, &info, 0, WSA_FLAG_OVERLAPPED);
        u_long on = 1;
        if (listener_ != INVALID_SOCKET && ioctlsocket(listener_, FIONBIO, &on) == 0) return true;
        Close();
        return false;
    }

    // CS2's next post, waiting at most `timeout_ms` for it. It posts when something changed, and
    // every 10 seconds when nothing did, always the whole state: compare it with the one before.
    // False when none came. Posts without CS2's token (another program's) are refused.
    bool Next(Json& state, DWORD timeout_ms) {
        const ULONGLONG end  = GetTickCount64() + timeout_ms;
        bool            last = false;
        while (listener_ != INVALID_SOCKET) {
            for (size_t i = 0; i < peers_.size();) {
                bool got = false;
                if (!Take(peers_[i], state, got)) {
                    closesocket(peers_[i].socket);
                    peers_.erase(peers_.begin() + static_cast<std::ptrdiff_t>(i));
                    continue;
                }
                if (got) return true;
                ++i;
            }
            if (last) return false;
            const ULONGLONG now = GetTickCount64();
            last                = now >= end;
            if (!Wait(last ? 0 : static_cast<INT>(end - now))) return false;
        }
        Sleep(timeout_ms);  // not open: a loop around this doesn't spin
        return false;
    }

    void Close() {
        for (const Peer& p : peers_) closesocket(p.socket);
        peers_.clear();
        if (listener_ != INVALID_SOCKET) closesocket(listener_);
        listener_ = INVALID_SOCKET;
        if (started_) WSACleanup();
        started_ = false;
    }

private:
    static constexpr size_t kMaxPeers = 8;
    static constexpr size_t kMaxHead  = 16 * 1024;
    static constexpr size_t kMaxBody  = 256 * 1024;

    struct Peer {
        SOCKET      socket = INVALID_SOCKET;
        std::string data;               // what came and isn't used yet
        bool        continued = false;  // "100 Continue" sent for the request in `data`
        bool        ended     = false;  // it sends nothing more
    };

    static bool FromHex(const std::string& text, void* out, size_t size) {
        if (text.size() != size * 2) return false;
        for (size_t i = 0; i < size; ++i) {
            unsigned   byte = 0;
            const auto r    = std::from_chars(text.data() + i * 2, text.data() + i * 2 + 2, byte, 16);
            if (r.ec != std::errc() || r.ptr != text.data() + i * 2 + 2) return false;
            static_cast<unsigned char*>(out)[i] = static_cast<unsigned char>(byte);
        }
        return true;
    }

    // Answers are a few bytes: one that doesn't fit the socket's buffer means a peer that isn't
    // reading, which is dropped.
    static bool Answer(SOCKET s, const char* text) {
        const int size = static_cast<int>(std::strlen(text));
        return send(s, text, size, 0) == size;
    }

    // A header's value in `head` ("POST / HTTP/1.1\r\nName: value\r\n..."), whatever its case.
    static std::string Header(std::string_view head, std::string_view name) {
        for (size_t at = head.find("\r\n"); at != std::string_view::npos; at = head.find("\r\n", at)) {
            at += 2;
            const std::string_view line = head.substr(at, head.find("\r\n", at) - at);
            if (line.size() <= name.size() || line[name.size()] != ':' ||
                _strnicmp(line.data(), name.data(), name.size()) != 0)
                continue;
            size_t from = name.size() + 1, to = line.size();
            while (from < to && (line[from] == ' ' || line[from] == '\t')) ++from;
            while (to > from && (line[to - 1] == ' ' || line[to - 1] == '\t')) --to;
            return std::string(line.substr(from, to - from));
        }
        return {};
    }

    // The first whole request in `p`'s data: `got` when it is a state of CS2's. False: drop it.
    bool Take(Peer& p, Json& state, bool& got) {
        const size_t head_end = p.data.find("\r\n\r\n");
        if (head_end == std::string::npos) return !p.ended && p.data.size() <= kMaxHead;
        if (head_end > kMaxHead) return false;
        const std::string_view head   = std::string_view(p.data).substr(0, head_end);
        const std::string      length = Header(head, "Content-Length");
        size_t                 size   = 0;
        const auto             r      = std::from_chars(length.data(), length.data() + length.size(), size);
        if (length.empty() || r.ec != std::errc() || r.ptr != length.data() + length.size() || size > kMaxBody) {
            Answer(p.socket, "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            return false;
        }
        const size_t total = head_end + 4 + size;
        if (p.data.size() < total) {
            if (p.ended) return false;
            if (!p.continued && _stricmp(Header(head, "Expect").c_str(), "100-continue") == 0) {
                p.continued = true;
                return Answer(p.socket, "HTTP/1.1 100 Continue\r\n\r\n");
            }
            return true;
        }
        Json body;
        if (!Json::Parse(std::string_view(p.data).substr(head_end + 4, size), body) ||
            body["auth"]["token"].String() != token_) {
            Answer(p.socket, "HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            return false;
        }
        p.data.erase(0, total);
        p.continued = false;
        state       = std::move(body);
        got         = true;
        // One that is gone by now is found out at the next read; its state is good all the same.
        Answer(p.socket, "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
        return true;
    }

    // Reads what arrives within `timeout_ms`; false when nothing did.
    bool Wait(INT timeout_ms) {
        std::vector<WSAPOLLFD> fds;
        fds.push_back({listener_, POLLRDNORM, 0});
        for (const Peer& p : peers_) fds.push_back({p.socket, POLLRDNORM, 0});
        const int ready = WSAPoll(fds.data(), static_cast<ULONG>(fds.size()), timeout_ms);
        if (ready < 0) Sleep(static_cast<DWORD>(timeout_ms));
        if (ready <= 0) return false;
        for (size_t i = 0; i < peers_.size(); ++i) {
            if (!fds[i + 1].revents) continue;
            char      buf[16 * 1024];
            const int n = recv(peers_[i].socket, buf, sizeof(buf), 0);
            if (n > 0) peers_[i].data.append(buf, static_cast<size_t>(n));
            else if (n == 0 || WSAGetLastError() != WSAEWOULDBLOCK) peers_[i].ended = true;
        }
        if (fds[0].revents) {
            const SOCKET s = accept(listener_, nullptr, nullptr);
            if (s != INVALID_SOCKET) {
                u_long on = 1;
                ioctlsocket(s, FIONBIO, &on);
                if (peers_.size() >= kMaxPeers) {  // the oldest: CS2 keeps one or two
                    closesocket(peers_.front().socket);
                    peers_.erase(peers_.begin());
                }
                Peer p;
                p.socket = s;
                peers_.push_back(std::move(p));
            }
        }
        return true;
    }

    bool              started_  = false;
    SOCKET            listener_ = INVALID_SOCKET;
    std::string       token_;
    std::vector<Peer> peers_;
};

}  // namespace ombra
