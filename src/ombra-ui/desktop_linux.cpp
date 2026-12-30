#include "ombra-ui/desktop.h"
#include "ombra-ui/desktop_platform.h"

#include "ombra/log.h"
#include "ombra/util.h"

#include <gtk/gtk.h>

#include <memory>

namespace ombra_ui {

using ombra::Log;
using ombra::NarrowUtf8;

namespace {

int g_unanswered = 0;  // requests other programs haven't answered yet

std::string UriOf(const std::wstring& path) {
    GFile* const      file = g_file_new_for_path(NarrowUtf8(path).c_str());
    char* const       uri  = g_file_get_uri(file);
    const std::string out  = uri;
    g_free(uri);
    g_object_unref(file);
    return out;
}

// What lets the program that opens come to the front: without it KWin leaves the program behind the window in use.
// Works also just after the overlay has closed. Null without a display; unref it.
GAppLaunchContext* LaunchContext() {
    GdkDisplay* const display = gdk_display_get_default();
    return display ? G_APP_LAUNCH_CONTEXT(gdk_display_get_app_launch_context(display)) : nullptr;
}

// Ends a request: frees `error`, if there is one, after logging it.
void Answered(GError* error) {
    --g_unanswered;
    if (error) Log::Warn("desktop: nothing opened: %s", error->message);
    g_clear_error(&error);
}

// In the user's default program for it.
void OpenUri(const std::string& uri) {
    GAppLaunchContext* context = LaunchContext();
    ++g_unanswered;
    g_app_info_launch_default_for_uri_async(
        uri.c_str(), context, nullptr,
        [](GObject*, GAsyncResult* result, gpointer) {
            GError* error = nullptr;
            g_app_info_launch_default_for_uri_finish(result, &error);
            Answered(error);
        },
        nullptr);
    g_clear_object(&context);
}

// Through the D-Bus interface file managers share: only it can select a file, and a folder's default program may
// be an editor. `otherwise` is opened when no file manager offers it.
void AskFileManager(const char* method, const std::string& uri, const std::string& otherwise) {
    GDBusConnection* bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr);
    if (!bus) return OpenUri(otherwise);
    GAppLaunchContext* context = LaunchContext();
    char* const        token   = context ? g_app_launch_context_get_startup_notify_id(context, nullptr, nullptr) : nullptr;
    const char* const  uris[]  = {uri.c_str(), nullptr};
    ++g_unanswered;
    g_dbus_connection_call(
        bus, "org.freedesktop.FileManager1", "/org/freedesktop/FileManager1", "org.freedesktop.FileManager1", method,
        g_variant_new("(^ass)", uris, token ? token : ""), nullptr, G_DBUS_CALL_FLAGS_NONE, -1, nullptr,
        [](GObject* source, GAsyncResult* result, gpointer p) {
            const std::unique_ptr<std::string> fallback(static_cast<std::string*>(p));
            GError*                            error = nullptr;
            GVariant* const answer = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
            if (answer) g_variant_unref(answer);
            if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT)) {
                Log::Warn("desktop: the file manager hasn't answered; it may still open");
            } else if (error) {
                Log::Info("desktop: no file manager to ask: %s", error->message);
                OpenUri(*fallback);
            }
            g_clear_error(&error);
            Answered(nullptr);
        },
        new std::string(otherwise));
    g_free(token);
    g_clear_object(&context);
    g_object_unref(bus);
}

}  // namespace

namespace desktop_detail {

void ShowFileInFolder(const std::wstring& path) {
    const std::string uri = UriOf(path);
    AskFileManager("ShowItems", uri, uri.substr(0, uri.rfind('/') + 1));
}

void OpenFolder(const std::wstring& dir) {
    const std::string uri = UriOf(dir);
    AskFileManager("ShowFolders", uri, uri);
}

void OpenWebPage(const std::wstring& url) { OpenUri(NarrowUtf8(url)); }

void OpenTextFile(const std::wstring& path) {
    const std::string uri    = UriOf(path);
    GAppInfo*         editor = g_app_info_get_default_for_type("text/plain", FALSE);
    if (!editor) return OpenUri(uri);
    GAppLaunchContext* context = LaunchContext();
    GList* const       uris    = g_list_append(nullptr, const_cast<char*>(uri.c_str()));
    ++g_unanswered;
    g_app_info_launch_uris_async(
        editor, uris, context, nullptr,
        [](GObject* source, GAsyncResult* result, gpointer) {
            GError* error = nullptr;
            g_app_info_launch_uris_finish(G_APP_INFO(source), result, &error);
            Answered(error);
        },
        nullptr);
    g_list_free(uris);
    g_clear_object(&context);
    g_object_unref(editor);
}

}  // namespace desktop_detail

void FinishDesktopRequests() {
    while (g_unanswered > 0) g_main_context_iteration(nullptr, TRUE);
}

}  // namespace ombra_ui
