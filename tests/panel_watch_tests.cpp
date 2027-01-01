#include "ombra/panel_watch.h"

#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace ombra;

namespace {

void SleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

struct Rig {
    std::mutex               mutex;
    std::vector<PanelScreen> looks;  // one each, the last one from then on
    size_t                   at = 0;
    std::vector<std::string> told;
    std::atomic<int>         looked{0};
    const uint32_t           period;
    PanelWatch               watch{[this](uint32_t) {
                             std::lock_guard<std::mutex> lock(mutex);
                             ++looked;
                             return at + 1 < looks.size() ? looks[at++] : looks[at];
                         },
                         [this] {
                             const auto now = watch.Now();
                             std::lock_guard<std::mutex> lock(mutex);
                             told.push_back(now ? PanelsShownName(now->game) : "");
                         },
                         period};
    explicit Rig(std::vector<PanelScreen> l, uint32_t period_ms = 5) : looks(std::move(l)), period(period_ms) {}
    size_t Told() {
        std::lock_guard<std::mutex> lock(mutex);
        return told.size();
    }
    void WaitLooks(int n) {
        for (int i = 0; i < 1000 && looked < n; ++i) SleepMs(5);
        REQUIRE(looked >= n);
    }
};

}  // namespace

TEST_CASE("panel watch: hidden and back at once") {
    using enum PanelsShown;
    Rig rig({kShown, kShown, kBehind, kShown, kBehind, kNoGame});
    CHECK_FALSE(rig.watch.Now());
    rig.watch.Watch(7);
    rig.WaitLooks(8);
    rig.watch.Stop();
    CHECK(rig.told == std::vector<std::string>{"shown", "behind", "shown", "behind", "no_game"});
}

TEST_CASE("panel watch: over a game that had its display to itself, back only when it lasts") {
    using enum PanelsShown;
    Rig rig({kFullscreen, kBehind, kShown, kFullscreen, kBehind, kShown, kShown, kBehind, kShown, kNoGame});
    rig.watch.Watch(7);
    rig.WaitLooks(12);
    rig.watch.Stop();
    CHECK(rig.told == std::vector<std::string>{"fullscreen", "behind", "fullscreen", "behind", "shown", "behind", "shown", "no_game"});
}

