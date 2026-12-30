// set_config's hotkey validation (config.cpp) and the engine's live rebind/suspend path
// (HotkeyRegistry, hotkeys.h). Headless, no GPU. The specs themselves: hotkey_spec_tests.cpp.
//
// Registry tests run under the polling policy with Ctrl+Alt+Shift+F2x combos: polling claims nothing
// system-wide (no RegisterHotKey, no hook), and nobody presses those while the suite runs.

#include <doctest/doctest.h>

#include "ombra/config.h"
#include "ombra/hotkey_spec.h"
#include "ombra/hotkeys.h"
#include "ombra/json.h"

#include <windows.h>

#include <atomic>
#include <string>
#include <thread>
#include <vector>

namespace ombra::test {

namespace {

JsonValue Patch(const char* key, const char* value) {
    JsonValue o = JsonValue::MakeObject();
    o.Set(key, JsonValue::MakeStr(value));
    return o;
}

bool Rejected(const ConfigPatchResult& r, const std::string& key) {
    for (const auto& issue : r.rejected) {
        if (issue.key == key) return true;
    }
    return false;
}

}  // namespace

TEST_CASE("config: a hotkey patch is canonicalised, and a bad or duplicate one is refused") {
    Config cfg;
    REQUIRE(cfg.hotkeys_save_replay == "Alt+F10");

    // Record's default is Alt+F9: an invalid Record goes back to it, so Save can't keep it too.
    {
        Config clash;
        const std::string record = clash.hotkeys_toggle_record, save = clash.hotkeys_save_replay;
        REQUIRE(record == "Alt+F9");
        JsonValue patch = JsonValue::MakeObject();
        patch.Set("hotkeys.save_replay", JsonValue::MakeStr(record));
        patch.Set("hotkeys.toggle_record", JsonValue::MakeStr("invalid"));
        ApplyConfigPatch(clash, patch);
        CHECK(clash.hotkeys_toggle_record == record);
        CHECK(clash.hotkeys_save_replay == save);
    }

    auto r = ApplyConfigPatch(cfg, Patch("hotkeys.save_replay", "ctrl+shift+s"));
    CHECK_FALSE(Rejected(r, "hotkeys.save_replay"));
    CHECK(cfg.hotkeys_save_replay == "Ctrl+Shift+S");

    r = ApplyConfigPatch(cfg, Patch("hotkeys.save_replay", "S"));
    CHECK(Rejected(r, "hotkeys.save_replay"));
    CHECK(cfg.hotkeys_save_replay == "Ctrl+Shift+S");

    // Same combo as the screenshot hotkey, spelled differently.
    r = ApplyConfigPatch(cfg, Patch("hotkeys.save_replay", "alt+f1"));
    CHECK(Rejected(r, "hotkeys.save_replay"));
    CHECK(cfg.hotkeys_save_replay == "Ctrl+Shift+S");

    // A swap in one patch is fine: the result has no duplicate.
    JsonValue swap = JsonValue::MakeObject();
    swap.Set("hotkeys.screenshot", JsonValue::MakeStr("Alt+F9"));
    swap.Set("hotkeys.toggle_record", JsonValue::MakeStr("Alt+F1"));
    r = ApplyConfigPatch(cfg, swap);
    CHECK(r.rejected.empty());
    CHECK(cfg.hotkeys_screenshot == "Alt+F9");
    CHECK(cfg.hotkeys_toggle_record == "Alt+F1");

    // The buffer toggle has no shortcut by default; one can be set and taken away again.
    CHECK(cfg.hotkeys_toggle_buffer.empty());
    r = ApplyConfigPatch(cfg, Patch("hotkeys.toggle_buffer", "alt+f8"));
    CHECK_FALSE(Rejected(r, "hotkeys.toggle_buffer"));
    CHECK(cfg.hotkeys_toggle_buffer == "Alt+F8");
    r = ApplyConfigPatch(cfg, Patch("hotkeys.save_replay", "Alt+F8"));
    CHECK(Rejected(r, "hotkeys.save_replay"));  // the toggle has it now
    r = ApplyConfigPatch(cfg, Patch("hotkeys.toggle_buffer", ""));
    CHECK_FALSE(Rejected(r, "hotkeys.toggle_buffer"));
    CHECK(cfg.hotkeys_toggle_buffer.empty());
    // Record has one by default and can still have none.
    r = ApplyConfigPatch(cfg, Patch("hotkeys.toggle_record", ""));
    CHECK_FALSE(Rejected(r, "hotkeys.toggle_record"));
    CHECK(cfg.hotkeys_toggle_record.empty());
    // One with a default too, and none clashes with none.
    r = ApplyConfigPatch(cfg, Patch("hotkeys.overlay", ""));
    CHECK_FALSE(Rejected(r, "hotkeys.overlay"));
    CHECK(cfg.hotkeys_overlay.empty());
    r = ApplyConfigPatch(cfg, Patch("hotkeys.save_replay", ""));
    CHECK_FALSE(Rejected(r, "hotkeys.save_replay"));
    CHECK(cfg.hotkeys_save_replay.empty());
}

TEST_CASE("migration: a config from before Record's default keeps its keys; a current one is untouched") {
    // Written in full by an older version: the toggle on Alt+F9, no Record key at all.
    JsonValue old_root = ParseJson(R"({"hotkeys": {"save_replay": "Alt+F10", "toggle_buffer": "Alt+F9"}})");
    CHECK(MigrateLegacyConfig(old_root));
    Config old_cfg;
    CHECK(ApplyConfigPatch(old_cfg, old_root).rejected.empty());
    CHECK(old_cfg.hotkeys_toggle_buffer == "Alt+F9");
    CHECK(old_cfg.hotkeys_toggle_record.empty());

    // A partial file (hand-edited) from then had the toggle on its default, Alt+F9: it keeps that.
    JsonValue sparse_root = ParseJson(R"({"buffer": {"seconds": 60}})");
    CHECK(MigrateLegacyConfig(sparse_root));
    Config sparse_cfg;
    CHECK(ApplyConfigPatch(sparse_cfg, sparse_root).rejected.empty());
    CHECK(sparse_cfg.hotkeys_toggle_buffer == "Alt+F9");
    CHECK(sparse_cfg.hotkeys_toggle_record.empty());

    // A file that has the Record key (written since it existed), even empty, stays as it is.
    JsonValue cur_root = ParseJson(R"({"config_version": 2, "hotkeys": {"toggle_buffer": "Alt+F9", "toggle_record": ""}})");
    CHECK_FALSE(MigrateLegacyConfig(cur_root));
    Config cur_cfg;
    CHECK(ApplyConfigPatch(cur_cfg, cur_root).rejected.empty());
    CHECK(cur_cfg.hotkeys_toggle_buffer == "Alt+F9");
    CHECK(cur_cfg.hotkeys_toggle_record.empty());

    // A new install writes the new defaults: Record on Alt+F9, the toggle unbound.
    const Config fresh;
    CHECK(fresh.hotkeys_toggle_record == "Alt+F9");
    CHECK(fresh.hotkeys_toggle_buffer.empty());
}

TEST_CASE("migration: the old poll default becomes auto once; a later choice of poll stays") {
    JsonValue old_root = ParseJson(R"({"hotkeys": {"backend": "poll", "toggle_record": ""}})");
    CHECK(MigrateLegacyConfig(old_root));
    Config old_cfg;
    CHECK(ApplyConfigPatch(old_cfg, old_root).rejected.empty());  // config_version is no unknown key
    CHECK(old_cfg.hotkeys_backend == "auto");

    // A migrated (or new) file, with the user picking poll afterwards: left alone.
    JsonValue chosen_root =
        ParseJson(R"({"config_version": 2, "hotkeys": {"backend": "poll", "toggle_record": ""}})");
    CHECK_FALSE(MigrateLegacyConfig(chosen_root));
    Config chosen_cfg;
    CHECK(ApplyConfigPatch(chosen_cfg, chosen_root).rejected.empty());
    CHECK(chosen_cfg.hotkeys_backend == "poll");

    // A hand-broken version counts as current: repaired, the user's poll kept.
    JsonValue broken_root =
        ParseJson(R"({"config_version": "1", "hotkeys": {"backend": "poll", "toggle_record": ""}})");
    CHECK(MigrateLegacyConfig(broken_root));
    Config broken_cfg;
    CHECK(ApplyConfigPatch(broken_cfg, broken_root).rejected.empty());
    CHECK(broken_cfg.hotkeys_backend == "poll");

    // An old file on another method keeps it.
    JsonValue ll_root = ParseJson(R"({"hotkeys": {"backend": "ll_hook", "toggle_record": ""}})");
    CHECK(MigrateLegacyConfig(ll_root));
    Config ll_cfg;
    CHECK(ApplyConfigPatch(ll_cfg, ll_root).rejected.empty());
    CHECK(ll_cfg.hotkeys_backend == "ll_hook");
}

TEST_CASE("migration: the old p4 default becomes auto once; a later choice of p4 stays") {
    JsonValue old_root = ParseJson(R"({"config_version": 1, "encode": {"preset": "p4"}, "hotkeys": {"toggle_record": ""}})");
    CHECK(MigrateLegacyConfig(old_root));
    Config old_cfg;
    CHECK(ApplyConfigPatch(old_cfg, old_root).rejected.empty());
    CHECK(old_cfg.encode_preset == "auto");

    JsonValue chosen_root = ParseJson(R"({"config_version": 2, "encode": {"preset": "p4"}, "hotkeys": {"toggle_record": ""}})");
    CHECK_FALSE(MigrateLegacyConfig(chosen_root));
    Config chosen_cfg;
    CHECK(ApplyConfigPatch(chosen_cfg, chosen_root).rejected.empty());
    CHECK(chosen_cfg.encode_preset == "p4");

    JsonValue other_root = ParseJson(R"({"config_version": 1, "encode": {"preset": "p2"}, "hotkeys": {"toggle_record": ""}})");
    CHECK(MigrateLegacyConfig(other_root));
    Config other_cfg;
    CHECK(ApplyConfigPatch(other_cfg, other_root).rejected.empty());
    CHECK(other_cfg.encode_preset == "p2");

    CHECK(Config{}.encode_preset == "auto");
}

TEST_CASE("hotkey registry: an action with no shortcut is neither bound nor reported") {
    HotkeyRegistry reg({{1, "hotkeys.save_replay", "Ctrl+Alt+Shift+F20", [] {}},
                        {5, "hotkeys.toggle_record", "", [] {}}},
                       HotkeyPolicy::kPolling);
    reg.ApplyPending();
    REQUIRE(reg.Status().bindings.size() == 1);
    CHECK(reg.Status().bindings[0].key == "hotkeys.save_replay");

    reg.RequestBindings(HotkeyPolicy::kPolling, {{"hotkeys.toggle_record", "ctrl+alt+shift+f19"}});
    reg.ApplyPending();
    REQUIRE(reg.Status().bindings.size() == 2);
    CHECK(reg.Status().bindings[1].spec == "Ctrl+Alt+Shift+F19");
    CHECK(reg.Status().bindings[1].ok);

    // Unparseable, with no default to fall back on: no shortcut, not a guess.
    reg.RequestBindings(HotkeyPolicy::kPolling, {{"hotkeys.toggle_record", "garbage"}});
    reg.ApplyPending();
    CHECK(reg.Status().bindings.size() == 1);
    reg.RequestBindings(HotkeyPolicy::kPolling, {{"hotkeys.toggle_record", "ctrl+alt+shift+f19"}});
    reg.ApplyPending();
    reg.RequestBindings(HotkeyPolicy::kPolling, {{"hotkeys.toggle_record", ""}});
    reg.ApplyPending();
    CHECK(reg.Status().bindings.size() == 1);

    // Empty for an action with a default: none either. Unparseable: its default.
    reg.RequestBindings(HotkeyPolicy::kPolling, {{"hotkeys.save_replay", ""}});
    reg.ApplyPending();
    CHECK(reg.Status().bindings.empty());
    reg.RequestBindings(HotkeyPolicy::kPolling, {{"hotkeys.save_replay", "garbage"}});
    reg.ApplyPending();
    REQUIRE(reg.Status().bindings.size() == 1);
    CHECK(reg.Status().bindings[0].spec == "Ctrl+Alt+Shift+F20");
}

namespace {

std::vector<HotkeyActionSpec> NoopActions() {
    return {
        {1, "hotkeys.save_replay", "Ctrl+Alt+Shift+F20", [] {}},
        {2, "hotkeys.screenshot", "Ctrl+Alt+Shift+F21", [] {}},
        {3, "hotkeys.toggle_buffer", "Ctrl+Alt+Shift+F22", [] {}},
        {4, "hotkeys.overlay", "Ctrl+Alt+Shift+F23", [] {}},
    };
}

const HotkeyBindingStatus* Find(const HotkeyStatus& s, const std::string& key) {
    for (const auto& b : s.bindings) {
        if (b.key == key) return &b;
    }
    return nullptr;
}

}  // namespace

TEST_CASE("hotkey registry: live rebind, suspend and resume under polling") {
    HotkeyRegistry reg(NoopActions(), HotkeyPolicy::kPolling);
    reg.ApplyPending();
    HotkeyStatus s = reg.Status();
    CHECK(s.policy == "poll");
    CHECK_FALSE(s.suspended);
    REQUIRE(s.bindings.size() == 4);
    for (const auto& b : s.bindings) {
        CHECK(b.ok);
        CHECK(b.backend == "poll");
    }

    reg.RequestBindings(HotkeyPolicy::kPolling, {{"hotkeys.save_replay", "ctrl+alt+shift+f19"}});
    reg.ApplyPending();
    s = reg.Status();
    REQUIRE(Find(s, "hotkeys.save_replay"));
    CHECK(Find(s, "hotkeys.save_replay")->spec == "Ctrl+Alt+Shift+F19");
    CHECK(Find(s, "hotkeys.overlay")->spec == "Ctrl+Alt+Shift+F23");

    // Unparseable falls back to that action's default instead of leaving it unbound.
    reg.RequestBindings(HotkeyPolicy::kPolling, {{"hotkeys.overlay", "garbage"}});
    reg.ApplyPending();
    CHECK(Find(reg.Status(), "hotkeys.overlay")->spec == "Ctrl+Alt+Shift+F23");
    CHECK(Find(reg.Status(), "hotkeys.overlay")->ok);

    reg.RequestSuspend(true);
    reg.ApplyPending();
    s = reg.Status();
    CHECK(s.suspended);
    CHECK(s.bindings.empty());

    // A rebind while suspended waits for the resume.
    reg.RequestBindings(HotkeyPolicy::kPolling, {{"hotkeys.screenshot", "Ctrl+Alt+Shift+F18"}});
    reg.ApplyPending();
    CHECK(reg.Status().suspended);

    reg.RequestSuspend(false);
    reg.ApplyPending();
    s = reg.Status();
    CHECK_FALSE(s.suspended);
    REQUIRE(s.bindings.size() == 4);
    CHECK(Find(s, "hotkeys.screenshot")->spec == "Ctrl+Alt+Shift+F18");
    CHECK(Find(s, "hotkeys.save_replay")->spec == "Ctrl+Alt+Shift+F19");
}

namespace {

// A real TrackPopupMenu on a separate desktop, so nothing shows or takes focus.
// WM_HOTKEY is posted rather than pressed: posting to the window is what RegisterHotKey(hwnd) does.
struct MenuRun {
    HotkeyRegistry* reg = nullptr;
    bool in_menu = false, entered = false;
    int  window_hotkeys_in_menu = 0, thread_hotkeys = 0;
    DWORD tid = 0;
};
MenuRun* g_menu_run = nullptr;

LRESULT CALLBACK MenuTestWndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    MenuRun* run = g_menu_run;
    if (msg == WM_ENTERMENULOOP) {
        run->in_menu = run->entered = true;
        PostMessageW(hwnd, WM_HOTKEY, 1, 0);          // what the engine does now
        PostThreadMessageW(run->tid, WM_HOTKEY, 2, 0);  // what it did: the menu's loop drops this
        SetTimer(hwnd, 7, 100, nullptr);
        return 0;
    }
    if (msg == WM_TIMER && wparam == 7) {
        KillTimer(hwnd, 7);
        EndMenu();
        return 0;
    }
    if (msg == WM_EXITMENULOOP) run->in_menu = false;
    if (run && run->reg && run->reg->HandleWindowMessage(hwnd, msg, wparam, lparam)) return 0;
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

void RunMenuOnOwnDesktop(MenuRun* run, bool* registered) {
    run->tid = GetCurrentThreadId();
    HDESK original = GetThreadDesktop(run->tid);
    HDESK desk =CreateDesktopW(L"ombra-tests-menu", nullptr, nullptr, 0, GENERIC_ALL, nullptr);
    if (!desk || !SetThreadDesktop(desk)) return;
    {
        WNDCLASSW wc{};
        wc.lpfnWndProc   = MenuTestWndProc;
        wc.hInstance     = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"OmbraTestsMenuOwner";
        RegisterClassW(&wc);
        HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_POPUP, 0, 0, 10, 10, nullptr, nullptr,
                                    wc.hInstance, nullptr);

        std::vector<HotkeyActionSpec> actions = NoopActions();
        actions[0].action = [run] { if (run->in_menu) run->window_hotkeys_in_menu++; };
        actions[1].action = [run] { run->thread_hotkeys++; };
        HotkeyRegistry reg(std::move(actions), HotkeyPolicy::kRegisterHotKey);
        reg.SetNotifyWindow(hwnd);
        reg.ApplyPending();
        *registered = reg.Status().bindings.size() == 4 && reg.Status().bindings[0].ok;
        run->reg = &reg;

        HMENU menu = CreatePopupMenu();
        AppendMenuW(menu, MF_STRING, 1, L"Item");
        TrackPopupMenu(menu, TPM_RIGHTBUTTON, 0, 0, 0, hwnd, nullptr);
        DestroyMenu(menu);

        // The engine's own pump after the menu: a dropped thread message must not still be queued.
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_HOTKEY) reg.DispatchWmHotkey(msg.wParam, msg.lParam, msg.time);
            else DispatchMessageW(&msg);
        }
        run->reg = nullptr;
        reg.Shutdown();
        DestroyWindow(hwnd);
    }
    SetThreadDesktop(original);
    CloseDesktop(desk);
}

}  // namespace

