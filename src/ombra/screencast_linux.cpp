// The order of the calls follows OBS Studio 30.2.3, plugins/linux-pipewire/screencast-portal.c (GPL-2.0-or-later).
#include "ombra/screencast_linux.h"

#include "ombra/config_platform.h"
#include "ombra/log.h"
#include "ombra/portal_linux.h"
#include "ombra/util.h"

#include <gio/gio.h>
#include <gio/gunixfdlist.h>

#include <algorithm>
#include <chrono>
#include <utility>

namespace ombra {

namespace {

constexpr const char* kInterface   = "org.freedesktop.portal.ScreenCast";
constexpr uint32_t    kMonitor     = 1;  // AvailableSourceTypes
constexpr uint32_t    kHidden      = 1;  // AvailableCursorModes
constexpr uint32_t    kEmbedded    = 2;
constexpr uint32_t    kUntilRevoked = 2;  // persist_mode
constexpr int         kRemoteMs    = 5'000;  // no dialog behind this call; not measured
// A remembered permission is answered without a dialog, and the answer carries the next one: losing it would
// show the dialog again. Believed to take well under this; not measured.
constexpr uint32_t    kRestoreGraceMs = 1'000;
// A dialog closed without an answer and a desktop that can't share end a request the same way. Nobody closes
// one faster than this.
constexpr auto        kDialogSeen = std::chrono::seconds(1);

uint32_t Number(const Variant& v) {
    return v && g_variant_is_of_type(v.get(), G_VARIANT_TYPE_UINT32) ? g_variant_get_uint32(v.get()) : 0;
}

std::string Text(GVariant* results, const char* key) {
    const Variant v(g_variant_lookup_value(results, key, nullptr));
    if (!v || (!g_variant_is_of_type(v.get(), G_VARIANT_TYPE_STRING) && !g_variant_is_of_type(v.get(), G_VARIANT_TYPE_OBJECT_PATH)))
        return {};
    return g_variant_get_string(v.get(), nullptr);
}

}  // namespace

ScreenCast::ScreenCast(std::wstring tokens, std::string bus_address)
    : tokens_(std::move(tokens)), portal_(std::make_unique<Portal>(std::move(bus_address))), thread_([this] { Run(); }) {}

ScreenCast::~ScreenCast() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stop_ = true;
        portal_->Interrupt();
    }
    changed_.notify_all();
    thread_.join();
}

ScreenCast::Status ScreenCast::Now() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return status_;
}

ScreenCast::Status ScreenCast::Want(const Wanted& wanted, uint32_t wait_ms) {
    std::unique_lock<std::mutex> lock(mutex_);
    const bool same  = wanted_ && *wanted_ == wanted;
    // A refusal holds for every cursor setting: only another monitor is another question.
    const bool stays = status_.state == State::Refused ? wanted_ && wanted_->monitor == wanted.monitor
                                                       : same && status_.state != State::Failed && status_.state != State::Idle;
    if (!stays) {
        wanted_       = wanted;
        status_.state = State::Asking;
        status_.reason.clear();
        ++revision_;
        portal_->Interrupt();
        changed_.notify_all();
    }
    changed_.wait_for(lock, std::chrono::milliseconds(wait_ms), [&] { return status_.state != State::Asking; });
    return status_;
}

void ScreenCast::AskAgain() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (status_.state == State::Refused) status_.state = State::Idle;
}

void ScreenCast::Set(Status status, uint32_t revision) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (revision != revision_) return;  // something else was asked for meanwhile
        status.session = status_.session + (status.state == State::Live ? 1 : 0);
        status_        = std::move(status);
    }
    changed_.notify_all();
}

void ScreenCast::Run() {
    uint32_t done = 0;
    for (;;) {
        Wanted   wanted;
        uint32_t revision = 0;
        bool     live     = false;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            live = !handle_.empty();
            if (!live) changed_.wait(lock, [&] { return stop_ || revision_ != done; });
            if (stop_) break;
            revision = revision_;
            if (revision != done) {
                wanted = *wanted_;
                portal_->ClearInterrupt();  // under the lock: the next ask interrupts again
            }
        }
        if (revision != done) {
            End();
            Start(wanted, revision);
            done = revision;
            continue;
        }
        if (!closed_) portal_->Wait();
        if (closed_) {
            Log::Info("screen share      ended by the desktop");
            End();
            Set({State::Refused, "the screen share was stopped"}, done);
        } else if (portal_->Lost()) {
            Log::Warn("screen share      the desktop's portal stopped");
            End();
            Set({State::Failed, "the desktop's portal stopped"}, done);
        }
    }
    End();
}

