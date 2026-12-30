// Linux's half of the settings file (config_linux.cpp): variables in a typed path, the default clips folder, and
// replacing config.json without losing its link, mode or contents.

#include <doctest/doctest.h>

#include "support/scoped_env_linux.h"
#include "support/test_env.h"

#include "ombra/config.h"
#include "ombra/config_platform.h"
#include "ombra/paths.h"
#include "ombra/util.h"

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include <sys/stat.h>
#include <unistd.h>

namespace ombra::test {

namespace {

namespace fs = std::filesystem;
using config_detail::ConfigRead;

std::string TextOf(const fs::path& path) {
    std::ifstream      f(path, std::ios::binary);
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

// An empty folder of this test's own.
fs::path FreshFolder(const std::wstring& name) {
    const fs::path dir = TestOutputPath(name);
    fs::remove_all(dir);
    fs::create_directories(dir);
    return dir;
}

}  // namespace

TEST_CASE("config on Linux: ~ and variables in a path are filled in, unknown ones stay as typed") {
    const ScopedEnv home("HOME", "/home/someone"), disk("OMBRA_T_DISK", "/mnt/ü"), unset("OMBRA_T_UNSET", nullptr);
    CHECK(ExpandPathString("~/Videos/Ombra") == L"/home/someone/Videos/Ombra");
    CHECK(ExpandPathString("~") == L"/home/someone");
    CHECK(ExpandPathString("$HOME/a") == L"/home/someone/a");
    CHECK(ExpandPathString("$OMBRA_T_DISK/clips") == L"/mnt/ü/clips");
    CHECK(ExpandPathString("${OMBRA_T_DISK}clips") == L"/mnt/üclips");
    for (const char* same : {"/a/~/b", "~other/a", "/a/$OMBRA_T_UNSET/b", "/a/${OMBRA_T_DISK", "/a/$", "/a/${}", "/a/$5", "%HOME%"}) {
        CAPTURE(same);
        CHECK(ExpandPathString(same) == WideFromUtf8(same));
    }
    const ScopedEnv no_home("HOME", nullptr);  // the account's own folder then
    CHECK(ExpandPathString("~/a").front() == L'/');
}

TEST_CASE("config on Linux: the default clips folder is in Videos, and only that one is redirected") {
    const ScopedEnv home("HOME", "/home/someone");
    const std::wstring standard = ExpandPathString(Config{}.output_root);
    CHECK(standard == L"/home/someone/Videos/Ombra");
    CHECK(RedirectDefaultRoot(standard, standard, L"/data/Filme") == L"/data/Filme");
    CHECK(RedirectDefaultRoot(L"/home/someone/videos/ombra", standard, L"/data/Filme") == L"/home/someone/videos/ombra");
}

TEST_CASE("config on Linux: a missing file is told from one that can't be read") {
    const fs::path dir = FreshFolder(L"config-read");
    std::string    text;
    CHECK((config_detail::ReadWholeFile((dir / "none.json").wstring(), text) == ConfigRead::kMissing));
    CHECK((config_detail::ReadWholeFile((dir / "none" / "none.json").wstring(), text) == ConfigRead::kMissing));
    CHECK((config_detail::ReadWholeFile(dir.wstring(), text) == ConfigRead::kUnreadable));  // a folder

    const std::string big(40000, 'x');
    REQUIRE(config_detail::ReplaceWholeFile((dir / "big.json").wstring(), big));
    CHECK((config_detail::ReadWholeFile((dir / "big.json").wstring(), text) == ConfigRead::kRead));
    CHECK(text == big);
}

TEST_CASE("config on Linux: replacing the file keeps its mode and the link to it, and leaves no .tmp") {
    const fs::path dir  = FreshFolder(L"config-replace");
    const fs::path real = dir / "dotfiles" / "config.json";
    const fs::path link = dir / "config.json";
    fs::create_directories(real.parent_path());
    std::ofstream(real) << "old";
    REQUIRE(chmod(real.c_str(), 0600) == 0);
    fs::create_symlink(real, link);

    REQUIRE(config_detail::ReplaceWholeFile(link.wstring(), "new"));
    CHECK(fs::is_symlink(link));
    CHECK(TextOf(real) == "new");
    struct stat now {};
    REQUIRE(stat(real.c_str(), &now) == 0);
    CHECK((now.st_mode & 0777) == 0600);
    CHECK_FALSE(fs::exists(real.string() + ".tmp"));
    CHECK_FALSE(fs::exists(link.string() + ".tmp"));
}

TEST_CASE("config on Linux: a link whose target is away is neither taken for a missing file nor replaced") {
    const fs::path dir  = FreshFolder(L"config-dangling");
    const fs::path link = dir / "config.json";
    fs::create_symlink(dir / "not-mounted" / "config.json", link);
    std::string text;
    CHECK((config_detail::ReadWholeFile(link.wstring(), text) == ConfigRead::kUnreadable));
    CHECK_FALSE(config_detail::ReplaceWholeFile(link.wstring(), "new"));
    CHECK(fs::is_symlink(link));
}

TEST_CASE("config on Linux: a new file is for its user only, also after a leftover .tmp") {
    const fs::path file = FreshFolder(L"config-mode") / "config.json";
    std::ofstream(file.string() + ".tmp") << "left by a crash, and longer";
    REQUIRE(chmod((file.string() + ".tmp").c_str(), 0644) == 0);
    REQUIRE(config_detail::ReplaceWholeFile(file.wstring(), "new"));
    CHECK(TextOf(file) == "new");
    struct stat now {};
    REQUIRE(stat(file.c_str(), &now) == 0);
    CHECK((now.st_mode & 0777) == 0600);
}

TEST_CASE("config on Linux: a read-only file or folder keeps the old contents") {
    if (geteuid() == 0) return;  // root may write anywhere
    const fs::path dir  = FreshFolder(L"config-readonly");
    const fs::path file = dir / "config.json";
    std::ofstream(file) << "old";
    REQUIRE(chmod(file.c_str(), 0400) == 0);
    CHECK_FALSE(config_detail::ReplaceWholeFile(file.wstring(), "new"));
    CHECK(TextOf(file) == "old");

    REQUIRE(chmod(file.c_str(), 0600) == 0);
    REQUIRE(chmod(dir.c_str(), 0500) == 0);
    CHECK_FALSE(config_detail::ReplaceWholeFile(file.wstring(), "new"));
    CHECK(TextOf(file) == "old");
    REQUIRE(chmod(dir.c_str(), 0700) == 0);
}

TEST_CASE("config on Linux: settings in an unreadable config.json are not saved over") {
    if (geteuid() == 0) return;
    const std::wstring path = JoinPath(ConfigDirW(), L"config.json");
    const fs::path     file(path);
    fs::remove(file);
    LoadConfig();
    Config cfg;
    cfg.capture_framerate = 45;
    REQUIRE(SaveConfig(cfg));

    REQUIRE(chmod(file.c_str(), 0200) == 0);
    const ConfigLoadResult locked = LoadConfig();
    CHECK(locked.unreadable);
    CHECK_FALSE(SaveConfig(locked.config));
    CHECK_FALSE(SaveRawConfigValues({{"ui.themes", JsonValue{}}}));
    REQUIRE(chmod(file.c_str(), 0600) == 0);
    CHECK(LoadConfig().config.capture_framerate == 45);
    fs::remove(file);
}

}  // namespace ombra::test
