// What the overlay asks of the desktop, as far as it goes without touching the one the tests run on.

#include <doctest/doctest.h>

#include "ombra-ui/desktop.h"

#include <string>
#include <vector>

using namespace ombra_ui;

TEST_CASE("desktop: while a sink is set nothing opens, and the sink is told") {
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
    CHECK(sink.told == std::vector<std::wstring>{L"Explorer selecting no-such-folder/a.mp4", L"Explorer at no-such-folder",
                                                 L"the browser at no-such-scheme:a", L"Notepad with no-such-folder/a.txt"});
    FinishDesktopRequests();  // nothing was asked of anyone: returns at once
}