void ScreenCast::End() {
    std::string handle;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        handle = std::exchange(handle_, {});
        if (connection_) g_object_unref(std::exchange(connection_, nullptr));
    }
    if (!handle.empty() && !closed_ && !portal_->Lost()) portal_->CloseSession(handle);
    closed_ = false;
}

void ScreenCast::Start(const Wanted& wanted, uint32_t revision) {
    using Kind = Portal::Answer::Kind;
    std::string error;
    const auto  fail = [&](const std::string& reason) {
        if (portal_->Interrupted()) return;  // who interrupted knows
        Log::Warn("screen share      %s", reason.c_str());
        Set({State::Failed, reason}, revision);
    };
    if (!portal_->Connect(error)) return fail(error);
    const Variant version_value = portal_->Property(kInterface, "version", error);
    if (!version_value) return fail("the desktop has no screen sharing portal: " + error);
    const uint32_t version = Number(version_value);
    const uint32_t types   = Number(portal_->Property(kInterface, "AvailableSourceTypes", error));
    const Variant  modes   = portal_->Property(kInterface, "AvailableCursorModes", error);
    if (!modes && version >= 2) return fail("the portal didn't name its cursor modes: " + error);
    const uint32_t cursors = Number(modes);
    Log::Info("screen share      portal version %u, sources 0x%x, cursor modes 0x%x", version, types, cursors);

    // True when it was given; otherwise the state is set.
    const auto given = [&](const Portal::Answer& answer, const char* step) {
        if (answer.kind == Kind::Given) return true;
        if (answer.kind == Kind::Interrupted) return false;  // who interrupted knows
        if (answer.kind == Kind::Refused) {
            Log::Info("screen share      refused at %s", step);
            Set({State::Refused, "screen sharing was not allowed"}, revision);
        } else {
            fail(std::string(step) + ": " + answer.error);
        }
        return false;
    };

    const std::string session_token = portal_->NewToken();
    const auto created = portal_->Ask(kInterface, "CreateSession", [&](GVariantBuilder* options) {
        g_variant_builder_add(options, "{sv}", "session_handle_token", g_variant_new_string(session_token.c_str()));
        return g_variant_new("(a{sv})", options);
    });
    // Closed also when the answer didn't come: the session may be there.
    if (!given(created, "CreateSession")) return portal_->CloseSession(portal_->SessionPath(session_token));
    const std::string session = Text(created.results.get(), "session_handle");
    if (!g_variant_is_object_path(session.c_str())) return fail("CreateSession: no session in the answer");
    closed_ = false;
    portal_->WatchSession(session, &closed_);

    const std::string token    = version >= 4 ? LoadToken(wanted.monitor) : std::string();
    const auto        selected = portal_->Ask(kInterface, "SelectSources", [&](GVariantBuilder* options) {
        g_variant_builder_add(options, "{sv}", "types", g_variant_new_uint32(kMonitor));
        g_variant_builder_add(options, "{sv}", "multiple", g_variant_new_boolean(FALSE));
        if (const uint32_t mode = wanted.cursor ? kEmbedded : kHidden; cursors & mode)
            g_variant_builder_add(options, "{sv}", "cursor_mode", g_variant_new_uint32(mode));
        if (version >= 4) {
            g_variant_builder_add(options, "{sv}", "persist_mode", g_variant_new_uint32(kUntilRevoked));
            if (!token.empty()) g_variant_builder_add(options, "{sv}", "restore_token", g_variant_new_string(token.c_str()));
        }
        return g_variant_new("(oa{sv})", session.c_str(), options);
    });
    if (!given(selected, "SelectSources")) return portal_->CloseSession(session);

    Log::Info("screen share      asking, %s", token.empty() ? "nothing remembered" : "with the remembered permission");
    const auto asked   = std::chrono::steady_clock::now();
    auto       started = portal_->Ask(kInterface, "Start", [&](GVariantBuilder* options) {
        return g_variant_new("(osa{sv})", session.c_str(), "", options);
    }, token.empty() ? 0 : kRestoreGraceMs);
    if (started.kind == Kind::Failed && !portal_->Lost() && std::chrono::steady_clock::now() - asked >= kDialogSeen)
        started.kind = Kind::Refused;
    if (!given(started, "Start")) return portal_->CloseSession(session);

    // Each permission is good for one start, which gives the next.
    if (const std::string next = Text(started.results.get(), "restore_token"); !next.empty()) SaveToken(wanted.monitor, next);

    const Variant streams(g_variant_lookup_value(started.results.get(), "streams", G_VARIANT_TYPE("a(ua{sv})")));
    const gsize   count = streams ? g_variant_n_children(streams.get()) : 0;
    if (count == 0) {
        portal_->CloseSession(session);
        return fail("Start: no stream in the answer");
    }
    // KDE has sent more than one, with the right one last (OBS).
    uint32_t      node = 0;
    const Variant last(g_variant_get_child_value(streams.get(), count - 1));
    GVariant*     about = nullptr;
    g_variant_get(last.get(), "(u@a{sv})", &node, &about);
    const Variant properties(about);
    char* const   shown = g_variant_print(about, FALSE);
    Log::Info("screen share      live, node %u of %zu, %s", node, static_cast<size_t>(count), shown);
    g_free(shown);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        handle_     = session;
        connection_ = static_cast<GDBusConnection*>(g_object_ref(portal_->Connection()));
    }
    Set({State::Live, {}, node}, revision);
}