TEST_CASE("panel watch: a change of the window in front is looked at now, and once more") {
    using enum PanelsShown;
    Rig rig({kShown, kShown, kBehind, kShown}, 60'000);  // no timed look within the test
    rig.watch.Nudge();  // rests: nothing to look at
    SleepMs(20);
    CHECK(rig.looked == 0);
    rig.watch.Watch(7);
    rig.WaitLooks(1);
    rig.watch.Nudge();
    rig.WaitLooks(3);  // the second one finds the window gone
    for (int i = 0; i < 400 && rig.Told() < 2; ++i) SleepMs(5);
    rig.watch.Nudge();
    rig.WaitLooks(5);
    SleepMs(300);
    CHECK(rig.looked == 5);
    rig.watch.Stop();
    rig.watch.Nudge();
    CHECK(rig.told == std::vector<std::string>{"shown", "behind", "shown"});
}

TEST_CASE("panel watch: a change during a look is looked at after it") {
    std::atomic<int>  looked{0};
    std::atomic<bool> go{false};
    PanelWatch        watch([&](uint32_t) {
                         if (++looked == 1)
                             while (!go) SleepMs(1);
                         return PanelScreen(PanelsShown::kShown);
                     },
                     [] {}, 60'000);
    watch.Watch(7);
    for (int i = 0; i < 1000 && !looked; ++i) SleepMs(5);
    watch.Nudge();
    go = true;
    for (int i = 0; i < 400 && looked < 3; ++i) SleepMs(5);
    watch.Stop();
    CHECK(looked == 3);
}

TEST_CASE("panel watch: looks close together don't take a display off, uncover one or show over a fullscreen game") {
    PanelScreen both = PanelsShown::kFullscreen, less = PanelsShown::kShown;
    both.displays = {ActiveDisplay{"#A#1", "", "one", false, {}}, ActiveDisplay{"#B#1", "", "two", false, {}}};
    both.covered  = {"two"};
    less.displays = {both.displays[0]};
    Rig rig({both, less}, 60'000);
    rig.watch.Watch(7);
    rig.WaitLooks(1);
    for (int n = 3; n <= 7; n += 2) {
        rig.watch.Nudge();
        rig.WaitLooks(n);
    }
    SleepMs(20);
    const std::optional<PanelScreen> now = rig.watch.Now();
    rig.watch.Stop();
    CHECK(now == both);
    CHECK(rig.told.size() == 1);
}

TEST_CASE("panel watch: what has to last still comes while the window in front keeps changing") {
    PanelScreen film = PanelsShown::kFullscreen, free = PanelsShown::kShown;
    film.covered = {"two"};
    Rig rig({film, free}, 400);
    rig.watch.Watch(7);
    rig.WaitLooks(1);
    for (int i = 0; i < 60 && rig.Told() < 2; ++i) {  // closer together than a period
        rig.watch.Nudge();
        SleepMs(50);
    }
    const std::optional<PanelScreen> now = rig.watch.Now();
    rig.watch.Stop();
    CHECK(now == free);
}

TEST_CASE("panel watch: a game not yet seen without its display to itself comes back only when it lasts") {
    using enum PanelsShown;
    for (const PanelsShown away : {kNoGame, kBehind}) {
        Rig rig({away, kShown, kFullscreen});
        rig.watch.Watch(7);
        rig.WaitLooks(5);
        rig.watch.Stop();
        CHECK(rig.told == std::vector<std::string>{PanelsShownName(away), "fullscreen"});
    }
}

TEST_CASE("panel watch: rests without a game, and tells anew about another") {
    Rig rig({PanelsShown::kShown});
    SleepMs(20);
    CHECK(rig.looked == 0);
    rig.watch.Watch(7);
    rig.WaitLooks(2);
    CHECK(rig.watch.Now() == PanelsShown::kShown);
    rig.watch.Watch(std::nullopt);
    CHECK_FALSE(rig.watch.Now());
    SleepMs(20);  // a look under way ends
    const int after = rig.looked;
    SleepMs(40);
    CHECK(rig.looked == after);
    rig.watch.Watch(8);
    rig.WaitLooks(after + 2);
    rig.watch.Stop();
    CHECK(rig.told == std::vector<std::string>{"shown", "shown"});
}

TEST_CASE("panel watch: a display that comes or goes is told at once, also while the game's return waits") {
    PanelScreen alone = PanelsShown::kFullscreen, both = PanelsShown::kShown;
    both.displays = {ActiveDisplay{"#B#1", "", "two", false, {}}};
    Rig rig({alone, both, both});
    rig.watch.Watch(7);
    rig.WaitLooks(5);
    rig.watch.Stop();
    CHECK(rig.told == std::vector<std::string>{"fullscreen", "fullscreen", "shown"});
}

TEST_CASE("panel watch: a display is off once two looks miss it, and a look without any says nothing") {
    PanelScreen both = PanelsShown::kShown, one = PanelsShown::kShown;
    both.displays = {ActiveDisplay{"#A#1", "", "one", false, {}}, ActiveDisplay{"#B#1", "", "two", false, {}}};
    one.displays  = {both.displays[0]};
    {
        Rig rig({both, one, both, PanelsShown::kShown});
        rig.watch.Watch(7);
        rig.WaitLooks(8);
        const std::optional<PanelScreen> now = rig.watch.Now();
        rig.watch.Stop();
        REQUIRE(now);
        CHECK(now->displays.size() == 2);
        CHECK(rig.told.size() == 1);
    }
    Rig rig({both, one});
    rig.watch.Watch(7);
    rig.WaitLooks(5);
    const std::optional<PanelScreen> now = rig.watch.Now();
    rig.watch.Stop();
    REQUIRE(now);
    CHECK(now->displays.size() == 1);
}

TEST_CASE("panel watch: a display is covered at once, and free once two looks find it so") {
    PanelScreen free = PanelsShown::kNoGame, film = PanelsShown::kNoGame;
    film.covered = {"two"};
    Rig rig({free, film, free, film, free});
    rig.watch.Watch(0);  // the desktop, without a game
    rig.WaitLooks(8);
    const std::optional<PanelScreen> now = rig.watch.Now();
    rig.watch.Stop();
    REQUIRE(now);
    CHECK(now->covered.empty());
    CHECK(rig.told.size() == 3);
}

TEST_CASE("panel watch: a game without a window keeps the display of its last one") {
    PanelScreen up = PanelsShown::kShown;
    up.game_device = "one";
    Rig rig({up, PanelsShown::kNoGame});
    rig.watch.Watch(7);
    rig.WaitLooks(4);
    const std::optional<PanelScreen> now = rig.watch.Now();
    rig.watch.Stop();
    REQUIRE(now);
    CHECK(now->game == PanelsShown::kNoGame);
    CHECK(now->game_device == "one");
}
