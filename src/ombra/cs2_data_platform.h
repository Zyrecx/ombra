// The socket CS2 posts to, where the systems differ: cs2_data_win.cpp and cs2_data_linux.cpp each answer it.
#pragma once

#include <cstdint>
#include <memory>
#include <string>

namespace ombra::cs2_data_detail {

// The first port to try for an add-on: below the ones the system hands out by itself, so one is rarely taken.
extern const uint16_t kFirstPort;

// A port on 127.0.0.1, for this program alone while it lives.
class LoopbackPort {
public:
    LoopbackPort();
    ~LoopbackPort();
    LoopbackPort(const LoopbackPort&)            = delete;
    LoopbackPort& operator=(const LoopbackPort&) = delete;

    enum class Opened { kYes, kTaken, kFailed };  // kTaken: another program has it
    // Gives back the port it had, then takes `port`; 0 is one the system picks.
    Opened   Open(uint16_t port);
    uint16_t Number() const;                  // the open port's; 0 when that can't be told
    int      error() const { return error_; }  // the system's, of an Open that wasn't kYes

    // Gives process `pid` its own listening socket for the open port; `socket` is what it opens it with. False
    // with `error` (one sentence) when it can't.
    bool HandOver(uint32_t pid, std::string& socket, std::string& error);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    int                   error_ = 0;
};

}  // namespace ombra::cs2_data_detail
