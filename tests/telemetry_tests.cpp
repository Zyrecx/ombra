// The events file (telemetry.h) and the process's own memory reading. Writes only under the harness's
// OMBRA_HOME (test_env.cpp).

#include <doctest/doctest.h>

#include "support/test_env.h"

#include "ombra/files.h"
#include "ombra/log_platform.h"
#include "ombra/paths.h"
#include "ombra/telemetry.h"

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace ombra::test {

namespace {

// Telemetry off, so its files are closed, and as it was afterwards.
struct TelemetryOff {
    bool was = Telemetry::Enabled();
    TelemetryOff() { Telemetry::SetEnabled(false); }
    ~TelemetryOff() { Telemetry::SetEnabled(was); }
};

std::wstring Today() {
    const log_detail::LocalTime now = log_detail::LocalNow();
    return std::to_wstring(now.year * 10000 + now.month * 100 + now.day);
}

std::vector<std::string> Lines(const std::wstring& path) {
    std::ifstream            file(std::filesystem::path(path), std::ios::binary);
    std::vector<std::string> lines;
    for (std::string line; std::getline(file, line);) lines.push_back(line);
    return lines;
}

}  // namespace

TEST_CASE("telemetry: an event is a row under one header, also after the file was closed") {
    const TelemetryOff off;
    const std::wstring path = JoinPath(Telemetry::Directory(), L"events-" + Today() + L".csv");
    RemoveFile(path);
    Telemetry::SetEnabled(true);
    Telemetry::Event("telemetry_test", "a=%d, \"b\"", 1);
    Telemetry::SetEnabled(false);
    Telemetry::Event("telemetry_test", "while off");
    Telemetry::SetEnabled(true);
    const std::vector<std::string> lines = Lines(path);
    REQUIRE(lines.size() == 4);  // the header, on, the event, on again
    CHECK(lines[0] == "time,uptime_s,type,detail");
    CHECK(lines[2].ends_with(",telemetry_test,\"a=1, \"\"b\"\"\""));
    CHECK(lines[3].find(",telemetry_enabled,") != std::string::npos);
}

TEST_CASE("telemetry: a file with other columns is set aside, never mixed or overwritten") {
    const TelemetryOff off;
    const std::wstring dir = Telemetry::Directory(), path = JoinPath(dir, L"events-" + Today() + L".csv");
    std::filesystem::create_directories(dir);
    const auto aside = [&](int n) { return JoinPath(dir, L"events-" + Today() + L"-" + std::to_wstring(n) + L".csv"); };
    for (int n = 1; n <= 3; ++n) RemoveFile(aside(n));
    for (const char* text : {"old,columns\n1,2\n", "older\n"}) {
        Telemetry::SetEnabled(false);
        std::ofstream(std::filesystem::path(path), std::ios::binary) << text;
        Telemetry::SetEnabled(true);
        CHECK(Lines(path).at(0) == "time,uptime_s,type,detail");
    }
    CHECK(Lines(aside(1)).at(0) == "old,columns");
    CHECK(Lines(aside(2)).at(0) == "older");
    CHECK_FALSE(LookAtFile(aside(3)));
}

TEST_CASE("telemetry: this process's own memory is seen to grow") {
    double ws = 0, before = 0, after = 0;
    REQUIRE(GetProcessRssMb(ws, before));
    CHECK(ws > 0);
    const std::vector<char> block(64u << 20, 1);
    REQUIRE(GetProcessRssMb(ws, after));
    CHECK(block.back() == 1);
    CHECK(after - before > 48);
}

}  // namespace ombra::test
