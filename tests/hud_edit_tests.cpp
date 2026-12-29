// The panels being arranged (hud_edit.h): what each edit writes, and what it leaves alone.
#include "ombra-ui/hud_edit.h"

#include <doctest/doctest.h>

using namespace ombra;
using namespace ombra_ui;

namespace {

HudLayout Layout(const std::string& json) { return ParseHudLayout(ParseJson(json)); }
std::string Written(const HudEdit& e) { return WriteJsonCompact(SerializeHudLayout(e.Layout())); }

std::string Order(const HudEdit& e) {
    std::string out;
    for (const HudPlace& p : e.Places()) out += p.how.id;
    return out;
}

const std::vector<HudEdit::Name> kThree = {{"x", "a"}, {"x", "b"}, {"y", "c"}};

}  // namespace

TEST_CASE("hud edit: an option changes one panel and moves none") {
    HudEdit e({}, "", kThree);
    CHECK(Order(e) == "abc");
    CHECK_FALSE(e.Dirty());
    e.Change(2, [](HudPanel& p) { p.size = HudSize::kLarge; });
    CHECK(Order(e) == "abc");
    CHECK(e.Get(2).size == HudSize::kLarge);
    CHECK(e.Get(0).size == HudSize::kMedium);
    CHECK(e.Get(2).spot.empty());  // still wherever notifications aren't
    CHECK(e.Dirty());
    e.Change(2, [](HudPanel& p) { p.size = HudSize::kMedium; });
    CHECK_FALSE(e.Dirty());
}

TEST_CASE("hud edit: a panel moves to a spot and within it") {
    HudEdit e({}, "", kThree);
    e.Move(2, "", 0);
    CHECK(Order(e) == "cab");
    CHECK(e.Get(2).spot.empty());
    e.Move(2, "", std::nullopt);
    CHECK(Order(e) == "abc");
    CHECK_FALSE(e.Dirty());
    e.Move(0, "bottom_left", 2);
    CHECK(Order(e) == "bac");
    CHECK(e.Get(0).spot == "bottom_left");
    e.Move(0, "top_left", 0);  // before itself
    CHECK(Order(e) == "bac");
    CHECK(e.Get(0).spot == "top_left");
    e.Discard();
    CHECK(Order(e) == "abc");
    CHECK_FALSE(e.Dirty());
}

TEST_CASE("hud edit: a panel stepped to another spot and back is no edit") {
    HudEdit e({}, "", kThree);
    e.Step(2, "top_left", "top_right");
    CHECK(e.Get(2).spot == "top_left");
    CHECK(e.Dirty());
    e.Step(2, "top_right", "top_right");
    CHECK(e.Get(2).spot.empty());
    CHECK_FALSE(e.Dirty());

    // One saved in that very spot stays named.
    HudEdit named(Layout(R"([{"game":"","panels":[{"addon":"y","id":"c","spot":"top_right"}]}])"), "", {kThree[2]});
    named.Step(0, "top_left", "top_right");
    named.Step(0, "top_right", "top_right");
    CHECK(named.Get(0).spot == "top_right");
    CHECK_FALSE(named.Dirty());
}

TEST_CASE("hud edit: two panels trade places, and back is no edit") {
    HudEdit e(Layout(R"([{"game":"","panels":[{"addon":"x","id":"a"},{"addon":"off","id":"z"},{"addon":"x","id":"b","spot":"top_left"},{"addon":"y","id":"c"}]}])"),
              "", kThree);
    e.Swap(0, 2);
    CHECK(Order(e) == "cba");
    CHECK(e.Get(0).spot.empty());
    CHECK(e.Get(1).spot == "top_left");
    CHECK(e.Layout()[0].panels[1].addon == "off");
    CHECK(e.Dirty());
    e.Swap(0, 2);
    CHECK_FALSE(e.Dirty());
    e.Swap(0, 3);  // not one of them
    CHECK_FALSE(e.Dirty());
}

TEST_CASE("hud edit: panels and games not given are kept") {
    const std::string other = R"({"game":"other.exe","panels":[{"addon":"x","id":"a","hidden":true}]})";
    HudEdit e(Layout(R"([{"game":"","panels":[{"addon":"off","id":"z","spot":"top_left"},{"addon":"x","id":"b"}]},)" + other + "]"),
              "cs2.exe", kThree);
    CHECK(Order(e) == "bac");
    e.Move(1, "top_left", std::nullopt);
    e.Reset();
    CHECK(Order(e) == "abc");
    const HudLayout now = Layout(Written(e));
    REQUIRE(now.size() == 2);
    REQUIRE(now[0].panels.size() == 4);
    CHECK(now[0].panels[0].addon == "off");
    CHECK(now[0].panels[0].spot == "top_left");
    CHECK(now[1].game == "other.exe");
    REQUIRE(now[1].panels.size() == 1);
    CHECK(now[1].panels[0].hidden);
}

TEST_CASE("hud edit: a layout for one game starts as the one for all, then goes its own way") {
    HudEdit e(Layout(R"([{"game":"","panels":[{"addon":"off","id":"z"},{"addon":"x","id":"b","spot":"top_left"}]}])"), "CS2.exe", kThree);
    CHECK_FALSE(e.OnlyThisGame());
    e.SetOnlyThisGame(true);
    CHECK(e.OnlyThisGame());
    CHECK(e.Dirty());
    CHECK(Order(e) == "bac");
    CHECK(e.Get(1).spot == "top_left");
    e.Change(1, [](HudPanel& p) { p.hidden = true; });
    const HudLayout both = Layout(Written(e));
    REQUIRE(both.size() == 2);
    CHECK_FALSE(ArrangeHud(both, "", kThree)[0].how.hidden);
    CHECK(ArrangeHud(both, "cs2.exe", kThree)[0].how.hidden);
    CHECK(both[1].panels.size() == 4);  // the add-on that is off keeps its place there too

    e.SetOnlyThisGame(false);
    CHECK_FALSE(e.Get(1).hidden);
    CHECK_FALSE(e.Dirty());
    HudEdit resumed(e.Layout(), "cs2.exe", kThree), other(e.Layout(), "dota2.exe", kThree);
    resumed.Resume(e);
    resumed.SetOnlyThisGame(true);
    CHECK(resumed.Get(1).hidden);
    other.Resume(e);  // another game runs by now
    other.SetOnlyThisGame(true);
    CHECK_FALSE(other.Get(1).hidden);
    e.SetOnlyThisGame(true);  // a look at the other one loses nothing
    CHECK(e.Get(1).hidden);
    e.Saved(e.Layout());
    CHECK_FALSE(e.Dirty());
    e.SetOnlyThisGame(false);
    CHECK(e.Dirty());
    e.Discard();
    CHECK(e.OnlyThisGame());
    e.Reset();
    CHECK_FALSE(e.Get(1).hidden);
    CHECK(e.Get(1).spot.empty());

    HudEdit desktop({}, "", kThree);
    desktop.SetOnlyThisGame(true);
    CHECK_FALSE(desktop.OnlyThisGame());
}
