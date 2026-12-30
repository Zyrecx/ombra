// Controls (ui/controls.h): behaviour that doesn't need a device.
#include <filesystem>
#include <doctest/doctest.h>

#include "ombra-ui/ui/characters.h"
#include "ombra-ui/ui/containers.h"
#include "ombra-ui/ui/controls.h"
#include "ombra-ui/ui/system.h"

#include <windows.h>

#include <algorithm>
#include <cstdlib>
#include <ctime>

using namespace ombra_ui;

namespace {

TemplateFieldControl NameField(const std::wstring& text) {
    TemplateFieldControl f;
    f.tokens = {{L"{game}", L"Game", L"Valorant"}, {L"{date}", L"Date", L"2026-10-29"},
                {L"{time}", L"Time", L"00-21-33"}, {L"{monitor_suffix}", L"Monitor", L""}};
    f.suffix = L".mp4";
    f.text = text;
    f.focused = true;
    return f;
}

}  // namespace

TEST_CASE("template field: known placeholders are chips, unknown ones stay text") {
    auto f = NameField(L"{game} {foo} {date}{monitor_suffix}");
    const auto chips = f.Chips();
    REQUIRE(chips.size() == 3);
    CHECK(chips[0].token == 0);
    CHECK(chips[1].pos == 13);
    CHECK(chips[2].token == 3);
    CHECK(f.Preview() == L"Valorant {foo} 2026-10-29.mp4");
}

TEST_CASE("template field: the caret and Backspace treat a chip as one character") {
    auto f = NameField(L"a{game}b");
    f.SetCaret(4);  // inside {game}: snapped past it
    CHECK(f.Caret() == 7);
    f.OnKeyDown(VK_LEFT);
    CHECK(f.Caret() == 1);  // one step jumps the whole chip
    f.OnKeyDown(VK_RIGHT);
    CHECK(f.Caret() == 7);
    f.OnKeyDown(VK_BACK);
    CHECK(f.text == L"ab");
    CHECK(f.Caret() == 1);
    f.SetCaret(1);
    f.text = L"a{date}b";
    f.OnKeyDown(VK_DELETE);
    CHECK(f.text == L"ab");
}

TEST_CASE("template field: typing the closing brace makes a chip; inserting puts one at the caret") {
    auto f = NameField(L"x");
    std::wstring last;
    f.on_change = [&](const std::wstring& t) { last = t; };
    f.SetCaret(0);
    for (wchar_t ch : std::wstring(L"{time}")) f.OnChar(ch);
    CHECK(f.text == L"{time}x");
    CHECK(f.Chips().size() == 1);
    CHECK(f.Caret() == 6);
    f.InsertToken(0);
    CHECK(f.text == L"{time}{game}x");
    CHECK(last == f.text);
    f.selected_chip = 0;  // a clicked chip: Backspace removes it, wherever the caret is
    f.OnKeyDown(VK_BACK);
    CHECK(f.text == L"{game}x");
}

TEST_CASE("template field: a full one takes no more, and a variable only whole") {
    auto f = NameField(L"{date} \u00b7");  // 9 bytes: the dot is two
    f.max_bytes = 15;
    f.SetCaret(f.text.size());
    f.InsertToken(0);  // six more: just fits
    CHECK(f.text == L"{date} \u00b7{game}");
    f.InsertToken(0);
    f.OnChar(L'x');
    f.Paste(L"xyz");
    CHECK(f.text == L"{date} \u00b7{game}");
    f.max_bytes = 18;
    f.OnChar(0xD83D);  // an emoji is four
    f.OnChar(0xDE00);
    CHECK(f.text == L"{date} \u00b7{game}");
    f.max_bytes = 19;
    f.OnChar(0xD83D);
    f.OnChar(0xDE00);
    CHECK(f.text == L"{date} \u00b7{game}\U0001F600");
}

TEST_CASE("template field: a spaced one keeps variables apart") {
    auto f = NameField(L"");
    f.spaced = true;
    f.InsertToken(0);
    f.InsertToken(1);
    CHECK(f.text == L"{game} {date}");
    for (wchar_t c : std::wstring(L" (")) f.OnChar(c);
    f.InsertToken(0);
    CHECK(f.text == L"{game} {date} ({game}");
    f.OnChar(L')');
    f.OnChar(L'x');
    f.InsertToken(0);
    CHECK(f.text == L"{game} {date} ({game})x {game}");

    f.text = L"{game}";
    f.SetCaret(0);
    f.InsertToken(1);
    CHECK(f.text == L"{date} {game}");
    CHECK(f.Caret() == 6);
    f.text = L"fps";
    f.SetCaret(0);
    f.InsertToken(1);
    CHECK(f.text == L"{date} fps");
}

TEST_CASE("template field: a pasted variable that doesn't fit is left out whole") {
    auto f = NameField(L"");
    f.max_bytes = 5;
    f.Paste(L"a {game}");
    CHECK(f.text == L"a ");
}

