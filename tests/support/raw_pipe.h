// A client on the instance's pipe (Windows) or socket (Linux) with nothing of Ombra's own clients in it, so
// the server's tests meet the real connection. raw_pipe_win.cpp and raw_pipe_linux.cpp each do the system's part.
#pragma once

#include "ombra/json.h"
#include "ombra/wake_event.h"

#include <cstdint>
#include <string>

namespace ombra::test {

uint32_t ThisProcessId();

class RawPipeClient {
public:
    using End = WakeEvent::NativeHandle;

    RawPipeClient();  // connects to the instance's server, trying for 2 s
    // Takes a client end someone else opened (a handed-over add-on connection).
    explicit RawPipeClient(End adopt) : end_(adopt) {}
    ~RawPipeClient() { Close(); }
    RawPipeClient(const RawPipeClient&) = delete;
    RawPipeClient& operator=(const RawPipeClient&) = delete;

    static void CloseEnd(End end);

    bool Connected() const { return end_ != WakeEvent::kNoHandle; }
    void Close();
    bool WriteRaw(const std::string& data);  // blocks until the server has taken it all or has gone
    bool Send(const JsonValue& message) { return WriteRaw(WriteJsonCompact(message) + "\n"); }
    // One response line, or a Null value on timeout, disconnect or unparseable JSON.
    JsonValue Receive(unsigned long timeout_ms = 2000);
    bool ServerClosed(unsigned long timeout_ms = 2000);  // true once the server has closed its end

private:
    End         end_ = WakeEvent::kNoHandle;
    std::string pending_;  // read already, but of a later response: two can arrive in one read
};

// A connected private pair like an add-on's: the server's end for ServeAddon, the client's for the test,
// which plays the add-on.
struct HandedOver {
    HandedOver();
    RawPipeClient::End server = WakeEvent::kNoHandle;
    RawPipeClient::End client = WakeEvent::kNoHandle;
};

}  // namespace ombra::test
