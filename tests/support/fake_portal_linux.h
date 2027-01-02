// A stand-in for the desktop's screen sharing portal, on a D-Bus daemon of its own: answers as told, without
// a dialog, and remembers what it was asked.
#pragma once

#include <gio/gio.h>

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace ombra::test {

// A private bus. Null address: dbus-daemon isn't installed here.
class TestBus {
public:
    TestBus();
    ~TestBus();
    TestBus(const TestBus&) = delete;
    TestBus& operator=(const TestBus&) = delete;
    const std::string& Address() const { return address_; }

private:
    GSubprocess* daemon_ = nullptr;
    std::string  address_;
};

class FakePortal {
public:
    enum class Reply { Grant, Refuse, Silent };  // Silent: the dialog stays open

    explicit FakePortal(const std::string& bus_address);
    ~FakePortal();  // leaves the bus, as a portal that crashed
    FakePortal(const FakePortal&) = delete;
    FakePortal& operator=(const FakePortal&) = delete;

    void Answer(Reply reply);       // what the next Starts get
    void SetNodes(std::vector<uint32_t> nodes);
    void StopSharing();             // ends the newest session, as the person can

    struct Seen {
        int                      starts          = 0;
        int                      dialogs_closed  = 0;  // Request.Close
        int                      sessions_closed = 0;  // Session.Close
        uint32_t                 cursor_mode     = 0;
        uint32_t                 persist_mode    = 0;
        std::vector<std::string> tokens;  // each SelectSources' restore_token, "" for none
    };
    Seen Calls() const;
    // False when `met` didn't hold within 5 s.
    bool WaitFor(const std::function<bool(const Seen&)>& met) const;

private:
    static void OnCall(GDBusConnection*, const char*, const char*, const char*, const char*, GVariant*,
                       GDBusMethodInvocation*, gpointer);
    static GVariant* OnProperty(GDBusConnection*, const char*, const char*, const char*, const char*, GError**, gpointer);
    void Handle(const char* path, const char* method, GVariant* args, GDBusMethodInvocation* call);

    GMainContext*    context_    = nullptr;
    GMainLoop*       loop_       = nullptr;
    GDBusConnection* connection_ = nullptr;
    std::thread      thread_;

    mutable std::mutex              mutex_;
    mutable std::condition_variable changed_;
    Seen                            seen_;
    Reply                           reply_ = Reply::Grant;
    std::vector<uint32_t>           nodes_{42};
    std::string                     session_;
    std::string                     caller_;
};

}  // namespace ombra::test
