#include "ombra/portal_linux.h"

#include <algorithm>

namespace ombra {

namespace {

constexpr const char* kName    = "org.freedesktop.portal.Desktop";
constexpr const char* kObject  = "/org/freedesktop/portal/desktop";
constexpr const char* kRequest = "org.freedesktop.portal.Request";
constexpr const char* kSession = "org.freedesktop.portal.Session";
// A call's own answer, which comes before any dialog. Long enough for the bus to start the portal; not measured.
constexpr int kCallMs = 10'000;

std::string Take(GError* error) {
    std::string text = error ? error->message : "no reason given";
    g_clear_error(&error);
    return text;
}

}  // namespace

Portal::Portal(std::string bus_address)
    : address_(std::move(bus_address)), context_(g_main_context_new()), cancel_(g_cancellable_new()) {}

Portal::~Portal() {
    Disconnect();
    g_object_unref(cancel_);
    g_main_context_unref(context_);
}

void Portal::Disconnect() {
    if (!connection_) return;
    if (session_) g_dbus_connection_signal_unsubscribe(connection_, session_);
    if (owner_) g_dbus_connection_signal_unsubscribe(connection_, owner_);
    g_signal_handler_disconnect(connection_, on_closed_);
    g_dbus_connection_close_sync(connection_, nullptr, nullptr);
    g_clear_object(&connection_);
    session_ = owner_ = 0;
    closed_           = nullptr;
    // An unsubscribed signal's last work is queued here.
    while (g_main_context_iteration(context_, FALSE)) {}
}

bool Portal::Connect(std::string& error) {
    // What arrived while nobody listened is old news: a portal that restarted meanwhile is there again.
    while (g_main_context_iteration(context_, FALSE)) {}
    if (connection_ && !g_dbus_connection_is_closed(connection_)) {
        lost_ = false;
        return true;
    }
    Disconnect();
    GError*     why     = nullptr;
    std::string address = address_;
    if (address.empty()) {
        char* const found = g_dbus_address_get_for_bus_sync(G_BUS_TYPE_SESSION, cancel_, &why);
        if (!found) {
            error = "no session bus: " + Take(why);
            return false;
        }
        address = found;
        g_free(found);
    }
    // A connection of our own: the shared one ends the process when the bus goes away.
    g_main_context_push_thread_default(context_);
    connection_ = g_dbus_connection_new_for_address_sync(
        address.c_str(),
        static_cast<GDBusConnectionFlags>(G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                                          G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION),
        nullptr, cancel_, &why);
    if (connection_) {
        g_dbus_connection_set_exit_on_close(connection_, FALSE);
        on_closed_ = g_signal_connect(connection_, "closed",
                                      G_CALLBACK(+[](GDBusConnection*, gboolean, GError*, gpointer self) {
                                          static_cast<Portal*>(self)->lost_ = true;
                                      }), this);
        // An empty new owner: the portal stopped. Its sessions end with it, without a Closed.
        owner_ = g_dbus_connection_signal_subscribe(
            connection_, "org.freedesktop.DBus", "org.freedesktop.DBus", "NameOwnerChanged", "/org/freedesktop/DBus",
            kName, G_DBUS_SIGNAL_FLAGS_NONE,
            [](GDBusConnection*, const char*, const char*, const char*, const char*, GVariant* args, gpointer self) {
                const char* before = nullptr;
                g_variant_get(args, "(&s&s&s)", nullptr, &before, nullptr);
                if (before && *before) static_cast<Portal*>(self)->lost_ = true;
            }, this, nullptr);
    }
    g_main_context_pop_thread_default(context_);
    if (!connection_) {
        error = "the session bus refused the connection: " + Take(why);
        return false;
    }
    lost_ = false;
    return true;
}

void Portal::Interrupt() {
    interrupted_ = true;
    g_cancellable_cancel(cancel_);
    g_main_context_wakeup(context_);
}

void Portal::ClearInterrupt() {
    interrupted_ = false;
    g_cancellable_reset(cancel_);
}

void Portal::Wait() {
    if (!interrupted_ && !lost_) g_main_context_iteration(context_, TRUE);
}

std::string Portal::NewToken() {
    static std::atomic<uint32_t> count{0};
    return "ombra" + std::to_string(++count);
}

Variant Portal::Property(const char* interface, const char* name, std::string& error) {
    GError*       why = nullptr;
    const Variant reply(g_dbus_connection_call_sync(connection_, kName, kObject, "org.freedesktop.DBus.Properties", "Get",
                                                    g_variant_new("(ss)", interface, name), G_VARIANT_TYPE("(v)"),
                                                    G_DBUS_CALL_FLAGS_NONE, kCallMs, cancel_, &why));
    if (!reply) {
        error = Take(why);
        return nullptr;
    }
    GVariant* value = nullptr;
    g_variant_get(reply.get(), "(v)", &value);
    return Variant(value);
}

Portal::Answer Portal::Ask(const char* interface, const char* method,
                           const std::function<GVariant*(GVariantBuilder*)>& arguments, uint32_t grace_ms) {
    const std::string token = NewToken();
    const std::string path  = std::string(kObject) + "/request/" + Sender() + "/" + token;

    // Listening before the call, on the path it will have: the response can come before the call returns.
    struct Response {
        bool     arrived = false;
        uint32_t code    = 2;  // ended in some other way
        Variant  results;
    } response;
    g_main_context_push_thread_default(context_);
    const guint subscription = g_dbus_connection_signal_subscribe(
        connection_, kName, kRequest, "Response", path.c_str(), nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
        [](GDBusConnection*, const char*, const char*, const char*, const char*, GVariant* args, gpointer out) {
            auto& r = *static_cast<Response*>(out);
            if (r.arrived) return;
            r.arrived = true;
            if (!g_variant_is_of_type(args, G_VARIANT_TYPE("(ua{sv})"))) return;
            GVariant* results = nullptr;
            g_variant_get(args, "(u@a{sv})", &r.code, &results);
            r.results.reset(results);
        }, &response, nullptr);
    g_main_context_pop_thread_default(context_);

    GVariantBuilder options;
    g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&options, "{sv}", "handle_token", g_variant_new_string(token.c_str()));
    GError*       why = nullptr;
    const Variant called(g_dbus_connection_call_sync(connection_, kName, kObject, interface, method, arguments(&options),
                                                     G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE, kCallMs, cancel_, &why));
    const auto waiting = [&] { return called && !response.arrived && !lost_ && !(closed_ && *closed_); };
    while (waiting() && !interrupted_) g_main_context_iteration(context_, TRUE);
    if (waiting() && grace_ms) {
        bool           over  = false;
        GSource* const timer = g_timeout_source_new(grace_ms);
        g_source_set_callback(timer, [](gpointer out) -> gboolean {
            *static_cast<bool*>(out) = true;
            return G_SOURCE_REMOVE;
        }, &over, nullptr);
        g_source_attach(timer, context_);
        while (waiting() && !over) g_main_context_iteration(context_, TRUE);
        g_source_destroy(timer);
        g_source_unref(timer);
    }
    g_dbus_connection_signal_unsubscribe(connection_, subscription);