TEST_CASE("hotkey registry: a press during the tray menu's modal loop still fires") {
    MenuRun run;
    bool    registered = false;
    g_menu_run = &run;
    std::thread(RunMenuOnOwnDesktop, &run, &registered).join();
    g_menu_run = nullptr;
    REQUIRE(run.entered);  // the menu's loop really ran
    CHECK(registered);
    CHECK(run.window_hotkeys_in_menu == 1);
    CHECK(run.thread_hotkeys == 0);
}

namespace {
std::atomic<bool> g_fake_combo_down{false};
std::atomic<int>  g_fake_combo_polls{0};  // one per pass of the poll loop: it reads the key once

SHORT FakeKeyState(int vk) {
    if (vk == VK_F20) ++g_fake_combo_polls;
    return g_fake_combo_down.load() && (vk == VK_MENU || vk == VK_F20) ? static_cast<SHORT>(0x8000) : 0;
}

// The pump loop's job, until `done` or a timeout far beyond any scheduling delay.
template <typename Done>
void PumpUntil(HotkeyManager& manager, Done done) {
    const ULONGLONG end = GetTickCount64() + 10000;
    while (GetTickCount64() < end) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_HOTKEY) manager.DispatchWmHotkey(msg.wParam, msg.lParam, msg.time);
        }
        if (done()) return;
        Sleep(5);
    }
}

