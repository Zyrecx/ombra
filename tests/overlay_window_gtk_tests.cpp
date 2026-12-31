// The overlay's window on Linux without a desktop: frames, timers and what other threads post.

#include <doctest/doctest.h>

#include "ombra-ui/overlay_window_gtk.h"
#include "ombra-ui/ui/controls.h"
#include "ombra-ui/ui/draw_probe.h"
#include "ombra-ui/ui/theme.h"

#include <chrono>
#include <thread>

using namespace ombra_ui;

namespace {

struct Owner : WindowEvents {
    bool OnKey(const KeyEvent&) override { return false; }
    bool OnText(wchar_t) override { return false; }
    void OnPaste(const std::wstring&) override {}
    void OnPointerMove(Point) override {}
    void OnPointerDown(Point) override {}
    void OnPointerUp(Point) override {}
    void OnPointerCancel() override {}
    void OnPointerLeave() override {}
    void OnSecondaryDown(Point) override {}
    void OnContextMenu(std::optional<Point>) override {}
    void OnWheel(float) override {}
    void OnFocusLost() override {}
    void OnSystemThemeChanged() override {}
    void OnStatusTimer() override {}
    void OnMeterTimer() override {
        if (++meters == 3) window.Close();  // from inside its own callback
    }
    void OnFrameTick() override {}
    void OnPaint() override {}
    void OnPanelCards() override {}
    void OnEngineEvent(EngineEvent e) override { events.push_back(e); }
    void OnUserLeft() override {}
    void OnClose() override {}
    bool RecordingShortcut() const override { return false; }
    bool WantsPointerLeave() const override { return false; }
    bool StaysOpen() const override { return false; }

    int                      meters = 0;
    std::vector<EngineEvent> events;
    OverlayWindow            window{*this};
};

void Drain() {
    while (g_main_context_iteration(nullptr, FALSE)) {}
}

}  // namespace

TEST_CASE("overlay window: a headless frame is drawn again when asked, and read also after the close") {
    Owner o;
    CHECK_FALSE(o.window.Frame([](Canvas&) { return false; }));
    REQUIRE(o.window.CreateHeadless(8, 4, 1.5f));
    CHECK(o.window.Open());
    CHECK_FALSE(o.window.Visible());
    CHECK(o.window.Scale() == 1.5f);

    int calls = 0;
    CHECK(o.window.Frame([&](Canvas& c) {
        // The first go is thrown away: its red must not show.
        c.Fill({0, 0, calls ? 2.0f : 8.0f, 4}, 0, calls ? Color{0, 0, 1, 1} : Color{1, 0, 0, 1});
        return ++calls == 1;
    }));
    CHECK(calls == 2);
    o.window.Close();
    CHECK_FALSE(o.window.Open());

    std::vector<uint8_t> px;
    int                  w = 0, h = 0;
    REQUIRE(o.window.ReadFrame(px, w, h));
    CHECK(w == 8);
    CHECK(h == 4);
    REQUIRE(px.size() == 8 * 4 * 4);
    CHECK(px[0] == 255);  // blue comes first
    CHECK(px[2] == 0);
    CHECK(px[3] == 255);
    CHECK(px[4 * 4 + 3] == 0);  // nothing there
}

TEST_CASE("text fields: what is being composed shows at the caret, and isn't in the text yet") {
    Theme theme;
    theme.SetUiFont(UiFont::Inter);
    REQUIRE(theme.InitFonts());
    Owner o;
    REQUIRE(o.window.CreateHeadless(400, 200));
    DrawProbe  probe;
    const auto shown = [&](Control& f) {
        probe.Clear();
        g_draw_probe = &probe;
        o.window.Frame([&](Canvas& c) { return f.Draw(c, theme, 1.0f), false; });
        g_draw_probe = nullptr;
        std::wstring all;
        for (const DrawnText& t : probe.texts) all += t.text + L"|";
        return all;
    };
    TextFieldControl f;
    f.bounds      = {10, 10, 300, 42};
    f.focused     = true;
    f.placeholder = L"Name";
    f.text        = L"ab";
    f.SetCaret(1);
    CHECK(shown(f) == L"ab|");
    const float before  = Composing().at.left;
    Composing().text    = L"xyz";
    Composing().caret   = 3;
    CHECK(shown(f) == L"axyzb|");
    CHECK(f.text == L"ab");
    const float after = Composing().at.left;
    CHECK(after > before);
    Composing().caret = 1;
    shown(f);
    CHECK(Composing().at.left < after);
    f.text.clear();
    CHECK(shown(f) == L"xyz|");  // no placeholder behind it
    f.focused = false;
    CHECK(shown(f) == L"Name|");

    TemplateFieldControl n;
    n.tokens  = {{L"{game}", L"Game", L"Valorant"}};
    n.text    = L"a{game}b";
    n.bounds  = {10, 60, 390, 160};
    n.focused = true;
    n.SetCaret(7);  // right after the chip
    CHECK(shown(n).starts_with(L"a|b|xyz|Game|"));
    CHECK(n.text == L"a{game}b");
    Composing() = {};
    CHECK(shown(n).starts_with(L"a|b|Game|"));
}

TEST_CASE("overlay window: what is posted runs on the UI thread, and only while its window lives") {
    Owner o;
    int   ran = 0;
    o.window.Poster()([&] { ++ran; });  // no window yet
    REQUIRE(o.window.CreateHeadless(8, 8));
    const WindowPoster post = o.window.Poster();
    CHECK(post.Open());
    const auto  ui = std::this_thread::get_id();
    std::thread([&, post] {
        post([&] { ran += std::this_thread::get_id() == ui ? 1 : 100; });
    }).join();
    CHECK(ran == 0);
    Drain();
    CHECK(ran == 1);

    post([&] { ++ran; });  // due after the close
    o.window.Close();
    CHECK_FALSE(post.Open());
    REQUIRE(o.window.CreateHeadless(8, 8));
    CHECK_FALSE(post.Open());  // that was another window
    post([&] { ++ran; });
    Drain();
    CHECK(ran == 1);
}

TEST_CASE("overlay window: the engine's events reach the owner in order, and not after the close") {
    Owner o;
    REQUIRE(o.window.CreateHeadless(8, 8));
    const auto post = o.window.EventPoster();
    std::thread([&] {
        post(EngineEvent::kConnected);
        post(EngineEvent::kReplay);
    }).join();
    CHECK(o.events.empty());
    Drain();
    CHECK(o.events == std::vector<EngineEvent>{EngineEvent::kConnected, EngineEvent::kReplay});
    post(EngineEvent::kLost);
    o.window.Close();
    Drain();
    CHECK(o.events.size() == 2);
}

TEST_CASE("overlay window: Run ends when a timer closes the window, and the timers with it") {
    Owner o;
    REQUIRE(o.window.CreateHeadless(8, 8));
    o.window.SetMeterTicks(true);
    o.window.Run();
    CHECK(o.meters == 3);
    CHECK_FALSE(o.window.Open());
    std::this_thread::sleep_for(std::chrono::milliseconds(80));  // two more would be due
    Drain();
    CHECK(o.meters == 3);
}
