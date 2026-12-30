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

GdkClipboard* Clipboard() {
    GdkDisplay* const display = gdk_display_get_default();
    return display ? gdk_display_get_clipboard(display) : nullptr;
}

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

bool CopyFileToClipboard(const std::wstring& path, void*) {
    GdkClipboard* const clipboard = Clipboard();
    if (!clipboard) return false;
    // As a list of files, which GTK offers in the usual ways, and as some file managers (Thunar, Nemo) ask for it.
    GFile*             file  = g_file_new_for_path(NarrowUtf8(path).c_str());
    GdkFileList* const files = gdk_file_list_new_from_array(&file, 1);
    const std::string  gnome = "copy\n" + UriOf(path);
    GBytes* const      bytes = g_bytes_new(gnome.data(), gnome.size());
    GdkContentProvider* both[] = {gdk_content_provider_new_typed(GDK_TYPE_FILE_LIST, files),
                                  gdk_content_provider_new_for_bytes("x-special/gnome-copied-files", bytes)};
    GdkContentProvider* const offer = gdk_content_provider_new_union(both, 2);  // takes both
    const bool                ok    = gdk_clipboard_set_content(clipboard, offer);
    g_object_unref(offer);
    g_bytes_unref(bytes);
    g_boxed_free(GDK_TYPE_FILE_LIST, files);
    g_object_unref(file);
    return ok;
}

bool CopyTextToClipboard(const std::wstring& text, void*) {
    GdkClipboard* const clipboard = Clipboard();
    if (clipboard) gdk_clipboard_set_text(clipboard, NarrowUtf8(text).c_str());
    return clipboard != nullptr;
}

}  // namespace desktop_detail

void FinishDesktopRequests() {
    GdkClipboard* const clipboard = Clipboard();
    // It ends by being told that another program copied, so nothing here polls.
    while (g_unanswered > 0 || (clipboard && gdk_clipboard_is_local(clipboard) && gdk_clipboard_get_content(clipboard)))
        g_main_context_iteration(nullptr, TRUE);
}

}  // namespace ombra_ui
