// What the overlay asks of the desktop, as far as it goes without touching the one the tests run on.

#include <doctest/doctest.h>

#include "ombra-ui/desktop.h"

#include <optional>
#include <string>
#include <vector>

using namespace ombra_ui;

TEST_CASE("desktop: while a sink is set nothing opens and nothing is copied, and the sink is told") {
    struct Sink {
        std::vector<std::wstring> told;
        Sink() { SetNativeWindowSink([this](const std::wstring& what) { told.push_back(what); }); }
        ~Sink() { SetNativeWindowSink(nullptr); }
    } sink;
    // Names nothing answers to: a call that got through would open nothing the user has.
    ShowFileInFolder(L"no-such-folder/a.mp4");
    OpenFolder(L"no-such-folder");
    OpenWebPage(L"no-such-scheme:a");
    OpenTextFile(L"no-such-folder/a.txt");
    CHECK(CopyFileToClipboard(L"no-such-folder/b.mp4", nullptr));  // as if copied, for what the screen says next
    CHECK(CopyTextToClipboard(L"some text", nullptr));
    PickFolder(L"no-such-folder", nullptr, [](const std::wstring&) { FAIL("no folder was chosen"); },
               [](FolderRefused) { FAIL("nor refused"); });
    std::optional<FolderRefused> why;
    RefuseNextFolderForTest(FolderRefused::BadName);
    PickFolder(L"no-such-folder", nullptr, [](const std::wstring&) { FAIL("no folder was chosen"); },
               [&](FolderRefused w) { why = w; });
    CHECK(why == FolderRefused::BadName);
    CHECK(sink.told == std::vector<std::wstring>{L"Explorer selecting no-such-folder/a.mp4", L"Explorer at no-such-folder",
                                                 L"the browser at no-such-scheme:a", L"Notepad with no-such-folder/a.txt",
                                                 L"clipboard: no-such-folder/b.mp4", L"clipboard: text", L"folder picker",
                                                 L"folder picker"});
    FinishDesktopRequests();  // nothing was asked of anyone: returns at once
}
