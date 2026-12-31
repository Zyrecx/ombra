#include <doctest/doctest.h>

#include "ombra-ui/desktop_platform.h"

#include <gio/gio.h>

#include <optional>
#include <string>

namespace ombra::test {

using namespace ombra_ui;

TEST_CASE("desktop: a chosen folder is a path, or the reason it can't be one") {
    const auto refused = [](const char* uri) -> std::optional<FolderRefused> {
        GFile* const       folder = g_file_new_for_uri(uri);
        FolderRefused      why    = FolderRefused::NoDialog;
        const std::wstring path   = desktop_detail::FolderPath(folder, why);
        g_object_unref(folder);
        CHECK(path.empty());
        return why;
    };
    CHECK(refused("no-such-scheme:///a") == FolderRefused::NotLocal);
    CHECK(refused("file:///tmp/%FF") == FolderRefused::BadName);

    GFile* const  folder = g_file_new_for_uri("file:///tmp/a%20folder%20%C3%A9");
    FolderRefused why    = FolderRefused::NoDialog;
    CHECK(desktop_detail::FolderPath(folder, why) == L"/tmp/a folder \u00e9");
    CHECK(why == FolderRefused::NoDialog);
    g_object_unref(folder);
}

}  // namespace ombra::test
