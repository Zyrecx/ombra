// The hotkey backends on Windows (hotkeys_win.h) and the window the registry runs on. Headless, no GPU.
//
// Combos are Ctrl+Alt+Shift+F2x or Alt+F20: nobody presses those while the suite runs.

#include <doctest/doctest.h>

#include "ombra/hotkeys_win.h"

#include <windows.h>

#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

namespace ombra::test {

namespace {

std::vector<HotkeyActionSpec> NoopActions() {
    return {
        {1, "hotkeys.save_replay", "Ctrl+Alt+Shift+F20", [] {}},
        {2, "hotkeys.screenshot", "Ctrl+Alt+Shift+F21", [] {}},
        {3, "hotkeys.toggle_buffer", "Ctrl+Alt+Shift+F22", [] {}},
        {4, "hotkeys.overlay", "Ctrl+Alt+Shift+F23", [] {}},
    };
}

// A real TrackPopupMenu on a separate desktop, so nothing shows or takes focus.
// WM_HOTKEY is posted rather than pressed: posting to the window is what RegisterHotKey(hwnd) does.
struct MenuRun {
    WindowHotkeys* reg = nullptr;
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
        WindowHotkeys reg(std::move(actions), HotkeyPolicy::kRegisterHotKey);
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
        }}).backend == "poll");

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
        CHECK(result.backend == "poll");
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
        REQUIRE(result.backend == "register_hotkey");  // registered: nobody else holds Alt+F20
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

TEST_CASE("hotkey manager: a press reported before and after a rebind fires once") {
    int           fired = 0;
    HotkeyManager manager(HotkeyPolicy::kAuto);
    const auto    bind = [&](UINT vk) {
        REQUIRE(manager.Register(12, HotkeyBinding{"test", MOD_ALT, vk, [&] { ++fired; }}).backend == "register_hotkey");
    };
    const LPARAM delivered = MAKELPARAM(MOD_ALT, VK_F20), polled = 0;
    bind(VK_F20);
    manager.DispatchWmHotkey(12, delivered, 1000);
    CHECK(fired == 1);
    manager.UnregisterAll();
    manager.UnregisterAll();  // a suspend, then the apply
    bind(VK_F20);
    manager.DispatchWmHotkey(12, polled, 1015);  // was still queued
    CHECK(fired == 1);
    manager.DispatchWmHotkey(12, polled, 1200);  // the next press
    CHECK(fired == 2);

    manager.DispatchWmHotkey(12, delivered, 3000);
    CHECK(fired == 3);
    manager.UnregisterAll();
    bind(VK_F21);  // another combo for the same action: the old press's second report is no new press
    manager.DispatchWmHotkey(12, polled, 3015);
    CHECK(fired == 3);
    manager.DispatchWmHotkey(12, polled, 4000);
    CHECK(fired == 4);
    manager.UnregisterAll();
}

TEST_CASE("hotkey registry: the window applies a request and notices a lapsed suspend") {
    HWND hwnd = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
    REQUIRE(hwnd);
    {
        WindowHotkeys reg(NoopActions(), HotkeyPolicy::kPolling);
        reg.SetNotifyWindow(hwnd);
        reg.SetSuspendLeaseForTest(std::chrono::milliseconds(500));
        reg.ApplyPending();
        const auto pump_until_suspended_is = [&](bool want) {
            const ULONGLONG end = GetTickCount64() + 10000;
            while (reg.Status().suspended != want && GetTickCount64() < end) {
                MSG msg;
                while (PeekMessageW(&msg, hwnd, 0, 0, PM_REMOVE)) reg.HandleWindowMessage(hwnd, msg.message, msg.wParam, msg.lParam);
                Sleep(5);
            }
            return reg.Status().suspended == want;
        };
        reg.RequestSuspend(true);
        CHECK_FALSE(reg.Status().suspended);  // only the window's thread applies it
        CHECK(pump_until_suspended_is(true));
        CHECK(pump_until_suspended_is(false));  // the 1 s timer, with no other request
        CHECK(reg.Status().bindings.size() == 4);
    }
    DestroyWindow(hwnd);
}

}  // namespace ombra::test
