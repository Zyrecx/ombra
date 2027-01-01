// fullscreen_win.h: the Compatibility tab's "Disable fullscreen optimizations" and the exclusive
// fullscreen signal. Registry cases use a scratch key, never the real Layers key.

#include <doctest/doctest.h>

#include "ombra/fullscreen_win.h"

#include <string>

namespace ombra::test {

namespace {

constexpr wchar_t kUser[]    = L"Software\\OmbraTests\\layers-user";
constexpr wchar_t kMachine[] = L"Software\\OmbraTests\\layers-machine";
constexpr wchar_t kExe[]     = L"C:\\Games\\Example\\game.exe";

struct Scratch {
    Scratch() { Wipe(); }
    ~Scratch() { Wipe(); }
    static void Wipe() {
        RegDeleteTreeW(HKEY_CURRENT_USER, kUser);
        RegDeleteTreeW(HKEY_CURRENT_USER, kMachine);
    }
    static void Put(const wchar_t* key, const std::wstring& data) {
        REQUIRE(RegSetKeyValueW(HKEY_CURRENT_USER, key, kExe, REG_SZ, data.c_str(),
                                static_cast<DWORD>((data.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS);
    }
    // "(gone)" when there is no such value.
    static std::wstring Get(const wchar_t* key) {
        wchar_t buf[256]{};
        DWORD   bytes = sizeof(buf);
        return RegGetValueW(HKEY_CURRENT_USER, key, kExe, RRF_RT_REG_SZ, nullptr, buf, &bytes) == ERROR_SUCCESS
                   ? std::wstring(buf) : std::wstring(L"(gone)");
    }
    CompatLayerKeys keys{HKEY_CURRENT_USER, HKEY_CURRENT_USER, kUser, kMachine};
};

}  // namespace

TEST_CASE("fullscreen flag: only its own token is found and removed") {
    CHECK(HasNoFullscreenOptimizations(L"~ DISABLEDXMAXIMIZEDWINDOWEDMODE"));
    CHECK(HasNoFullscreenOptimizations(L"~ HIGHDPIAWARE DisableDXMaximizedWindowedMode"));
    CHECK_FALSE(HasNoFullscreenOptimizations(L""));
    CHECK_FALSE(HasNoFullscreenOptimizations(L"~ WIN8RTM"));
    CHECK_FALSE(HasNoFullscreenOptimizations(L"~ XDISABLEDXMAXIMIZEDWINDOWEDMODE"));

    CHECK(WithoutNoFullscreenOptimizations(L"~ RUNASADMIN DISABLEDXMAXIMIZEDWINDOWEDMODE WIN7RTM") == L"~ RUNASADMIN WIN7RTM");
    CHECK(WithoutNoFullscreenOptimizations(L"DISABLEDXMAXIMIZEDWINDOWEDMODE HIGHDPIAWARE") == L"HIGHDPIAWARE");
    CHECK(WithoutNoFullscreenOptimizations(L"~ DISABLEDXMAXIMIZEDWINDOWEDMODE").empty());
    CHECK(WithoutNoFullscreenOptimizations(L"DISABLEDXMAXIMIZEDWINDOWEDMODE").empty());
}

TEST_CASE("fullscreen flag: all users wins over this user, and only this user's is cleared") {
    Scratch s;
    CHECK(ReadFullscreenFlag(kExe, s.keys) == FullscreenFlag::None);
    CHECK(ClearUserFullscreenFlag(kExe, s.keys));  // nothing ticked: nothing to do

    s.Put(kUser, L"~ HIGHDPIAWARE DISABLEDXMAXIMIZEDWINDOWEDMODE");
    CHECK(ReadFullscreenFlag(kExe, s.keys) == FullscreenFlag::User);
    CHECK(ReadFullscreenFlag(L"", s.keys) == FullscreenFlag::None);
    CHECK(ClearUserFullscreenFlag(kExe, s.keys));
    CHECK(s.Get(kUser) == L"~ HIGHDPIAWARE");
    CHECK(ReadFullscreenFlag(kExe, s.keys) == FullscreenFlag::None);

    s.Put(kUser, L"~ DISABLEDXMAXIMIZEDWINDOWEDMODE");
    s.Put(kMachine, L"~ DISABLEDXMAXIMIZEDWINDOWEDMODE");
    CHECK(ReadFullscreenFlag(kExe, s.keys) == FullscreenFlag::Machine);
    CHECK(ClearUserFullscreenFlag(kExe, s.keys));
    CHECK(s.Get(kUser) == L"(gone)");
    CHECK(s.Get(kMachine) == L"~ DISABLEDXMAXIMIZEDWINDOWEDMODE");
    CHECK(ReadFullscreenFlag(kExe, s.keys) == FullscreenFlag::Machine);
}

TEST_CASE("exclusive fullscreen: an ordinary window owns no display") {
    HWND hwnd = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
    REQUIRE(hwnd);
    CHECK_FALSE(OwnsDisplayExclusively(reinterpret_cast<uint64_t>(hwnd)));
    CHECK_FALSE(OwnsDisplayExclusively(0));
    CHECK_FALSE(GameOwnsDisplay(reinterpret_cast<uint64_t>(hwnd)));
    CHECK_FALSE(GameOwnsDisplay(0));
    DestroyWindow(hwnd);
}

}  // namespace ombra::test
