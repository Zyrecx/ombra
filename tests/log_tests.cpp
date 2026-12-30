// Logging (log.h): cross-process-safe appends, engine-only pruning across both name prefixes,
// repeat control, levels, and Telemetry::Event's log line. Writes only under the harness's
// OMBRA_HOME (test_env.cpp).

#include <doctest/doctest.h>

#include "support/test_env.h"

#include "ombra/log.h"
#include "ombra/log_platform.h"
#include "ombra/paths.h"
#ifdef _WIN32
#include "ombra/telemetry.h"
#endif

#include <clocale>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>

namespace ombra::test {

namespace {

std::string ReadAll(const std::wstring& path) {
    std::ifstream f(std::filesystem::path(path), std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

size_t Count(const std::string& hay, const std::string& needle) {
    size_t n = 0;
    for (size_t p = hay.find(needle); p != std::string::npos; p = hay.find(needle, p + needle.size())) ++n;
    return n;
}

void WriteBytes(const std::wstring& path, size_t n) {
    std::ofstream f(std::filesystem::path(path), std::ios::binary);
    f << std::string(n, 'x');
}

bool Exists(const std::wstring& path) { return std::filesystem::exists(std::filesystem::path(path)); }

std::string Marker(const char* what) {
    return std::string(what) + "-" + std::to_string(log_detail::TickMs()) + "-" + std::to_string(log_detail::ThreadId());
}

}  // namespace

TEST_CASE("log: two append handles on one file never tear a line") {
    const std::wstring path = JoinPath(TestOutputPath(L"log-append"), L"shared.log");
    log_detail::MakeDir(TestOutputPath(L"log-append"));
    log_detail::DeleteLog(path);
    constexpr int kLines = 2000;
    auto writer = [&](char who) {
        // Its own handle per thread, as two processes would have.
        const log_detail::FileHandle h = log_detail::OpenAppend(path);
        REQUIRE(log_detail::IsOpen(h));
        for (int i = 0; i < kLines; ++i) {
            // Varying lengths so a torn write would misalign the next line.
            const std::string line = std::string("<") + who + std::string(1 + i % 97, who) + ">\n";
            log_detail::AppendLine(h, line);
        }
        log_detail::Close(h);
    };
    std::thread a(writer, 'a'), b(writer, 'b');
    a.join();
    b.join();

    std::istringstream in(ReadAll(path));
    std::string line;
    int counts[2] = {0, 0};
    while (std::getline(in, line)) {
        REQUIRE(line.size() >= 3);
        const char who = line[1];
        REQUIRE((who == 'a' || who == 'b'));
        CHECK(line.front() == '<');
        CHECK(line.back() == '>');
        CHECK(line.find_first_not_of(who, 1) == line.size() - 1);
        ++counts[who - 'a'];
    }
    CHECK(counts[0] == kLines);
    CHECK(counts[1] == kLines);
}

TEST_CASE("log: pruning goes oldest-first by date across prefixes and keeps today's file") {
    const std::wstring dir = TestOutputPath(L"log-prune");
    log_detail::MakeDir(dir);
    WriteBytes(JoinPath(dir, L"ombra-20261002.log"), 1000);
    WriteBytes(JoinPath(dir, L"umbra-20261003.log"), 1000);  // before the rename, still pruned
    WriteBytes(JoinPath(dir, L"ombra-20261004.log"), 1000);
    WriteBytes(JoinPath(dir, L"ombra-20260101.log"), 5000);  // the oldest, but it is "today" here
    WriteBytes(JoinPath(dir, L"notes-20260101.txt"), 9000);  // not a log: neither counted nor deleted
    log_detail::PruneDir(dir, L"ombra-20260101.log", 6500);

    CHECK_FALSE(Exists(JoinPath(dir, L"ombra-20261002.log")));
    CHECK_FALSE(Exists(JoinPath(dir, L"umbra-20261003.log")));
    CHECK(Exists(JoinPath(dir, L"ombra-20261004.log")));
    CHECK(Exists(JoinPath(dir, L"ombra-20260101.log")));
    CHECK(Exists(JoinPath(dir, L"notes-20260101.txt")));
}

TEST_CASE("log: a wide line is written as UTF-8; one too long is cut, not lost") {
    const std::wstring path = Log::Init();
    REQUIRE_FALSE(path.empty());
    const std::string marker = Marker("wide");
    Log::InfoW(L"%ls %d", (std::wstring(marker.begin(), marker.end()) + L" \u0417").c_str(), 7);
    CHECK(ReadAll(path).find(marker + " \xD0\x97 7\n") != std::string::npos);

    const std::string longer = Marker("long");
    Log::Info("%s %s", longer.c_str(), std::string(9000, 'n').c_str());
    CHECK(ReadAll(path).find(longer + " nnn") != std::string::npos);
    const std::string longer_wide = Marker("longwide");
    Log::InfoW(L"%ls %ls", std::wstring(longer_wide.begin(), longer_wide.end()).c_str(), std::wstring(9000, L'w').c_str());
    CHECK(ReadAll(path).find(longer_wide + " www") != std::string::npos);

    // Few enough characters for the wide buffer, too many bytes for the line: cut between characters.
    const std::string cyrillic = Marker("longcyrillic");
    Log::InfoW(L"%ls %ls", std::wstring(cyrillic.begin(), cyrillic.end()).c_str(), std::wstring(3000, L'\u0417').c_str());
    const std::string all = ReadAll(path);
    const size_t      at  = all.find(cyrillic + " \xD0\x97\xD0\x97");
    REQUIRE(at != std::string::npos);
    const std::string line = all.substr(at, all.find('\n', at) - at);
    CHECK((line.size() - cyrillic.size() - 1) % 2 == 0);
    CHECK(line.ends_with("\xD0\x97"));
}

TEST_CASE("log: a narrow line's non-ASCII %ls is written as UTF-8, numbers keep a decimal point") {
    const std::wstring path = Log::Init();
    REQUIRE_FALSE(path.empty());
    const std::string marker = Marker("utf8");
    // A Russian numeric locale in the process must not reach the log either.
    const std::string before = setlocale(LC_NUMERIC, nullptr);
    if (!setlocale(LC_NUMERIC, "ru-RU")) setlocale(LC_NUMERIC, "ru_RU.UTF-8");  // Windows' name, then Linux's
    Log::Warn("%s %ls %.1f", marker.c_str(), L"Записи", 8.5);
    setlocale(LC_NUMERIC, before.c_str());
    CHECK(ReadAll(path).find(marker + " \xD0\x97\xD0\xB0\xD0\xBF\xD0\xB8\xD1\x81\xD0\xB8 8.5") != std::string::npos);
}

TEST_CASE("log: lines carry the process tag, pid and thread name") {
    const std::wstring path = Log::Init();
    REQUIRE_FALSE(path.empty());
    const std::string marker = Marker("tagged");
    std::thread([&] {
        Log::SetThreadName("log-test");
        Log::Info("%s", marker.c_str());
    }).join();
    const std::string expected = "[E " + std::to_string(log_detail::ProcessId()) + " log-test] " + marker;
    CHECK(ReadAll(path).find(expected) != std::string::npos);
}

TEST_CASE("log: repeat control collapses a loop, not distinct lines from one format") {
    const std::wstring path = Log::Init();
    REQUIRE_FALSE(path.empty());
    log_detail::ResetRepeatState();
    const std::string loop = Marker("loop");
    for (int i = 0; i < 20; ++i) Log::Warn("%s attempt %d failed", loop.c_str(), i);
    const std::string stage = Marker("stage");
    const char* names[] = {"one", "two", "three", "four", "five", "six", "seven", "eight"};
    for (const char* n : names) Log::Info("%s %s", stage.c_str(), n);

    std::string text = ReadAll(path);
    CHECK(Count(text, loop + " attempt") == static_cast<size_t>(log_detail::kBurst));
    for (const char* n : names) CHECK(text.find(stage + " " + n) != std::string::npos);

    Log::Shutdown();  // reports what it held back
    text = ReadAll(path);
    CHECK(text.find("15 more suppressed, last: " + loop + " attempt 19 failed") != std::string::npos);
    Log::Init();
}

TEST_CASE("log: DEBUG lines appear only at log.level debug") {
    const std::wstring path = Log::Init();
    REQUIRE_FALSE(path.empty());
    const LogLevel before = Log::Level();
    const std::string hidden = Marker("debug-hidden"), shown = Marker("debug-shown");
    Log::SetLevel(ParseLogLevel("info"));
    Log::Debug("%s", hidden.c_str());
    Log::SetLevel(ParseLogLevel("debug"));
    Log::Debug("%s", shown.c_str());
    Log::SetLevel(before);
    const std::string text = ReadAll(path);
    CHECK(text.find(hidden) == std::string::npos);
    CHECK(text.find("[DEBUG] [E ") != std::string::npos);
    CHECK(text.find(shown) != std::string::npos);
}

#ifdef _WIN32  // telemetry.h isn't on Linux yet
TEST_CASE("log: a telemetry event is a log line even with telemetry off") {
    const std::wstring path = Log::Init();
    REQUIRE_FALSE(path.empty());
    const bool before = Telemetry::Enabled();
    Telemetry::SetEnabled(false);
    const std::string marker = Marker("evt");
    Telemetry::Event("log_test", "marker=%s", marker.c_str());
    Telemetry::SetEnabled(before);
    CHECK(ReadAll(path).find("event log_test marker=" + marker) != std::string::npos);
}
#endif

}  // namespace ombra::test
