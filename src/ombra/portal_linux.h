// The desktop's portal: what a program asks the desktop for over D-Bus, with the desktop's own dialog asking
// the person. One Portal per thread that talks to it; only that thread uses it, but for Interrupt.
#pragma once

#include <gio/gio.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace ombra {

struct VariantUnref {
    void operator()(GVariant* v) const { g_variant_unref(v); }
};
using Variant = std::unique_ptr<GVariant, VariantUnref>;

class Portal {
public:
    // `bus_address`: a bus of its own, for tests; empty is the session's.
    explicit Portal(std::string bus_address = {});
    ~Portal();
    Portal(const Portal&) = delete;
    Portal& operator=(const Portal&) = delete;

    // Connects if there is no connection or it was lost. False with `error` set.
    bool Connect(std::string& error);
    // The bus or the portal went away since the last Connect: every session made before is gone.
    bool Lost() const { return lost_; }
    GDBusConnection* Connection() const { return connection_; }

    // Makes Ask and Wait return, now or at their next call, until ClearInterrupt. Any thread.
    void Interrupt();
    void ClearInterrupt();
    bool Interrupted() const { return interrupted_; }

    // One of an interface's properties; null when the desktop has no such interface.
    Variant Property(const char* interface, const char* name, std::string& error);

    struct Answer {
        enum class Kind { Given, Refused, Failed, Interrupted };
        Kind        kind = Kind::Failed;
        Variant     results;  // Given: a{sv}
        std::string error;    // Failed
    };
    // Calls a method that answers later with a Response, and waits for it: as long as the person looks at the
    // dialog. `arguments` is the method's, given its options with the handle_token in them, still open.
    // `grace_ms`: how long an answer still counts after Interrupt.
    Answer Ask(const char* interface, const char* method, const std::function<GVariant*(GVariantBuilder*)>& arguments,
               uint32_t grace_ms = 0);

    std::string SessionPath(const std::string& token) const;  // where a session made with that token is
    // `closed` is set when the desktop ends that session, which ends an Ask too. Only the newest is watched.
    void WatchSession(const std::string& path, bool* closed);
    void CloseSession(const std::string& path);

    // Handles what arrives; returns after something did, or on Interrupt.
    void Wait();

    std::string NewToken();  // unique in this process: a request's or a session's

private:
    void        Disconnect();
    std::string Sender() const;  // this connection, as the portal writes it in paths

    std::string              address_;
    GMainContext*            context_    = nullptr;
    GCancellable*            cancel_     = nullptr;
    GDBusConnection*         connection_ = nullptr;
    gulong                   on_closed_  = 0;
    guint                    owner_      = 0;  // signal subscriptions
    guint                    session_    = 0;
    const bool*              closed_     = nullptr;  // WatchSession's
    bool                     lost_       = false;
    std::atomic<bool>        interrupted_{false};
};

}  // namespace ombra
