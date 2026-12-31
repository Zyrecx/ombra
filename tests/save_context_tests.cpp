// How a saved clip is named: the filename template and the local time that goes into it.

#include <doctest/doctest.h>

#include "ombra/save_context.h"
#include "ombra/util.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <ctime>
#include <string>

namespace ombra::test {

namespace {

// How far `local` is from `at`. Both daylight-saving readings are tried: LocalTimeOf doesn't say which on
// Windows, and in the hour that comes twice in autumn both fit.
double SecondsOff(const std::tm& local, std::chrono::system_clock::time_point at) {
    double off = 1e9;
    for (const int dst : {0, 1}) {
        std::tm read  = local;
        read.tm_isdst = dst;
        const double d = std::abs(std::difftime(std::mktime(&read), std::chrono::system_clock::to_time_t(at)));
        if (read.tm_hour == local.tm_hour && read.tm_min == local.tm_min) off = (std::min)(off, d);  // else mktime moved it
    }
    return off;
}

}  // namespace

TEST_CASE("save_context: FormatFilename replaces {game}/{date}/{time} tokens") {
    std::wstring fn1 = FormatFilename("{game} {date} {time}{monitor_suffix}.mp4", L"Apex Legends", L"");
    CHECK(fn1.find(L"Apex Legends") != std::wstring::npos);
    CHECK(fn1.find(L"{game}") == std::wstring::npos);
    CHECK(fn1.find(L"{date}") == std::wstring::npos);
    CHECK(fn1.find(L"{time}") == std::wstring::npos);

    std::wstring fn2 = FormatFilename("{game} {date} {time}{monitor_suffix}.mp4", L"", L" - DISPLAY1");
    CHECK(fn2.find(L"Desktop") != std::wstring::npos);
    CHECK(fn2.find(L" - DISPLAY1") != std::wstring::npos);

    std::tm at{};
    at.tm_year = 126;
    at.tm_mon  = 0;
    at.tm_mday = 5;
    at.tm_hour = 7;
    at.tm_min  = 8;
    at.tm_sec  = 9;
    const bool named = FormatFilename("{game} {date} {time}{monitor_suffix}.mp4", L"Café", L" - TV", &at) ==
                       L"Café 2026-01-05 07-08-09 - TV.mp4";
    CHECK(named);
}

TEST_CASE("save_context: LocalTimeOf gives the user's own clock") {
    const auto now = std::chrono::system_clock::now();
    CHECK(SecondsOff(LocalTimeOf(now), now) == 0);
    // Half a year away: the other side of a daylight-saving change, where there is one.
    const auto then = now - std::chrono::hours(24 * 182);
    CHECK(SecondsOff(LocalTimeOf(then), then) == 0);
}

TEST_CASE("save_context: a clip is named for the key press, not for when the save got to it") {
    const auto    now  = std::chrono::system_clock::now();
    const int64_t freq = QpcFrequency();
    CHECK(SecondsOff(LocalTimeAtQpc(QpcNow() - 90 * freq), now - std::chrono::seconds(90)) <= 2);
    // Off this clock altogether (a synthetic timeline): now.
    CHECK(SecondsOff(LocalTimeAtQpc(QpcNow() - 700 * freq), now) <= 2);
    CHECK(SecondsOff(LocalTimeAtQpc(QpcNow() + 700 * freq), now) <= 2);
}

}  // namespace ombra::test
