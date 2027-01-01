// DefaultLauncherRoots on Linux: where Steam is, through the links it makes.

#include <doctest/doctest.h>

#include "support/scoped_env_linux.h"
#include "support/test_env.h"

#include "ombra/game_library.h"
#include "ombra/util.h"

#include <filesystem>
#include <fstream>
#include <string>

namespace ombra::test {

namespace fs = std::filesystem;

namespace {

fs::path NewHome(const wchar_t* name) {
    const fs::path home = NarrowUtf8(TestOutputPath(std::wstring(L"steam-home\\") + name));
    fs::remove_all(home);
    fs::create_directories(home);
    return home;
}

void Write(const fs::path& path, const std::string& text) {
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << text;
}

}  // namespace

TEST_CASE("Steam on Linux: an install reached through its link counts once, its games at their real path") {
    const fs::path home  = NewHome(L"linked");
    const fs::path steam = home / ".local/share/Steam";
    fs::create_directories(steam / "steamapps/common/Game");
    Write(steam / "steamapps/libraryfolders.vdf", "\"libraryfolders\" { \"0\" { \"path\" \"" + (home / ".steam/steam").string() + "\" } \"1\" { \"path\" \"" +
              (home / "link").string() + "\" } \"2\" { \"path\" \"" + (home / "disk/games").string() + "\" } }");
    // Another library behind a link, and one whose name differs from it only in case.
    for (const char* library : {"Games", "games"}) {
        fs::create_directories(home / "disk" / library / "steamapps/common/Other");
        Write(home / "disk" / library / "steamapps/appmanifest_10.acf",
              std::string("\"AppState\" { \"appid\" \"10\" \"name\" \"In ") + library +
                  "\" \"StateFlags\" \"4\" \"installdir\" \"Other\" }");
    }
    fs::create_directory_symlink(home / "disk/Games", home / "link");
    Write(steam / "steamapps/appmanifest_9.acf",
          "\"AppState\" { \"appid\" \"9\" \"name\" \"A Game\" \"StateFlags\" \"4\" \"installdir\" \"Game\" }");
    fs::create_directories(home / ".steam");
    fs::create_directory_symlink(steam, home / ".steam/steam");

    const ScopedEnv     env("HOME", home.c_str());
    const LauncherRoots roots = DefaultLauncherRoots();
    const std::wstring  real  = WideFromUtf8(fs::canonical(steam).string());
    REQUIRE(roots.steam_roots.size() == 1);
    CHECK(roots.steam_roots[0] == real);
    CHECK(roots.program_data.empty());
    const auto games = ScanLaunchers(roots);
    REQUIRE(games.size() == 3);
    CHECK(games[0].name == L"A Game");
    CHECK(games[0].path == real + L"/steamapps/common/Game");
    const std::wstring disk = WideFromUtf8(fs::canonical(home / "disk").string());
    CHECK(games[1].path == disk + L"/Games/steamapps/common/Other");
    CHECK(games[2].path == disk + L"/games/steamapps/common/Other");
    CHECK(SteamAppFolder(real, "9") == games[0].path);
}

TEST_CASE("Steam on Linux: no install, or a link to one that is gone, gives no roots") {
    const fs::path  home = NewHome(L"none");
    const ScopedEnv env("HOME", home.c_str());
    CHECK(DefaultLauncherRoots().steam_roots.empty());
    fs::create_directories(home / ".steam");
    fs::create_directory_symlink(home / "gone", home / ".steam/steam");
    CHECK(DefaultLauncherRoots().steam_roots.empty());
}

}  // namespace ombra::test
