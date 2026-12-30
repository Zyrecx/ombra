// Linux's half of paths.h and util.h: XDG folders, isolation, UTF-8 and whether a folder takes a file.
// The Windows half is in instance_tests.cpp and the save tests.

#include <doctest/doctest.h>

#include "support/test_env.h"

#include "ombra/paths.h"
#include "ombra/util.h"

#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>

#include <sys/stat.h>
#include <unistd.h>

namespace ombra::test {

namespace {

// Sets a variable (null: unsets it) and puts the old value back.
class ScopedEnv {
public:
    ScopedEnv(const char* name, const char* value) : name_(name) {
        if (const char* v = std::getenv(name)) before_ = v;
        Put(value);
    }
    ~ScopedEnv() { Put(before_ ? before_->c_str() : nullptr); }
    ScopedEnv(const ScopedEnv&) = delete;
    ScopedEnv& operator=(const ScopedEnv&) = delete;

private:
    void Put(const char* value) { value ? setenv(name_, value, 1) : unsetenv(name_); }

    const char*                name_;
    std::optional<std::string> before_;
};

}  // namespace

TEST_CASE("paths: without OMBRA_HOME, the XDG folders") {
    const ScopedEnv home("HOME", "/home/someone"), config("XDG_CONFIG_HOME", "/cfg"), data("XDG_DATA_HOME", "/data"),
        runtime("XDG_RUNTIME_DIR", "/run/me");
    const InstancePaths p = ResolveInstancePaths(L"");
    CHECK_FALSE(p.isolated);
    CHECK(p.config_dir == L"/cfg/ombra");
    CHECK(p.data_dir == L"/data/ombra");
    CHECK(p.pipe_name == L"/run/me/ombra-engine.sock");
    CHECK(p.instance_mutex == L"/run/me/ombra-engine.lock");
}

TEST_CASE("paths: an unset or relative XDG folder falls back to the home folder") {
    const ScopedEnv home("HOME", "/home/someone"), config("XDG_CONFIG_HOME", nullptr), data("XDG_DATA_HOME", "relative"),
        runtime("XDG_RUNTIME_DIR", nullptr);
    const InstancePaths p = ResolveInstancePaths(L"");
    CHECK(p.config_dir == L"/home/someone/.config/ombra");
    CHECK(p.data_dir == L"/home/someone/.local/share/ombra");
    CHECK(p.pipe_name == L"/run/user/" + std::to_wstring(getuid()) + L"/ombra-engine.sock");
}

TEST_CASE("paths: OMBRA_HOME moves every folder and renames the socket and lock") {
    const InstancePaths installed = ResolveInstancePaths(L"");
    const std::wstring  home      = TestOutputPath(L"instance-a");
    const InstancePaths a         = ResolveInstancePaths(home);
    CHECK(a.isolated);
    CHECK(a.config_dir == home);
    CHECK(a.data_dir == home);
    CHECK(a.pipe_name != installed.pipe_name);
    CHECK(a.instance_mutex != installed.instance_mutex);
    CHECK(a.pipe_name.size() < 108);  // sockaddr_un's limit

    CHECK(ResolveInstancePaths(home + L"/").pipe_name == a.pipe_name);
    CHECK(ResolveInstancePaths(home + L"/sub/..").pipe_name == a.pipe_name);
    CHECK(ResolveInstancePaths(TestOutputPath(L"Instance-A")).pipe_name != a.pipe_name);  // case matters here
}

TEST_CASE("paths: the test harness itself runs isolated") {
    REQUIRE(Instance().isolated);
    CHECK(Instance().config_dir == TestRoot());
}

TEST_CASE("util: UTF-8 both ways, bad input becomes U+FFFD") {
    const std::string text = "a\xC3\xA9\xE2\x82\xAC\xF0\x9F\x8E\xAE";  // a, e acute, euro sign, a gamepad
    CHECK(WideFromUtf8(text) == L"a\u00E9\u20AC\U0001F3AE");
    CHECK(NarrowUtf8(WideFromUtf8(text)) == text);
    CHECK(WideFromUtf8("x\xFFy") == L"x\uFFFDy");
    CHECK(WideFromUtf8("\xE2\x82") == L"\uFFFD");                    // cut short
    CHECK(WideFromUtf8("\xC0\xAF") == L"\uFFFD\uFFFD");              // overlong
    CHECK(NarrowUtf8(std::wstring(1, static_cast<wchar_t>(0xD800))) == "\xEF\xBF\xBD");
}

TEST_CASE("util: a folder that takes a file, one that can't be made, one that refuses, a full disk") {
    const std::wstring good = TestOutputPath(L"takes/new/clip.mp4");
    CHECK(CheckFolder(good, 1).refusal.empty());
    CHECK(std::filesystem::is_empty(NarrowUtf8(TestOutputPath(L"takes/new"))));  // no probe left behind
    CHECK(CheckFolder(good, UINT64_MAX).refusal == "full");
    CHECK(CheckFolder(TestOutputPath(L"takes/new/" + std::wstring(251, L'n') + L".mp4"), 1).refusal.empty());  // 255, the longest
    CHECK(CheckFolder(L"/proc/clip.mp4", 1).refusal == "not_writable");  // a file system that counts no space

    CHECK(CheckFolder(L"/proc/none/clip.mp4", 1).refusal == "no_folder");
    CHECK(PickWritablePath(L"/proc/none/clip.mp4", good, 1) == good);
    CHECK(PickWritablePath(L"/proc/none/clip.mp4", L"", 1).empty());

    if (getuid() == 0) return;  // root may write anywhere
    const std::string locked = NarrowUtf8(TestOutputPath(L"locked"));
    REQUIRE(mkdir(locked.c_str(), 0500) == 0);
    const FolderCheck check = CheckFolder(TestOutputPath(L"locked/clip.mp4"), 1);
    CHECK(check.refusal == "not_writable");
    CHECK(check.error == EACCES);
    CHECK(check.failed_dir == TestOutputPath(L"locked"));
}

}  // namespace ombra::test
