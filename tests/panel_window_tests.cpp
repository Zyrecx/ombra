// The on-screen panels' feed (ombra/panel_feed.h) and what the drawing process makes of it
// (ombra-ui/panel_window.h), without a window.

#include <doctest/doctest.h>

#include "ombra-ui/panel_window.h"
#include "ombra/addon_path.h"
#include "ombra/json.h"
#include "ombra/panel_feed.h"

#include <wrl/client.h>

#include <string>

using namespace ombra;
using namespace ombra_ui;

namespace {

PanelFeed::Item Item(const char* id, const char* text, const char* spot = "top_left", bool in_clips = false) {
    const std::string json = std::string(R"({"panel":")") + id + R"(","layout":{"row":[{"text":")" + text + R"("}]}})";
    return {"an-addon", id, L"C:\\Add ons\\\u00e9", spot, false, in_clips, ParseJson(json)};
}

struct Fonts {
    Theme theme;
    Fonts() { REQUIRE(theme.InitFonts()); }
};

PanelFeed Feed(std::vector<PanelFeed::Item> panels) { return {1, std::move(panels)}; }

constexpr RECT kArea{0, 0, 1920, 1080};

}  // namespace

TEST_CASE("the panels' feed reads back as it was written, one line each") {
    PanelFeed feed;
    feed.game_pid = 4242;
    feed.panels   = {Item("fps", R"(a \"line\"\n)"), Item("hp", "100", "bottom_right", true)};
    feed.panels[1].scale   = 1.25;
    feed.panels[1].opacity = 0.4;
    feed.panels[1].content_opacity = 0.7;
    feed.panels[1].device = R"(\\.\DISPLAY2)";
    const std::string line = WritePanelFeed(feed);
    CHECK(line.find('\n') == line.size() - 1);
    const auto back = ReadPanelFeed(line);
    REQUIRE(back);
    CHECK(back->game_pid == 4242);
    REQUIRE(back->panels.size() == 2);
    CHECK(back->panels[0].addon == "an-addon");
    CHECK(back->panels[0].dir == feed.panels[0].dir);
    CHECK(JsonEquals(back->panels[0].panel, feed.panels[0].panel));
    CHECK(back->panels[1].id == "hp");
    CHECK(back->panels[1].spot == "bottom_right");
    CHECK(back->panels[1].in_clips);
    CHECK(back->panels[0].scale == 1);
    CHECK_FALSE(back->panels[0].opacity);
    CHECK(back->panels[1].scale == 1.25);
    CHECK(back->panels[1].opacity == 0.4);
    CHECK(back->panels[0].device.empty());
    CHECK(back->panels[1].device == R"(\\.\DISPLAY2)");
    CHECK_FALSE(back->panels[0].content_opacity);
    CHECK(back->panels[1].content_opacity == 0.7);
    CHECK_FALSE(ReadPanelFeed(R"({"game_pid":1)"));
    CHECK_FALSE(ReadPanelFeed(R"({"game_pid":1,"panels":[{}]})"));
}

TEST_CASE("the panels' feed keeps numbers exact") {
    PanelFeed feed = Feed({Item("graph", "")});
    feed.panels[0].panel = ParseJson(R"({"panel":"graph","layout":{"graph":[1234567.5,1234568.5],"min":1000000.1,"max":1000000.4}})");
    const auto back = ReadPanelFeed(WritePanelFeed(feed));
    REQUIRE(back);
    CHECK(JsonEquals(back->panels[0].panel, feed.panels[0].panel));
}

TEST_CASE("only the window whose panel changed looks different") {
    Fonts      fonts;
    PanelBoard board;
    board.Set(Feed({Item("fps", "60"), Item("hp", "100", "bottom_right")}));
    board.Place(fonts.theme, kArea, 1.0f);
    REQUIRE(board.Windows().size() == 2);
    const auto fps = board.Look(board.Windows()[0]), hp = board.Look(board.Windows()[1]);

    board.Set(Feed({Item("fps", "61"), Item("hp", "100", "bottom_right")}));
    board.Place(fonts.theme, kArea, 1.0f);
    REQUIRE(board.Windows().size() == 2);
    CHECK(board.Look(board.Windows()[0]) != fps);
    CHECK(board.Look(board.Windows()[1]) == hp);
}

TEST_CASE("a panel's buttons are found on the desktop, and the pointer stays on one through a new feed") {
    Fonts      fonts;
    PanelBoard board;
    const auto player = [](const char* icon) {
        PanelFeed::Item item = Item("player", "", "bottom_right");
        item.panel = ParseJson(std::string(R"({"panel":"player","pad":10,"layout":{"row":[{"button":"play","icon":")") + icon +
                               R"("},{"button":"next","icon":"next"}],"gap":4}})");
        return item;
    };
    const auto place = [&](const char* icon) {
        board.Set(Feed({player(icon)}));
        board.Place(fonts.theme, kArea, 1.0f);
        REQUIRE(board.Windows().size() == 1);
        return board.Look(board.Windows()[0]);
    };
    place("play");
    const RECT window  = board.Windows()[0].bounds;
    const auto buttons = board.Buttons(fonts.theme, 1.0f, board.Windows()[0]);
    REQUIRE(buttons.size() == 2);
    CHECK(buttons[0].id == PanelButtonId{"an-addon", "player", "play"});
    CHECK(buttons[0].at.left == window.left + 10);
    CHECK(buttons[1].at.left == window.left + 42);
    CHECK(buttons[1].at.right == window.right - 10);
    CHECK(buttons[1].at.top == window.top + 10);

    const auto rest = board.Look(board.Windows()[0]);
    board.SetPointed({"other", "player", "play"}, false);
    CHECK(board.Look(board.Windows()[0]) == rest);
    board.SetPointed(buttons[0].id, true);
    CHECK(board.Look(board.Windows()[0]) != rest);
    const auto pause = place("pause");
    board.SetPointed(buttons[0].id, true);  // it is so already
    CHECK(board.Look(board.Windows()[0]) == pause);
    board.SetPointed({}, false);
    CHECK(board.Look(board.Windows()[0]) != pause);
}