TEST_CASE("text field: an emoji needs room for both its halves") {
    TextFieldControl f;
    f.focused = true;
    f.max_length = 2;
    f.OnChar(L'a');
    f.OnChar(0xD83D);
    f.OnChar(0xDE00);
    CHECK(f.text == L"a");
    f.max_length = 3;
    f.OnChar(0xD83D);
    f.OnChar(0xDE00);
    CHECK(f.text == L"a\U0001F600");
}

TEST_CASE("template field: an emoji is one character, told once it is whole") {
    auto f = NameField(L"");
    int told = 0;
    f.on_change = [&](const std::wstring&) { ++told; };
    f.OnChar(0xDE00);  // the second half alone
    CHECK(f.text.empty());
    f.OnChar(0xD83D);
    CHECK(told == 0);
    CHECK(f.text.empty());
    f.OnChar(0xDE00);
    CHECK(told == 1);
    f.OnKeyDown(VK_LEFT);
    CHECK(f.Caret() == 0);
    f.OnKeyDown(VK_RIGHT);
    CHECK(f.Caret() == 2);
    f.OnKeyDown(VK_BACK);
    CHECK(f.text.empty());
    f.text = L"\U0001F600a";
    f.SetCaret(0);
    f.OnKeyDown(VK_DELETE);
    CHECK(f.text == L"a");
}

TEST_CASE("template field: refused characters, the empty fallback and a typed .mp4 in the preview") {
    auto f = NameField(L"a");
    f.accept_char = [](wchar_t c) { return c != L':'; };
    f.SetCaret(1);
    CHECK(f.OnChar(L':'));  // consumed, not typed
    CHECK(f.text == L"a");
    f.text = L"{game}.MP4";
    CHECK(f.Preview() == L"Valorant.mp4");  // the engine swaps the extension, it doesn't add a second
    f.text.clear();
    f.fallback = L"{game} {date}";
    CHECK(f.Preview() == L"Valorant 2026-10-29.mp4");
}

TEST_CASE("colour and position pickers: hit tests follow density and DPI") {
    for (Density d : {Density::Compact, Density::Default, Density::Comfortable}) {
        for (float s : {1.0f, 1.5f}) {
            CAPTURE(static_cast<int>(d));
            CAPTURE(s);
            Theme t;
            t.size.density = DensityScale(d);
            const LayoutContext ctx{s, &t};
            const Sizes& z = t.size;

            ColorPickerControl cp;
            cp.presets = {0xeeeeee, 0xa78bfa, 0x22d3ee, 0x5b9bff, 0x76b900};
            const Size m = cp.Measure(LayoutConstraints{}, ctx);
            cp.Arrange(Rect{100, 50, 100 + m.width, 50 + m.height}, ctx);
            const float step = (z.control_xs() + z.space_sm()) * s, left = 100 + z.space_xs() * s;
            const float cy = 50 + (z.space_xs() + z.control_xs() / 2) * s;
            for (int i = 0; i < 5; ++i) {
                cp.OnMouseMove(Point{left + i * step + z.control_xs() / 2 * s, cy});
                CHECK(cp.hovered_index == i);
            }
            const float custom_x = left + 5 * step + z.space_sm() * s + z.control_xs() / 2 * s;
            cp.OnMouseMove(Point{custom_x, cy});
            CHECK(cp.hovered_index == 5);
            cp.OnMouseMove(Point{custom_x + z.control_xs() * s, cy});  // the hex text
            CHECK(cp.hovered_index == -1);

            // The toast's place: each other place's outline hovers, the chosen one and the middle don't.
            for (const bool attached : {false, true}) {
                ToastPositionControl tc;
                tc.card.attached = attached;
                tc.selected = static_cast<int>(ToastSpot::BottomRight);
                const Size tm = tc.Measure(LayoutConstraints::Available(700 * s), ctx);
                tc.Arrange(Rect{10, 10, 10 + tm.width, 10 + tm.height}, ctx);
                const float pad = t.size.card_padding() * s, mid_x = 10 + tm.width / 2, mid_y = 10 + tm.height / 2;
                const float near_x = 10 + pad + 20 * s, far_x = 10 + tm.width - pad - 20 * s;
                const float top_y = 10 + t.size.space_md() * s * 2 + 4 * s, low_y = 10 + tm.height - t.size.space_md() * s * 2 - 4 * s;
                const Point spots[kToastSpots] = {{near_x, top_y}, {far_x, top_y}, {near_x, low_y},
                                                  {far_x, low_y},  {mid_x, top_y}, {mid_x, low_y}};  // ToastSpot's order
                for (int i = 0; i < kToastSpots; ++i) {
                    tc.OnMouseMove(spots[i]);
                    CHECK(tc.hovered_index == (i == tc.selected ? -1 : i));
                }
                tc.OnMouseMove(Point{mid_x, mid_y});
                CHECK(tc.hovered_index == -1);

                // The arrows walk the 3 x 2 grid and stop at its ends.
                tc.focused = true;
                const std::pair<UINT, ToastSpot> walk[] = {{VK_LEFT, ToastSpot::BottomCenter}, {VK_UP, ToastSpot::TopCenter},
                                                           {VK_LEFT, ToastSpot::TopLeft},      {VK_DOWN, ToastSpot::BottomLeft},
                                                           {VK_RIGHT, ToastSpot::BottomCenter}, {VK_RIGHT, ToastSpot::BottomRight}};
                for (const auto& [key, spot] : walk) {
                    CHECK(tc.OnKeyDown(key));
                    CHECK(tc.selected == static_cast<int>(spot));
                    CHECK(tc.card.spot == spot);
                }
                CHECK_FALSE(tc.OnKeyDown(VK_RIGHT));
            }
        }
    }
}

