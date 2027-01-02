// Counter-Strike 2's config files (cs2_data.h): written, removed and recorded. What an add-on gets
// through them is in addon_tests.cpp. A fake Steam install; no GPU, no engine.

#include <doctest/doctest.h>

#include "support/cs2_fixture.h"
#include "support/test_env.h"

#include "ombra/cs2_data.h"
#include "ombra/util.h"

#ifdef _WIN32
#include <windows.h>
#endif

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <ratio>
#include <string>
#include <thread>

namespace ombra::test {

namespace {

namespace fs = std::filesystem;

std::string ReadText(const std::wstring& path) {
    std::ifstream in(fs::path(path), std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

std::wstring RecordFile(const wchar_t* name) {
    const std::wstring path = TestOutputPath(std::wstring(name) + L"-record.json");
    fs::remove(path);
    return path;
}

constexpr uint64_t kSecond = 10'000'000;  // of a FILETIME

uint64_t Now() {
    using Ticks = std::chrono::duration<int64_t, std::ratio<1, 10'000'000>>;
    return static_cast<uint64_t>(
        kTicksTo1970 + std::chrono::duration_cast<Ticks>(std::chrono::system_clock::now().time_since_epoch()).count());
}

// Longer than a file may come after CS2's start and still count as read by it.
void PastTheStart() { std::this_thread::sleep_for(std::chrono::milliseconds(300)); }

// Whether Listen got as far as giving this process the socket: on Linux it can't yet, and says so.
bool Hears(Cs2Data& cs2, uint64_t cs2_started, Cs2Data::Handover& socket, std::string& error) {
    const bool given = cs2.Listen("game-events", OwnProcessId(), cs2_started, socket, error);
#ifdef _WIN32
    return given;
#else
    return !given && socket.socket.empty() && error == "add-ons can't read Counter-Strike 2's match data on Linux yet";
#endif
}

// Keeps `path` from being removed: another program reads it, or, on Linux, where that stops nothing, a folder
// has its place.
class Unremovable {
public:
#ifdef _WIN32
    explicit Unremovable(const std::wstring& path)
        : held_(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr)) {
        REQUIRE(held_ != INVALID_HANDLE_VALUE);
    }
    ~Unremovable() { CloseHandle(held_); }

private:
    HANDLE held_;
#else
    explicit Unremovable(const std::wstring& path) : path_(path) {
        fs::remove(path_);
        fs::create_directory(path_);
    }
    ~Unremovable() { fs::remove(path_); }

private:
    fs::path path_;
#endif
};

}  // namespace

TEST_CASE("cs2 data: an add-on's config file is there while it is on, and only then") {
    const FakeSteam    steam(L"on-off");
    const std::wstring record = RecordFile(L"on-off");
    Cs2Data            cs2(record, &Cs2SteamRoots, true);
    CHECK_FALSE(cs2.HasRecords());
    CHECK(cs2.Sync({}));
    CHECK_FALSE(fs::exists(record));

    REQUIRE(cs2.Sync({"game-events", "other.one"}));
    CHECK(cs2.HasRecords());
    const std::string text = steam.ConfigText("game-events");
    const uint16_t    port = Cs2ConfigPort(text);
    CHECK(port != 0);
    CHECK(Cs2ConfigValue(text, "token").size() == 32);
    CHECK(Cs2ConfigValue(text, "player_state") == "1");
    CHECK(fs::path(steam.Config("other.one")).filename() == L"gamestate_integration_ombra_other_one.cfg");
    const std::string other = steam.ConfigText("other.one");
    CHECK(Cs2ConfigPort(other) != port);
    CHECK(Cs2ConfigValue(other, "token") != Cs2ConfigValue(text, "token"));

    REQUIRE(cs2.Sync({"game-events", "other.one"}));  // nothing new: the same port and token
    CHECK(steam.ConfigText("game-events") == text);

    REQUIRE(cs2.Sync({"game-events"}));
    CHECK_FALSE(fs::exists(steam.Config("other.one")));
    CHECK(steam.ConfigText("game-events") == text);
    REQUIRE(cs2.Sync({}));
    CHECK_FALSE(fs::exists(steam.Config("game-events")));
    CHECK_FALSE(cs2.HasRecords());
    CHECK_FALSE(fs::exists(record));
    // Nothing else is left in CS2's folder.
    CHECK(fs::is_empty(fs::path(steam.Config("game-events")).parent_path()));
}

TEST_CASE("cs2 data: the files are known after a restart, and removed once CS2 is gone") {
    FakeSteam          steam(L"restart");
    const std::wstring record = RecordFile(L"restart");
    std::string        text;
    {
        Cs2Data cs2(record, &Cs2SteamRoots, true);
        REQUIRE(cs2.Sync({"game-events"}));
        text = steam.ConfigText("game-events");
    }
    {
        Cs2Data cs2(record, &Cs2SteamRoots, true);
        CHECK(cs2.HasRecords());
        REQUIRE(cs2.Sync({"game-events"}));
        CHECK(steam.ConfigText("game-events") == text);
    }
    // Deleted by hand, or by Steam's "verify files": it comes back.
    fs::remove(steam.Config("game-events"));
    Cs2Data cs2(record, &Cs2SteamRoots, true);
    REQUIRE(cs2.Sync({"game-events"}));
    CHECK(steam.ConfigText("game-events") == text);

    steam.ForgetCs2();
    CHECK_FALSE(cs2.Sync({"game-events"}));
    Cs2Data::Handover socket;
    std::string       error;
    CHECK_FALSE(cs2.Listen("game-events", OwnProcessId(), 0, socket, error));
    CHECK(error == "Counter-Strike 2 isn't installed, or its folder can't be written to");
    CHECK(cs2.Sync({}));
    CHECK_FALSE(fs::exists(steam.Config("game-events")));
}

TEST_CASE("cs2 data: off and on again keeps the port and token a running CS2 already uses") {
    const FakeSteam    steam(L"again");
    const std::wstring record = RecordFile(L"again");
    Cs2Data            cs2(record, &Cs2SteamRoots, true);
    REQUIRE(cs2.Sync({"game-events"}));
    const std::string text = steam.ConfigText("game-events");
    REQUIRE(cs2.Sync({}));
    CHECK_FALSE(cs2.HasRecords());
    CHECK_FALSE(fs::exists(record));
    REQUIRE(cs2.Sync({"game-events"}));
    CHECK(cs2.HasRecords());
    CHECK(steam.ConfigText("game-events") == text);
}

TEST_CASE("cs2 data: a file that can't be written gives the add-on an error, not a silent port") {
    const FakeSteam steam(L"refused");
    Cs2Data         cs2(RecordFile(L"refused"), &Cs2SteamRoots, true);
    fs::create_directories(steam.Config("game-events"));  // a folder in the file's place
    CHECK_FALSE(cs2.Sync({"game-events"}));
    CHECK_FALSE(cs2.NeedsRestart("game-events", Now() - kSecond));  // it wouldn't help
    Cs2Data::Handover socket;
    std::string       error;
    CHECK_FALSE(cs2.Listen("game-events", OwnProcessId(), 0, socket, error));
    CHECK(error == "Counter-Strike 2 isn't installed, or its folder can't be written to");

    fs::remove(steam.Config("game-events"));
    REQUIRE(cs2.Sync({"game-events"}));
    CHECK(cs2.NeedsRestart("game-events", Now() - kSecond));
    CHECK_MESSAGE(Hears(cs2, 0, socket, error), error);
}

TEST_CASE("cs2 data: a file that can't be removed yet asks for another try") {
    const FakeSteam steam(L"held");
    Cs2Data         cs2(RecordFile(L"held"), &Cs2SteamRoots, true);
    REQUIRE(cs2.Sync({"game-events", "other.one"}));
    {
        const Unremovable held(steam.Config("game-events"));
        CHECK_FALSE(cs2.Sync({"other.one"}));
        CHECK(cs2.NeedsRestart("other.one", Now() - kSecond));  // its own file is fine
        CHECK_FALSE(cs2.Sync({}));
        CHECK(cs2.HasRecords());
    }
    CHECK(cs2.Sync({}));
    CHECK_FALSE(cs2.HasRecords());
    CHECK_FALSE(fs::exists(steam.Config("game-events")));
}

TEST_CASE("cs2 data: nothing is written before CS2 is installed, whatever folder is left behind") {
    FakeSteam steam(L"later", false);
    fs::create_directories(fs::path(steam.Config("game-events")).parent_path());
    Cs2Data cs2(RecordFile(L"later"), &Cs2SteamRoots, true);
    CHECK_FALSE(cs2.Sync({"game-events"}));
    CHECK_FALSE(cs2.HasRecords());
    CHECK_FALSE(fs::exists(steam.Config("game-events")));
    Cs2Data::Handover socket;
    std::string       error;
    CHECK_FALSE(cs2.Listen("game-events", OwnProcessId(), 0, socket, error));
    CHECK(error == "Counter-Strike 2 isn't installed, or its folder can't be written to");

    steam.InstallCs2();
    CHECK(cs2.Sync({"game-events"}));
    CHECK(fs::exists(steam.Config("game-events")));
}

TEST_CASE("cs2 data: a port another program took is replaced in the config file") {
    const FakeSteam steam(L"port");
    Cs2Data         cs2(RecordFile(L"port"), &Cs2SteamRoots, true);
    REQUIRE(cs2.Sync({"game-events"}));
    const std::string before = steam.ConfigText("game-events");
    Cs2Data::Handover socket;
    std::string       error;
    {
        const PortHolder other(Cs2ConfigPort(before));
        REQUIRE(other.ok);
        CHECK_FALSE(cs2.Listen("game-events", OwnProcessId(), 0, socket, error));
        CHECK(error == "another program uses the port Counter-Strike 2 was given; restart Counter-Strike 2 to use a new one");
        const std::string after = steam.ConfigText("game-events");
        CHECK(Cs2ConfigPort(after) != Cs2ConfigPort(before));
        CHECK(Cs2ConfigPort(after) != 0);
        CHECK(Cs2ConfigValue(after, "token") == Cs2ConfigValue(before, "token"));
        CHECK_MESSAGE(Hears(cs2, 0, socket, error), error);
    }
#ifdef _WIN32
    CHECK(socket.token == Cs2ConfigValue(before, "token"));
    CHECK(socket.socket.size() == 2 * 628);  // sizeof(WSAPROTOCOL_INFOW)
#endif
}

TEST_CASE("cs2 data: a CS2 that started before the file needs a restart, a later one doesn't") {
    const FakeSteam    steam(L"started");
    const std::wstring record = RecordFile(L"started");
    const uint64_t     before = Now() - kSecond;
    {
        Cs2Data cs2(record, &Cs2SteamRoots, true);
        CHECK(cs2.NeedsRestart("game-events", before));   // switched on, its file not written yet
        CHECK_FALSE(cs2.NeedsRestart("game-events", 0));  // no CS2 runs
        REQUIRE(cs2.Sync({"game-events"}));
        CHECK(cs2.NeedsRestart("game-events", before));
        CHECK_FALSE(cs2.NeedsRestart("game-events", Now()));
        // The add-on still gets its socket: it hears CS2's next start.
        Cs2Data::Handover socket;
        std::string       error;
        CHECK_MESSAGE(Hears(cs2, before, socket, error), error);
        CHECK(cs2.NeedsRestart("game-events", before));
    }
    PastTheStart();
    const uint64_t later = Now();
    Cs2Data        cs2(record, &Cs2SteamRoots, true);  // Ombra restarted: the file is as old as it was
    REQUIRE(cs2.Sync({"game-events"}));
    CHECK(cs2.NeedsRestart("game-events", before));
    CHECK_FALSE(cs2.NeedsRestart("game-events", later));
}

TEST_CASE("cs2 data: off and on again needs a restart only of a CS2 that started in between") {
    const FakeSteam steam(L"between");
    Cs2Data         cs2(RecordFile(L"between"), &Cs2SteamRoots, true);
    REQUIRE(cs2.Sync({"game-events"}));
    const uint64_t with_file = Now();
    PastTheStart();
    REQUIRE(cs2.Sync({}));
    PastTheStart();
    const uint64_t without = Now();
    PastTheStart();
    REQUIRE(cs2.Sync({"game-events"}));
    CHECK_FALSE(cs2.NeedsRestart("game-events", with_file));
    CHECK(cs2.NeedsRestart("game-events", without));
    CHECK_FALSE(cs2.NeedsRestart("game-events", Now()));
}

TEST_CASE("cs2 data: a CS2 whose port was replaced gets no socket it doesn't post to") {
    const FakeSteam steam(L"moved");
    Cs2Data         cs2(RecordFile(L"moved"), &Cs2SteamRoots, true);
    REQUIRE(cs2.Sync({"game-events"}));
    const uint16_t    port    = Cs2ConfigPort(steam.ConfigText("game-events"));
    const uint64_t    started = Now();
    Cs2Data::Handover socket;
    std::string       error;
    PastTheStart();
    {
        const PortHolder other(port);
        REQUIRE(other.ok);
        for (int run = 0; run < 2; ++run) {
            CAPTURE(run);
            CHECK_FALSE(cs2.Listen("game-events", OwnProcessId(), started, socket, error));
            CHECK(error == "another program uses the port Counter-Strike 2 was given; restart Counter-Strike 2 to use a new one");
            CHECK(cs2.NeedsRestart("game-events", started));
        }
        CHECK(Cs2ConfigPort(steam.ConfigText("game-events")) != port);
        CHECK_FALSE(cs2.NeedsRestart("game-events", Now()));  // restarted: it has the new port
        CHECK_MESSAGE(Hears(cs2, Now(), socket, error), error);
        CHECK(cs2.NeedsRestart("game-events", started));
    }
    // The other program is gone: this CS2 still posts to the port it read.
    CHECK_MESSAGE(Hears(cs2, started, socket, error), error);
    CHECK_FALSE(cs2.NeedsRestart("game-events", started));
}

TEST_CASE("cs2 data: a damaged record never points a delete at someone else's file") {
    const FakeSteam    steam(L"damaged");
    const std::wstring record = RecordFile(L"damaged");
    const std::wstring victim = TestOutputPath(L"cs2-victim.cfg");
    std::ofstream(fs::path(victim)) << "mine";
    std::string escaped;
    for (const char c : fs::path(victim).string()) escaped += c == '\\' ? std::string("\\\\") : std::string(1, c);
    std::ofstream(fs::path(record)) << R"({"files":[{"id":"game-events","port":39730,"token":"ab","file":")" << escaped
                                    << R"("}, {"id":"../x","port":1,"token":"ab","file":""}, 7]})";
    Cs2Data cs2(record, &Cs2SteamRoots, true);
    CHECK_FALSE(cs2.HasRecords());
    CHECK(cs2.Sync({}));
    CHECK(ReadText(victim) == "mine");

    std::ofstream(fs::path(record), std::ios::trunc) << "{\"files\":";
    Cs2Data torn(record, &Cs2SteamRoots, true);
    CHECK_FALSE(torn.HasRecords());
}

}  // namespace ombra::test
