// The real overlay host on this system's own window, without a display: screens, input and closing. What the
// screens themselves do is in ui_tests.cpp; what the driver can script, in src/ombra-ui/driver.cpp.

#include <doctest/doctest.h>

#include "ombra-ui/overlay_host.h"
#include "ombra-ui/pipe_client.h"
#include "ombra-ui/ui/draw_probe.h"

#include "ombra/util.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace ombra::test {

using namespace ombra_ui;

namespace {

// An overlay with no engine, 1920x1080 at 100%.
class HeadlessOverlay {
public:
    HeadlessOverlay() {
#ifdef _WIN32
        SetSoftwareRendering(true);
#endif
        g_draw_probe = &probe_;
        started_     = host_.StartHeadless(1920, 1080, 1.0f, &client_);
        if (started_) Frame();
    }
    ~HeadlessOverlay() { g_draw_probe = nullptr; }
    HeadlessOverlay(const HeadlessOverlay&) = delete;
    HeadlessOverlay& operator=(const HeadlessOverlay&) = delete;

    bool           Started() const { return started_; }
    bool           Open() const { return host_.HeadlessOpen(); }
    ActiveScreen   Screen() const { return host_.ActiveScreenForTest(); }
    OverlayWindow& Window() { return host_.WindowForTest(); }
    OverlayHost&   Host() { return host_; }

    void Frame() {
        Window().RunFor(10);
        if (!Open()) return;
        probe_.Clear();
        host_.RenderForDriver();
    }
    std::optional<Point> Find(const std::wstring& text) const {
        for (const DrawnText& t : probe_.texts)
            if (t.text == text && !t.occluded) return Point{(t.rect.left + t.rect.right) / 2, (t.rect.top + t.rect.bottom) / 2};
        return std::nullopt;
    }
    void Click(Point at) {
        Window().SendButton(false, true, at);
        Window().SendButton(false, false, at);
        Frame();
    }
    bool ClickText(const std::wstring& text) {
        const auto at = Find(text);
        if (at) Click(*at);
        return at.has_value();
    }
    void Key(unsigned vk, unsigned mods = 0) {
        Window().SendKey(vk, true, mods);
        Window().SendKey(vk, false, mods);
        Frame();
    }
    std::vector<uint8_t> Pixels() {
        std::vector<uint8_t> bgra;
        int                  w = 0, h = 0;
        REQUIRE(host_.ReadFrame(bgra, w, h));
        CHECK(w == 1920);
        CHECK(h == 1080);
        REQUIRE(bgra.size() == size_t{1920} * 1080 * 4);
        return bgra;
    }

private:
    ComInit     com_;
    DrawProbe   probe_;
    PipeClient  client_;
    OverlayHost host_;
    bool        started_ = false;
};

}  // namespace

TEST_CASE("overlay host: starts on Home and draws it") {
    HeadlessOverlay overlay;
    REQUIRE(overlay.Started());
    CHECK(overlay.Open());
    CHECK(overlay.Screen() == ActiveScreen::Home);
    CHECK(overlay.Find(L"Instant Replay"));
    const std::vector<uint8_t> pixels = overlay.Pixels();
    CHECK(std::any_of(pixels.begin(), pixels.end(), [](uint8_t v) { return v > 200; }));
}

TEST_CASE("overlay host: a click opens Clips, the header goes back, Escape closes") {
    HeadlessOverlay overlay;
    REQUIRE(overlay.Started());
    REQUIRE(overlay.ClickText(L"Clips"));
    CHECK(overlay.Screen() == ActiveScreen::Clips);
    CHECK(overlay.Find(L"No clips yet"));
    const Rect back = overlay.Host().HeaderButtonBounds(false);
    overlay.Click({(back.left + back.right) / 2, (back.top + back.bottom) / 2});
    CHECK(overlay.Open());
    CHECK(overlay.Screen() == ActiveScreen::Home);
    overlay.Key(kKeyEscape);
    CHECK_FALSE(overlay.Open());
    // Input that was on its way finds no window.
    overlay.Window().SendKey(kKeyEscape, true);
    overlay.Window().SendText(L'a');
    overlay.Window().SendMove({10, 10});
    overlay.Window().SendButton(false, true, {10, 10});
    overlay.Window().SendButton(false, false, {10, 10});
    overlay.Window().SendWheel(1);
    overlay.Window().RunFor(1);
    CHECK_FALSE(overlay.Open());
}

TEST_CASE("overlay host: the header's buttons open Settings and close the overlay") {
    HeadlessOverlay overlay;
    REQUIRE(overlay.Started());
    const Rect gear = overlay.Host().HeaderButtonBounds(false);
    overlay.Click({(gear.left + gear.right) / 2, (gear.top + gear.bottom) / 2});
    CHECK(overlay.Screen() == ActiveScreen::Settings);
    CHECK(overlay.Find(L"Mouse cursor"));
    const Rect close = overlay.Host().HeaderButtonBounds(true);
    overlay.Click({(close.left + close.right) / 2, (close.top + close.bottom) / 2});
    CHECK_FALSE(overlay.Open());
}

TEST_CASE("overlay host: a changed setting offers Save until it is discarded") {
    HeadlessOverlay overlay;
    REQUIRE(overlay.Started());
    overlay.Host().SwitchScreen(ActiveScreen::Settings);
    overlay.Frame();
    CHECK_FALSE(overlay.Find(L"Save"));
    REQUIRE(overlay.ClickText(L"Only in games"));
    CHECK(overlay.Find(L"Save"));
    REQUIRE(overlay.ClickText(L"Discard"));
    CHECK_FALSE(overlay.Find(L"Save"));
    CHECK(overlay.Open());
}

TEST_CASE("overlay host: the pointer lights what it is over") {
    HeadlessOverlay overlay;
    REQUIRE(overlay.Started());
    const auto clips = overlay.Find(L"Clips");
    REQUIRE(clips);
    overlay.Window().SendMove({5, 1000});
    overlay.Frame();
    const std::vector<uint8_t> away = overlay.Pixels();
    overlay.Window().SendMove(*clips);
    overlay.Frame();
    CHECK(overlay.Pixels() != away);
    overlay.Window().SendMove({5, 1000});
    overlay.Frame();
    CHECK(overlay.Pixels() == away);
}

}  // namespace ombra::test