TEST_CASE("text helpers: UTF-8 lengths and endings") {
    CHECK(Utf8Bytes(L"a") == 1);
    CHECK(Utf8Bytes(L"\u00e9") == 2);
    CHECK(Utf8Bytes(L"\u20ac") == 3);
    CHECK(Utf8Bytes(L"\U0001F600") == 4);
    CHECK(EndsWithNoCase(L"Clip.MP4", L".mp4"));
    CHECK(EndsWithNoCase(L"Clip", L""));
    CHECK_FALSE(EndsWithNoCase(L"mp4", L".mp4"));
    CHECK_FALSE(EndsWithNoCase(L"Clip.mp3", L".mp4"));
}

TEST_CASE("dates: today, yesterday and another year in local time") {
    const int64_t   now = std::time(nullptr);
    const LocalTime t   = LocalAt(now), clock = LocalNow();
    CHECK(std::abs((t.hour * 60 + t.minute) - (clock.hour * 60 + clock.minute)) % (24 * 60 - 1) <= 1);
    const std::wstring bare = FormatWhen(now, true), today = FormatWhen(now), yesterday = FormatWhen(now - 86400);
    if (LocalNow().day == t.day) {  // not run across midnight
        CHECK(bare.size() == 5);
        CHECK(today == L"Today " + bare);
        CHECK(yesterday.rfind(L"Yesterday ", 0) == 0);
    }
    const LocalTime old = LocalAt(1'000'000'000);  // 2001-09-09 01:46:40 UTC
    CHECK(old.year == 2001);
    CHECK(old.second == 40);
    CHECK(FormatWhen(1'000'000'000) == (old.day == 9 ? L"Sep 9 2001" : L"Sep 8 2001"));
}

TEST_CASE("free space: asked of the nearest folder that exists, and held for pictures") {
    const std::wstring here = std::filesystem::temp_directory_path().parent_path().wstring();
    std::wstring folder = here + L"\\ombra-no-such-folder\\deeper";
    const auto real = FreeBytesNear(folder);
    REQUIRE(real);
    CHECK(folder == here);
    HoldFreeBytes(12345);
    CHECK(FreeBytesNear(folder) == 12345u);
    std::wstring nowhere = L"no-such-folder";
    CHECK_FALSE(FreeBytesNear(nowhere));
    HoldFreeBytes(0);
}

TEST_CASE("text field: a paste drops half an emoji and keeps the rest") {
    TextFieldControl f;
    f.focused = true;
    f.Paste(std::wstring{L'a', wchar_t(0xD83D), L'b', wchar_t(0xDE00), L'c', wchar_t(0xD83D), wchar_t(0xDE00), wchar_t(0xD83D)});
    CHECK(f.text == std::wstring{L'a', L'b', L'c', wchar_t(0xD83D), wchar_t(0xDE00)});
}

TEST_CASE("dates: summer and winter each use their own offset from UTC") {
    // A past year: some places have stopped changing their clocks since.
    TIME_ZONE_INFORMATION z{};
    REQUIRE(GetTimeZoneInformationForYear(2021, nullptr, &z));
    const int       change  = z.StandardDate.wMonth ? std::abs(z.DaylightBias - z.StandardBias) : 0;
    const LocalTime january = LocalAt(1'610'712'000), july = LocalAt(1'626'350'400);  // the 15th, 12:00 UTC
    const auto      minutes = [](const LocalTime& t) { return (t.day * 24 + t.hour) * 60 + t.minute; };
    CHECK(january.month == 1);
    CHECK(july.month == 7);
    // Only where the clocks change in spring and autumn: one of the two dates is in summer time.
    const auto between = [](int m, int a, int b) { return m >= a && m <= b; };
    const int  first = (std::min)(z.StandardDate.wMonth, z.DaylightDate.wMonth), last = (std::max)(z.StandardDate.wMonth, z.DaylightDate.wMonth);
    if (!change || (between(first, 2, 6) && between(last, 8, 12))) CHECK(std::abs(minutes(january) - minutes(july)) == change);
}