// Waits out `polls` more passes of the poll loop. The first may have read the key before the
// caller changed it, so a pass that is sure to see a change needs polls >= 2.
void PumpPolls(HotkeyManager& manager, int polls) {
    const int target = g_fake_combo_polls.load() + polls;
    PumpUntil(manager, [&] { return g_fake_combo_polls.load() >= target; });
}
}  // namespace

// The action touches state only the pump thread owns (Tray's UI process handle), so a polled press
// must not run it on the poll thread.
TEST_CASE("hotkey manager: a polled press runs on the pump thread, once per press") {
    MSG unused;
    PeekMessageW(&unused, nullptr, 0, 0, PM_NOREMOVE);  // this thread gets its message queue
    HotkeyManager::SetKeyStateForTest(&FakeKeyState);
    g_fake_combo_down = false;
    {
        int   fired = 0;
        DWORD fired_on = 0;
        HotkeyManager manager(HotkeyPolicy::kPolling);
        REQUIRE(manager.Register(9, HotkeyBinding{"test", MOD_ALT, VK_F20, [&] {
            ++fired;
            fired_on = GetCurrentThreadId();
        }}).via_polling);

        g_fake_combo_down = true;
        PumpUntil(manager, [&] { return fired == 1; });
        PumpPolls(manager, 10);  // held throughout: no repeat
        CHECK(fired == 1);
        CHECK(fired_on == GetCurrentThreadId());

        g_fake_combo_down = false;
        PumpPolls(manager, 2);
        g_fake_combo_down = true;
        PumpUntil(manager, [&] { return fired == 2; });
        CHECK(fired == 2);
        manager.UnregisterAll();
    }
    g_fake_combo_down = false;
    HotkeyManager::SetKeyStateForTest(nullptr);
}