TEST_CASE("the user's size and opacity for a panel redraw it, and its size changes its card") {
    Fonts      fonts;
    PanelBoard board;
    PanelFeed  feed = Feed({Item("fps", "60")});
    const auto place = [&] {
        board.Set(feed);
        board.Place(fonts.theme, kArea, 1.0f);
        REQUIRE(board.Windows().size() == 1);
        return board.Look(board.Windows()[0]);
    };
    const auto width  = [&] { return board.Windows()[0].bounds.right - board.Windows()[0].bounds.left; };
    const auto before = place();
    const LONG w      = width();
    CHECK(place() == before);
    feed.panels[0].opacity = 0.4;
    const auto card = place();
    CHECK(card != before);
    CHECK(width() == w);
    feed.panels[0].content_opacity = 0.7;
    CHECK(place() != card);
    CHECK(width() == w);
    feed.panels[0].scale = 1.25;
    place();
    CHECK(width() > w);
}

TEST_CASE("a text of one width keeps its card's, whatever it says") {
    Fonts      fonts;
    const auto width = [&](const char* text, const char* limits) {
        PanelFeed::Item item = Item("song", "");
        item.panel = ParseJson(std::string(R"({"panel":"song","layout":{"row":[{"text":")") + text + '"' + limits + "}]}}");
        PanelBoard board;
        board.Set(Feed({item}));
        board.Place(fonts.theme, kArea, 1.0f);
        REQUIRE(board.Windows().size() == 1);
        return board.Windows()[0].bounds.right - board.Windows()[0].bounds.left;
    };
    constexpr char kShort[] = "Hi", kLong[] = "A title that goes on for much longer than the card has room for";
    CHECK(width(kShort, "") < width(kLong, ""));
    constexpr char kOne[] = R"(,"min_width":120,"max_width":120)";
    CHECK(width(kShort, kOne) == width(kLong, kOne));
    CHECK(width(kLong, R"(,"max_width":120)") == width(kLong, kOne));
    CHECK(width(kShort, R"(,"max_width":120)") == width(kShort, ""));
}

TEST_CASE("panels in one spot share a window unless clips treat them differently") {
    Fonts      fonts;
    PanelBoard board;
    board.Set(Feed({Item("a", "1"), Item("b", "2")}));
    board.Place(fonts.theme, kArea, 1.0f);
    REQUIRE(board.Windows().size() == 1);
    CHECK(board.Windows()[0].items.size() == 2);

    board.Set(Feed({Item("a", "1"), Item("b", "2", "top_left", true)}));
    board.Place(fonts.theme, kArea, 1.0f);
    CHECK(board.Windows().size() == 2);
}

TEST_CASE("a panel the drawing process can't read is left out") {
    Fonts           fonts;
    PanelBoard      board;
    PanelFeed::Item bad = Item("bad", "x");
    bad.panel           = ParseJson(R"({"panel":"bad"})");
    board.Set(Feed({bad, Item("good", "x")}));
    board.Place(fonts.theme, kArea, 1.0f);
    REQUIRE(board.Windows().size() == 1);
    CHECK(board.Windows()[0].items.size() == 1);
}

TEST_CASE("a panel's picture may be any shape, an icon only square, both of limited size") {
    const auto png = [](uint32_t w, uint32_t h) {
        std::string head("\x89PNG\r\n\x1a\n\0\0\0\x0dIHDR", 16);
        for (const uint32_t n : {w, h})
            for (int shift = 24; shift >= 0; shift -= 8) head += static_cast<char>(n >> shift & 0xff);
        return head;
    };
    std::string error;
    CHECK(CheckAddonPicture(png(300, 100), 1000, error));
    CHECK_FALSE(CheckAddonIcon(png(300, 100), 1000, error));
    CHECK(error == "\"icon\" isn't square");
    CHECK(CheckAddonIcon(png(300, 300), 1000, error));
    CHECK_FALSE(CheckAddonPicture(png(300, 1025), 1000, error));
    CHECK_FALSE(CheckAddonPicture(png(1025, 300), 1000, error));
    CHECK_FALSE(CheckAddonPicture(png(300, 0), 1000, error));
    CHECK_FALSE(CheckAddonPicture(png(300, 100), kAddonIconMaxBytes + 1, error));
    CHECK(error == "\"picture\" is over 512 KB");
}
