#include "support/fake_portal_linux.h"

#include "ombra/util.h"
#include "support/test_env.h"

#include <doctest/doctest.h>

#include <gio/gunixfdlist.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <fstream>

namespace ombra::test {

namespace {

constexpr const char* kObject = "/org/freedesktop/portal/desktop";

constexpr const char* kXml = R"(<node>
 <interface name="org.freedesktop.portal.ScreenCast">
  <method name="CreateSession"><arg type="a{sv}" direction="in"/><arg type="o" direction="out"/></method>
  <method name="SelectSources"><arg type="o" direction="in"/><arg type="a{sv}" direction="in"/><arg type="o" direction="out"/></method>
  <method name="Start"><arg type="o" direction="in"/><arg type="s" direction="in"/><arg type="a{sv}" direction="in"/><arg type="o" direction="out"/></method>
  <method name="OpenPipeWireRemote"><arg type="o" direction="in"/><arg type="a{sv}" direction="in"/><arg type="h" direction="out"/></method>
  <property name="version" type="u" access="read"/>
  <property name="AvailableSourceTypes" type="u" access="read"/>
  <property name="AvailableCursorModes" type="u" access="read"/>
 </interface>
 <interface name="org.freedesktop.portal.Request"><method name="Close"/></interface>
 <interface name="org.freedesktop.portal.Session"><method name="Close"/></interface>
</node>)";

std::string Option(GVariant* options, const char* key) {
    const char* value = nullptr;
    return g_variant_lookup(options, key, "&s", &value) ? value : "";
}

}  // namespace

TestBus::TestBus() {
    char* const program = g_find_program_in_path("dbus-daemon");
    if (!program) return;
    // Not --session: with that one's service folders, the bus would start this computer's real portal.
    const std::string config = NarrowUtf8(TestOutputPath(L"test_bus.conf"));
    std::ofstream(config) << "<busconfig><type>session</type><listen>unix:tmpdir=/tmp</listen><auth>EXTERNAL</auth>"
                             "<policy context=\"default\"><allow send_destination=\"*\" eavesdrop=\"true\"/>"
                             "<allow eavesdrop=\"true\"/><allow own=\"*\"/></policy></busconfig>";
    daemon_ = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE, nullptr, program, ("--config-file=" + config).c_str(),
                               "--nofork", "--print-address", nullptr);
    g_free(program);
    REQUIRE(daemon_);
    GDataInputStream* const out  = g_data_input_stream_new(g_subprocess_get_stdout_pipe(daemon_));
    char* const             line = g_data_input_stream_read_line(out, nullptr, nullptr, nullptr);
    REQUIRE(line);
    address_ = line;
    g_free(line);
    g_object_unref(out);
}

TestBus::~TestBus() {
    if (!daemon_) return;
    g_subprocess_force_exit(daemon_);
    g_subprocess_wait(daemon_, nullptr, nullptr);
    g_object_unref(daemon_);
}

FakePortal::FakePortal(const std::string& bus_address) : context_(g_main_context_new()) {
    loop_ = g_main_loop_new(context_, FALSE);
    g_main_context_push_thread_default(context_);
    connection_ = g_dbus_connection_new_for_address_sync(
        bus_address.c_str(),
        static_cast<GDBusConnectionFlags>(G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                                          G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION),
        nullptr, nullptr, nullptr);
    REQUIRE(connection_);
    g_dbus_connection_set_exit_on_close(connection_, FALSE);

    static GDBusNodeInfo* const        node   = g_dbus_node_info_new_for_xml(kXml, nullptr);
    static const GDBusInterfaceVTable  vtable = {&FakePortal::OnCall, &FakePortal::OnProperty, nullptr, {}};
    REQUIRE(node);
    REQUIRE(g_dbus_connection_register_object(connection_, kObject, node->interfaces[0], &vtable, this, nullptr, nullptr));
    g_main_context_pop_thread_default(context_);

    const auto own = g_dbus_connection_call_sync(connection_, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                                                 "org.freedesktop.DBus", "RequestName",
                                                 g_variant_new("(su)", "org.freedesktop.portal.Desktop", 0u), nullptr,
                                                 G_DBUS_CALL_FLAGS_NONE, -1, nullptr, nullptr);
    REQUIRE(own);
    g_variant_unref(own);
    thread_ = std::thread([this] { g_main_loop_run(loop_); });
}

FakePortal::~FakePortal() {
    g_dbus_connection_close_sync(connection_, nullptr, nullptr);
    g_main_loop_quit(loop_);
    thread_.join();
    g_object_unref(connection_);
    g_main_loop_unref(loop_);
    g_main_context_unref(context_);
}

void FakePortal::Answer(Reply reply) {
    std::lock_guard<std::mutex> lock(mutex_);
    reply_ = reply;
}

void FakePortal::SetNodes(std::vector<uint32_t> nodes) {
    std::lock_guard<std::mutex> lock(mutex_);
    nodes_ = std::move(nodes);
}

