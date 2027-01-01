// game_library_win.h: the launchers that keep their installs in the registry, on a scratch key.

#include <doctest/doctest.h>

#include "support/test_env.h"
#include "ombra/game_library_win.h"

#include <windows.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

namespace ombra::test {

namespace {

namespace fs = std::filesystem;

void WriteText(const fs::path& p, const std::string& text) {
    fs::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary);
    REQUIRE(f);
    f << text;
}

// A fresh fixture root per test case.
fs::path FixtureRoot(const wchar_t* name) {
    const fs::path root = TestOutputPath(std::wstring(L"games\\") + name);
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root);
    return root;
}

}  // namespace

TEST_SUITE("games") {

TEST_CASE("GOG and Ubisoft: registry installs, scratch key") {
    const fs::path root = FixtureRoot(L"registry");
    fs::create_directories(root / "Games" / "Witcher");
    fs::create_directories(root / "Games" / "Anno");
    const fs::path exe = root / "Games" / "Witcher" / "witcher.exe";
    WriteText(exe, "MZ");

    const std::wstring base = L"Software\\OmbraTests\\launchers";
    RegDeleteTreeW(HKEY_CURRENT_USER, base.c_str());
    auto put = [&](const std::wstring& sub, const wchar_t* value, const std::wstring& data) {
        HKEY k = nullptr;
        REQUIRE(RegCreateKeyExW(HKEY_CURRENT_USER, (base + L"\\" + sub).c_str(), 0, nullptr, 0, KEY_WRITE, nullptr, &k,
                                nullptr) == ERROR_SUCCESS);
        RegSetValueExW(k, value, 0, REG_SZ, reinterpret_cast<const BYTE*>(data.c_str()),
                       static_cast<DWORD>((data.size() + 1) * sizeof(wchar_t)));
        RegCloseKey(k);
    };
    const std::wstring witcher = (root / "Games" / "Witcher").wstring();
    put(L"gog\\1207664643_is1", L"Publisher", L"GOG.com");
    put(L"gog\\1207664643_is1", L"InstallLocation", witcher);
    put(L"gog\\1207664643_is1", L"DisplayName", L"The Witcher");
    put(L"gog\\1207664643_is1", L"DisplayIcon", L"\"" + exe.wstring() + L"\",0");
    put(L"gog\\GOGPACK_is1", L"Publisher", L"GOG.com");  // not "<digits>_is1"
    put(L"gog\\GOGPACK_is1", L"InstallLocation", witcher);
    put(L"gog\\99_is1", L"Publisher", L"Someone Else");  // another publisher's Inno Setup entry
    put(L"gog\\99_is1", L"InstallLocation", witcher);
    put(L"gog\\55_is1", L"Publisher", L"GOG.com");  // folder gone
    put(L"gog\\55_is1", L"InstallLocation", (root / "Gone").wstring());
    std::wstring fwd = (root / "Games" / "Anno").wstring();
    for (wchar_t& c : fwd)
        if (c == L'\\') c = L'/';
    put(L"ubi\\Installs\\1", L"InstallDir", fwd + L"/");  // the launcher writes forward slashes
    put(L"ubi\\Installs\\2", L"InstallDir", (root / "Gone").wstring());

    const auto gog = ScanGog(HKEY_CURRENT_USER, (base + L"\\gog").c_str());
    REQUIRE(gog.size() == 1);
    CHECK(gog[0].name == L"The Witcher");
    CHECK(gog[0].source == GameSource::Gog);
    CHECK(gog[0].icon == exe.wstring());

    const auto ubi = ScanUbisoft(HKEY_CURRENT_USER, (base + L"\\ubi\\Installs").c_str());
    REQUIRE(ubi.size() == 1);
    CHECK(ubi[0].name == L"Anno");
    CHECK(ubi[0].source == GameSource::Ubisoft);

    CHECK(ScanGog(HKEY_CURRENT_USER, L"Software\\OmbraTests\\nothing").empty());
    RegDeleteTreeW(HKEY_CURRENT_USER, base.c_str());
}

}  // TEST_SUITE

}  // namespace ombra::test