    Answer answer;
    if (response.arrived) {
        answer.kind = response.code == 0 ? Answer::Kind::Given : response.code == 1 ? Answer::Kind::Refused : Answer::Kind::Failed;
        answer.results = std::move(response.results);
        if (answer.kind == Answer::Kind::Failed) answer.error = "the desktop ended the request";
    } else if (interrupted_) {
        answer.kind = Answer::Kind::Interrupted;
        // Takes its dialog off the screen.
        g_dbus_connection_call(connection_, kName, path.c_str(), kRequest, "Close", nullptr, nullptr,
                               G_DBUS_CALL_FLAGS_NONE, kCallMs, nullptr, nullptr, nullptr);
        g_dbus_connection_flush_sync(connection_, nullptr, nullptr);
    } else {
        answer.error = !called ? Take(why) : lost_ ? "the desktop's portal stopped" : "the desktop closed the session";
        why          = nullptr;
    }
    g_clear_error(&why);
    return answer;
}

std::string Portal::Sender() const {
    std::string sender = g_dbus_connection_get_unique_name(connection_) + 1;  // past its ':'
    std::replace(sender.begin(), sender.end(), '.', '_');
    return sender;
}

std::string Portal::SessionPath(const std::string& token) const {
    return std::string(kObject) + "/session/" + Sender() + "/" + token;
}

void Portal::WatchSession(const std::string& path, bool* closed) {
    if (session_) g_dbus_connection_signal_unsubscribe(connection_, session_);
    g_main_context_push_thread_default(context_);
    session_ = g_dbus_connection_signal_subscribe(
        connection_, kName, kSession, "Closed", path.c_str(), nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
        [](GDBusConnection*, const char*, const char*, const char*, const char*, GVariant*, gpointer out) {
            *static_cast<bool*>(out) = true;
        }, closed, nullptr);
    closed_ = closed;
    g_main_context_pop_thread_default(context_);
}

void Portal::CloseSession(const std::string& path) {
    if (!connection_) return;
    if (session_) g_dbus_connection_signal_unsubscribe(connection_, session_);
    session_ = 0;
    closed_  = nullptr;
    g_dbus_connection_call(connection_, kName, path.c_str(), kSession, "Close", nullptr, nullptr, G_DBUS_CALL_FLAGS_NONE,
                           kCallMs, nullptr, nullptr, nullptr);
    g_dbus_connection_flush_sync(connection_, nullptr, nullptr);
}

}  // namespace ombra