// ShadowPlay holding Alt+F10 is the common case: under auto the binding must still work, by polling.
TEST_CASE("hotkey manager: under auto a combo another registration holds falls back to polling") {
    MSG unused;
    PeekMessageW(&unused, nullptr, 0, 0, PM_NOREMOVE);
    const UINT mods = MOD_CONTROL | MOD_ALT | MOD_SHIFT;
    REQUIRE(RegisterHotKey(nullptr, 0x7001, mods | MOD_NOREPEAT, VK_F21));  // the "other app"
    {
        HotkeyManager manager(HotkeyPolicy::kAuto);
        const auto result = manager.Register(7, HotkeyBinding{"test", mods, VK_F21, [] {}});
        CHECK(result.ok);
        CHECK(result.via_polling);
        CHECK_FALSE(result.via_ll_hook);
        manager.UnregisterAll();

        HotkeyManager strict(HotkeyPolicy::kRegisterHotKey);
        CHECK_FALSE(strict.Register(8, HotkeyBinding{"test", mods, VK_F21, [] {}}).ok);
    }
    UnregisterHotKey(nullptr, 0x7001);
}

TEST_CASE("press pairing: one press fires once whichever report comes first or alone") {
    {
        PressPairing p;  // delivered, then polled 20 ms later
        CHECK(p.Delivered(1000));
        CHECK_FALSE(p.Polled(1020));
    }
    {
        PressPairing p;  // the poll read the key before WM_HOTKEY was posted
        CHECK(p.Polled(1000));
        CHECK_FALSE(p.Delivered(1001));
    }
    {
        PressPairing p;  // a game keeps WM_HOTKEY away: every polled press fires
        CHECK(p.Polled(1000));
        CHECK(p.Polled(1150));
        CHECK(p.Polled(1300));
    }
    {
        PressPairing p;  // a tap too short for the poll: every delivered press fires
        CHECK(p.Delivered(1000));
        CHECK(p.Delivered(1100));
    }
    {
        PressPairing p;  // two quick presses, both reported twice
        CHECK(p.Delivered(1000));
        CHECK_FALSE(p.Polled(1015));
        CHECK(p.Delivered(1120));
        CHECK_FALSE(p.Polled(1130));
    }
    {
        PressPairing p;  // a report far from the last one is a new press
        CHECK(p.Delivered(1000));
        CHECK(p.Polled(1000 + PressPairing::kPollLagMs + 1));
    }
    {
        PressPairing p;  // a polled press, then a separate one the game let through
        CHECK(p.Polled(1000));
        CHECK(p.Delivered(1000 + PressPairing::kPollLeadMs + 1));
        CHECK_FALSE(p.Polled(1000 + PressPairing::kPollLeadMs + 20));  // ...whose poll it absorbs
    }
    {
        PressPairing p;  // GetTickCount wraps
        CHECK(p.Delivered(0xFFFFFFF0u));
        CHECK_FALSE(p.Polled(0x10u));
    }
}

