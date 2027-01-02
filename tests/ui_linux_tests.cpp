// Linux's half of what the controls ask the system (ui/system.h), and of PNG and picture files.

#include <doctest/doctest.h>

#include "support/scoped_env_linux.h"
#include "support/test_env.h"

#include "ombra-ui/engine_child.h"
#include "ombra-ui/machine.h"
#include "ombra-ui/ui/controls.h"
#include "ombra-ui/ui/file_icon.h"
#include "ombra-ui/ui/notes_sheet.h"
#include "ombra-ui/ui/png.h"
#include "ombra-ui/ui/system.h"
#include "ombra-ui/ui/theme.h"
#include "ombra/screenshot.h"
#include "ombra/util.h"

#include <ctime>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

using namespace ombra_ui;

namespace ombra::test {

TEST_CASE("system: free space is asked of the nearest folder that exists") {
    std::wstring folder = TestRoot() + L"/not/there/yet";
    const auto   bytes  = FreeBytesNear(folder);
    REQUIRE(bytes);
    CHECK(*bytes > 0);
    CHECK(folder == TestRoot());

    std::wstring top = L"/no-such-folder-here/clips";
    CHECK(FreeBytesNear(top));
    CHECK(top == L"/");
    std::wstring none = L"relative-and-missing";
    CHECK_FALSE(FreeBytesNear(none));
    CHECK(none.empty());

    HoldFreeBytes(42);
    CHECK(FreeBytesNear(folder) == 42u);
    HoldFreeBytes(0);
}

TEST_CASE("engine child: its exit code comes back, or that it still runs, or why it didn't start") {
    using namespace std::chrono_literals;
    const EngineChildResult ended = RunEngineChild(L"/bin/sh", {L"-c", L"exit 7"}, 10s);
    CHECK(ended.error.empty());
    CHECK_FALSE(ended.running);
    CHECK(ended.exit_code == 7);

    const EngineChildResult slow = RunEngineChild(L"/bin/sh", {L"-c", L"sleep 1"}, 50ms);
    CHECK(slow.running);
    CHECK_FALSE(slow.exit_code);

    const EngineChildResult missing = RunEngineChild(TestRoot() + L"/no-such-program", {}, 10s);
    CHECK_FALSE(missing.error.empty());
    CHECK_FALSE(missing.running);
}

TEST_CASE("machine: a runtime every program shares is told from one a launcher brought") {
    const ScopedEnv java("JAVA_HOME", "/home/someone/jdk/");
    CHECK(IsSharedRuntimeLocation(L"/usr/lib/jvm/java-21/bin/java"));
    CHECK(IsSharedRuntimeLocation(L"/home/someone/jdk/bin/java"));
    CHECK_FALSE(IsSharedRuntimeLocation(L"/home/someone/jdk-of-a-launcher/bin/java"));
    CHECK_FALSE(IsSharedRuntimeLocation(L"/home/someone/.minecraft/runtime/bin/java"));
    CHECK(MemoryGb() > 0);
}

TEST_CASE("machine: a process's age counts from its start, not from the system's") {
    const double before = ProcessAgeMs();
    CHECK(before > 0);
    CHECK(before < 3'600'000);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(ProcessAgeMs() - before >= 20);
}

TEST_CASE("system: a date takes the offset it had, summer time in summer") {
    const struct Reread {
        ~Reread() { tzset(); }
    } after;  // once `zone` is gone
    const ScopedEnv zone("TZ", "CET-1CEST,M3.5.0,M10.5.0/3");
    tzset();
    CHECK(LocalAt(1'768'478'400).hour == 13);  // 2026-01-15 12:00 UTC
    const LocalTime summer = LocalAt(1'784'116'800);  // 2026-07-15 12:00 UTC
    CHECK(summer.hour == 14);
    CHECK(summer.year == 2026);
    CHECK(summer.month == 7);
    CHECK(summer.day == 15);
}

TEST_CASE("system: letters and digits of any script, in any locale") {
    for (const wchar_t c : {L'a', L'Z', L'7', L'é', L'ж', L'語'}) CHECK_MESSAGE(IsLetterOrDigit(c), static_cast<int>(c));
    for (const wchar_t c : {L' ', L'-', L'.', L'\n', L'…'}) CHECK_MESSAGE(!IsLetterOrDigit(c), static_cast<int>(c));
}

TEST_CASE("png: what is written reads back the same, half-transparent pixels too") {
    const std::wstring         path = TestOutputPath(L"small.png");
    const std::vector<uint8_t> rows = {10, 20, 30, 255, 200, 100, 50, 128, 9, 9, 9, 9,   // the last four are the gap between rows
                                       0,  0,  0,  0,   255, 255, 255, 1, 9, 9, 9, 9};
    REQUIRE(WritePng(path, 2, 2, rows.data(), 12));
    uint32_t             w = 0, h = 0;
    std::vector<uint8_t> back;
    std::string          error;
    REQUIRE_MESSAGE(ReadPng(path, w, h, back, &error), error);
    CHECK(w == 2);
    CHECK(h == 2);
    CHECK(back == std::vector<uint8_t>{10, 20, 30, 255, 200, 100, 50, 128, 0, 0, 0, 0, 255, 255, 255, 1});

    CHECK_FALSE(ReadPng(TestOutputPath(L"none.png"), w, h, back, &error));
    CHECK_FALSE(error.empty());
    CHECK_FALSE(WritePng(TestOutputPath(L"no-folder/small.png"), 2, 2, rows.data(), 12));
}

TEST_CASE("screenshot: the picture is opaque and keeps its colours, whatever the alpha and the gap between rows") {
    const std::wstring         path = TestOutputPath(L"shot.png");
    const std::vector<uint8_t> rows = {10, 20, 30, 0, 200, 100, 50, 128, 9, 9, 9, 9,  // the last four are the gap
                                       1,  2,  3,  0, 255, 0,   0,  255, 9, 9, 9, 9};
    REQUIRE(ombra::WriteBgraPng(path, 2, 2, 12, rows));
    uint32_t             w = 0, h = 0;
    std::vector<uint8_t> back;
    REQUIRE(ReadPng(path, w, h, back));
    CHECK(w == 2);
    CHECK(h == 2);
    CHECK(back == std::vector<uint8_t>{10, 20, 30, 255, 200, 100, 50, 255, 1, 2, 3, 255, 255, 0, 0, 255});

    CHECK_FALSE(ombra::WriteBgraPng(path, 2, 2, 4, rows));   // rows closer together than they are wide
    CHECK_FALSE(ombra::WriteBgraPng(path, 2, 3, 12, rows));  // fewer pixels than it says
    CHECK_FALSE(ombra::WriteBgraPng(TestOutputPath(L"no-folder/shot.png"), 2, 2, 12, rows));
}

TEST_CASE("file icon: a picture is scaled down to fit, never up") {
    const std::wstring   path = TestOutputPath(L"wide.png");
    std::vector<uint8_t> red(100 * 40 * 4);
    for (size_t i = 0; i < red.size(); i += 4) red[i + 2] = red[i + 3] = 255;
    REQUIRE(WritePng(path, 100, 40, red.data(), 400));
    const FileIcon small = LoadFileIcon(path, 25);
    REQUIRE(small.image);
    CHECK(small.path == path);
    CHECK(small.image->size().width == 25);
    CHECK(small.image->size().height == 10);
    CHECK(small.luminance == -1);  // opaque up to its edges
    const FileIcon same = LoadFileIcon(path, 300);
    REQUIRE(same.image);
    CHECK(same.image->size().width == 100);
    CHECK_FALSE(LoadFileIcon(TestRoot(), 28).image);
    CHECK_FALSE(LoadFileIcon(L"/proc/self/exe", 28).image);
    CHECK_FALSE(LoadFileIcon(L"", 28).image);
}

TEST_CASE("file icon: a JPEG loads, but not one that says it is huge") {
    using namespace std::string_literals;
    std::string jpeg = "\xff\xd8\xff\xe0\0\x10JFIF\0\1\1\0\0\1\0\1\0\0\xff\xdb\0\x43\0"s + std::string(64, '\xff') +
                       "\xff\xc0\0\x0b\x08\0\x08\0\x08\1\1\x11\0"s  // 8 by 8, one grey channel
                       "\xff\xc4\0\x14\0\1\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0"s
                       "\xff\xc4\0\x14\x10\1\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0"s
                       "\xff\xda\0\x08\1\1\0\0\x3f\0\x3f\xff\xd9"s;
    const std::wstring path = TestOutputPath(L"grey.jpg");
    const auto         save = [&] { std::ofstream(NarrowUtf8(path), std::ios::binary) << jpeg; };
    save();
    const FileIcon icon = LoadFileIcon(path, 28);
    REQUIRE(icon.image);
    CHECK(icon.image->size().width == 8);
    jpeg.replace(94, 4, "\x17\x70\x1f\x40"s);  // 8000 by 6000: a decoder fills in what is missing
    save();
    CHECK_FALSE(LoadFileIcon(path, 28).image);
}

TEST_CASE("theme: its fonts load, and a control measures itself with them") {
    Theme theme;
    theme.SetUiFont(UiFont::Inter);
    REQUIRE(theme.InitFonts());
    ButtonControl button;
    button.label = L"Save clip";
    const LayoutContext ctx{1, &theme};
    const Size          size = button.Measure({}, ctx);
    button.label             = L"Save clip and open its folder";
    CHECK(size.width > 0);
    CHECK(size.height > 0);
    CHECK(button.Measure({}, ctx).width > size.width);
}

}  // namespace ombra::test