int ScreenCast::OpenRemote(std::string& error) const {
    std::string      handle;
    GDBusConnection* connection = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        handle = handle_;
        if (connection_) connection = static_cast<GDBusConnection*>(g_object_ref(connection_));
    }
    if (!connection) {
        error = "no screen share is running";
        return -1;
    }
    GVariantBuilder options;
    g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
    GUnixFDList*  files = nullptr;
    GError*       why   = nullptr;
    const Variant reply(g_dbus_connection_call_with_unix_fd_list_sync(
        connection, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop", kInterface, "OpenPipeWireRemote",
        g_variant_new("(oa{sv})", handle.c_str(), &options), G_VARIANT_TYPE("(h)"), G_DBUS_CALL_FLAGS_NONE, kRemoteMs,
        nullptr, &files, nullptr, &why));
    int fd = -1;
    if (reply && files) {
        gint32 index = 0;
        g_variant_get(reply.get(), "(h)", &index);
        fd = g_unix_fd_list_get(files, index, &why);  // a copy
    }
    if (fd < 0) error = why ? why->message : "no connection in the answer";
    g_clear_error(&why);
    g_clear_object(&files);
    g_object_unref(connection);
    return fd;
}

// One "monitor<tab>token" per line.
std::string ScreenCast::LoadToken(const std::string& monitor) const {
    std::string text;
    if (config_detail::ReadWholeFile(tokens_, text) != config_detail::ConfigRead::kRead) return {};
    const std::string key = monitor + '\t';
    for (size_t at = 0; at < text.size();) {
        const size_t      end  = std::min(text.find('\n', at), text.size());
        const std::string line = text.substr(at, end - at);
        if (line.starts_with(key)) return line.substr(key.size());
        at = end + 1;
    }
    return {};
}

void ScreenCast::SaveToken(const std::string& monitor, const std::string& token) const {
    std::string text, kept;
    const auto  lost = [] { Log::Warn("screen share      couldn't remember the permission; the desktop will ask again"); };
    if (config_detail::ReadWholeFile(tokens_, text) == config_detail::ConfigRead::kUnreadable) return lost();
    EnsureParentDir(tokens_);
    const std::string key = monitor + '\t';
    for (size_t at = 0; at < text.size();) {
        const size_t      end  = std::min(text.find('\n', at), text.size());
        const std::string line = text.substr(at, end - at);
        if (!line.empty() && !line.starts_with(key)) kept += line + '\n';
        at = end + 1;
    }
    if (!config_detail::ReplaceWholeFile(tokens_, kept + key + token + '\n')) lost();
}

}  // namespace ombra