void FakePortal::StopSharing() {
    std::lock_guard<std::mutex> lock(mutex_);
    g_dbus_connection_emit_signal(connection_, caller_.c_str(), session_.c_str(), "org.freedesktop.portal.Session", "Closed",
                                  nullptr, nullptr);
}

FakePortal::Seen FakePortal::Calls() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return seen_;
}

bool FakePortal::WaitFor(const std::function<bool(const Seen&)>& met) const {
    std::unique_lock<std::mutex> lock(mutex_);
    return changed_.wait_for(lock, std::chrono::seconds(5), [&] { return met(seen_); });
}

GVariant* FakePortal::OnProperty(GDBusConnection*, const char*, const char*, const char*, const char* name, GError**, gpointer) {
    return g_variant_new_uint32(std::string(name) == "version" ? 4 : 3);
}

void FakePortal::OnCall(GDBusConnection*, const char*, const char* path, const char*, const char* method, GVariant* args,
                        GDBusMethodInvocation* call, gpointer self) {
    static_cast<FakePortal*>(self)->Handle(path, method, args, call);
}

void FakePortal::Handle(const char* path, const char* method, GVariant* args, GDBusMethodInvocation* call) {
    const std::string           name = method;
    std::lock_guard<std::mutex> lock(mutex_);
    caller_ = g_dbus_method_invocation_get_sender(call);
    // Below the portal's own object: a request's or a session's, made when its caller names it.
    const auto add = [&](const std::string& object, int interface) {
        static GDBusNodeInfo* const       node   = g_dbus_node_info_new_for_xml(kXml, nullptr);
        static const GDBusInterfaceVTable vtable = {&FakePortal::OnCall, nullptr, nullptr, {}};
        g_main_context_push_thread_default(context_);
        g_dbus_connection_register_object(connection_, object.c_str(), node->interfaces[interface], &vtable, this, nullptr, nullptr);
        g_main_context_pop_thread_default(context_);
    };
    if (name == "Close") {
        ++(std::string(path).find("/session/") != std::string::npos ? seen_.sessions_closed : seen_.dialogs_closed);
        g_dbus_method_invocation_return_value(call, nullptr);
        changed_.notify_all();
        return;
    }
    if (name == "OpenPipeWireRemote") {
        int ends[2];
        REQUIRE(pipe(ends) == 0);
        GUnixFDList* const files = g_unix_fd_list_new_from_array(ends, 1);  // owns ends[0]
        close(ends[1]);
        g_dbus_method_invocation_return_value_with_unix_fd_list(call, g_variant_new("(h)", 0), files);
        g_object_unref(files);
        return;
    }

    GVariant* const options = g_variant_get_child_value(args, g_variant_n_children(args) - 1);
    std::string     sender  = caller_.substr(1);
    std::replace(sender.begin(), sender.end(), '.', '_');
    const std::string request = std::string(kObject) + "/request/" + sender + "/" + Option(options, "handle_token");
    add(request, 1);

    GVariantBuilder results;
    g_variant_builder_init(&results, G_VARIANT_TYPE_VARDICT);
    Reply reply = Reply::Grant;
    if (name == "CreateSession") {
        session_ = std::string(kObject) + "/session/" + sender + "/" + Option(options, "session_handle_token");
        add(session_, 2);
        g_variant_builder_add(&results, "{sv}", "session_handle", g_variant_new_string(session_.c_str()));
    } else if (name == "SelectSources") {
        seen_.tokens.push_back(Option(options, "restore_token"));
        seen_.cursor_mode = seen_.persist_mode = 0;
        g_variant_lookup(options, "cursor_mode", "u", &seen_.cursor_mode);
        g_variant_lookup(options, "persist_mode", "u", &seen_.persist_mode);
    } else {
        ++seen_.starts;
        reply = reply_;
        GVariantBuilder streams;
        g_variant_builder_init(&streams, G_VARIANT_TYPE("a(ua{sv})"));
        for (const uint32_t node : nodes_) g_variant_builder_add(&streams, "(ua{sv})", node, nullptr);
        g_variant_builder_add(&results, "{sv}", "streams", g_variant_builder_end(&streams));
        g_variant_builder_add(&results, "{sv}", "restore_token",
                              g_variant_new_string(("token" + std::to_string(seen_.starts)).c_str()));
    }
    g_variant_unref(options);
    // The response first, as a real portal's can be.
    GVariant* const response = g_variant_ref_sink(g_variant_new("(ua{sv})", reply == Reply::Refuse ? 1u : 0u, &results));
    if (reply != Reply::Silent)
        g_dbus_connection_emit_signal(connection_, caller_.c_str(), request.c_str(), "org.freedesktop.portal.Request",
                                      "Response", response, nullptr);
    g_variant_unref(response);
    g_dbus_method_invocation_return_value(call, g_variant_new("(o)", request.c_str()));
    changed_.notify_all();
}

}  // namespace ombra::test