// League of Legends lets RegisterHotKey succeed and keeps WM_HOTKEY away while it has the focus.
TEST_CASE("hotkey manager: under auto a registered binding is polled only while a game is focused") {
    MSG unused;
    PeekMessageW(&unused, nullptr, 0, 0, PM_NOREMOVE);
    HotkeyManager::SetKeyStateForTest(&FakeKeyState);
    g_fake_combo_down = false;
    {
        int fired = 0;
        HotkeyManager manager(HotkeyPolicy::kAuto);
        const auto result = manager.Register(11, HotkeyBinding{"test", MOD_ALT, VK_F20, [&] { ++fired; }});
        REQUIRE(result.ok);
        REQUIRE_FALSE(result.via_polling);  // registered: nobody else holds Alt+F20
        const auto pump = [&](DWORD ms) {
            PumpUntil(manager, [end = GetTickCount64() + ms] { return GetTickCount64() >= end; });
        };
        const auto deliver = [&] {  // what Windows posts for a delivered press
            REQUIRE(PostThreadMessageW(GetCurrentThreadId(), WM_HOTKEY, 11, MAKELPARAM(MOD_ALT, VK_F20)));
        };

        // No game: the poll thread sleeps, so a press it would see goes unseen.
        const int polls_before = g_fake_combo_polls.load();
        g_fake_combo_down = true;
        pump(100);
        CHECK(fired == 0);
        CHECK(g_fake_combo_polls.load() == polls_before);

        // The game takes the focus with the combo held: not a press.
        manager.SetForegroundGame(L"Test Game");
        PumpPolls(manager, 3);
        CHECK(fired == 0);

        // A press the game kept from WM_HOTKEY fires by polling, once.
        g_fake_combo_down = false;
        PumpPolls(manager, 2);
        g_fake_combo_down = true;
        PumpUntil(manager, [&] { return fired == 1; });
        CHECK(fired == 1);
        deliver();  // ...and its WM_HOTKEY, had it come late, adds nothing
        pump(50);
        CHECK(fired == 1);

        // A delivered press fires at once; the poll seeing it adds nothing.
        g_fake_combo_down = false;
        PumpPolls(manager, 2);
        deliver();
        g_fake_combo_down = true;
        PumpPolls(manager, 3);
        CHECK(fired == 2);

        // The focus leaves the game: polling stops again.
        g_fake_combo_down = false;
        PumpPolls(manager, 2);
        manager.SetForegroundGame(L"");
        pump(50);
        const int polls_after = g_fake_combo_polls.load();
        g_fake_combo_down = true;
        pump(100);
        CHECK(fired == 2);
        CHECK(g_fake_combo_polls.load() == polls_after);
        manager.UnregisterAll();
    }
    g_fake_combo_down = false;
    HotkeyManager::SetKeyStateForTest(nullptr);
}

TEST_CASE("hotkey registry: an unknown method falls back to the default, auto") {
    bool known = true;
    CHECK(ParseHotkeyPolicy("nonsense", &known) == HotkeyPolicy::kAuto);
    CHECK_FALSE(known);
    CHECK(ParseHotkeyPolicy(Config{}.hotkeys_backend, &known) == HotkeyPolicy::kAuto);
    CHECK(known);
    CHECK(ParseHotkeyPolicy("poll", &known) == HotkeyPolicy::kPolling);
    CHECK(known);
}

TEST_CASE("hotkey registry: a suspend lapses on its own") {
    HotkeyRegistry reg(NoopActions(), HotkeyPolicy::kPolling);
    reg.SetSuspendLeaseMsForTest(50);
    reg.RequestSuspend(true);
    reg.ApplyPending();
    CHECK(reg.Status().suspended);
    Sleep(120);
    reg.ApplyPending();  // the engine's 1 s lease timer does this
    CHECK_FALSE(reg.Status().suspended);
    CHECK(reg.Status().bindings.size() == 4);
}

}  // namespace ombra::test
