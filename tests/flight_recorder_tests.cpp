// flight_recorder.h: the summary covers the window before the newest tick, marks and counts the
// flags, and survives wrap-around. Headless.

#include <doctest/doctest.h>

#include "support/test_env.h"

#include "ombra/files.h"
#include "ombra/flight_recorder.h"
#include "ombra/util.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace ombra::test {

namespace {
int64_t Freq() { return QpcFrequency(); }

// OMBRA_FLIGHT_DIR set to a fresh folder that doesn't exist yet, and cleared again.
struct FlightDir {
    std::filesystem::path dir;
    explicit FlightDir(const wchar_t* name)
        : dir(std::filesystem::temp_directory_path() / L"ombra-tests" /
              (std::wstring(name) + L"-" + std::to_wstring(OwnProcessId()))) {
        std::filesystem::remove_all(dir);
        SetEnvVar("OMBRA_FLIGHT_DIR", PathText(dir));
    }
    ~FlightDir() {
        SetEnvVar("OMBRA_FLIGHT_DIR", L"");
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
    std::vector<std::string> Lines(const std::string& name) const {
        std::ifstream            in(dir / (name + "-" + std::to_string(OwnProcessId()) + ".csv"));
        std::vector<std::string> lines;
        for (std::string l; std::getline(in, l);) lines.push_back(l);
        return lines;
    }
};
}  // namespace

TEST_CASE("flight recorder: an empty recorder says so") {
    FlightRecorder r("empty");
    CHECK(r.Summary(2.0) == "flight recorder empty: no ticks recorded");
}

TEST_CASE("flight recorder: the summary covers the last seconds, with counts and marks") {
    FlightRecorder r("DISPLAY1");
    const int64_t  f = Freq();
    // 10 s at 60 fps, wrapping the 1024-slot ring; the last 2 s hold one slow keyframe and a resync.
    for (int i = 0; i < 600; ++i) {
        FlightRecord rec;
        rec.qpc       = 1000000 + static_cast<int64_t>(i) * f / 60;
        rec.encode_us = 4000;
        rec.au_bytes  = 20 * 1024;
        if (i == 0) rec.flags |= FlightRecord::kFirst;
        if (i == 590) {
            rec.encode_us = 41000;
            rec.au_bytes  = 300 * 1024;
            rec.flags |= FlightRecord::kKeyframe | FlightRecord::kLate;
        }
        if (i == 595) {
            rec.flags |= FlightRecord::kResync;
            rec.skipped = 3;
        }
        r.Push(rec);
    }
    for (int i = 600; i < 1500; ++i) {  // more than the capacity: older slots are overwritten
        FlightRecord rec;
        rec.qpc       = 1000000 + static_cast<int64_t>(i) * f / 60;
        rec.encode_us = 5000;
        r.Push(rec);
    }
    const std::string s = r.Summary(2.0);
    INFO(s);
    CHECK(s.find("flight recorder DISPLAY1, last 2.0 s: 121 ticks") != std::string::npos);
    CHECK(s.find("0 late") != std::string::npos);  // the slow tick is long gone

    FlightRecorder r2("x");
    for (int i = 0; i < 600; ++i) {
        FlightRecord rec;
        rec.qpc       = static_cast<int64_t>(i) * f / 60;
        rec.encode_us = i == 590 ? 41000 : 4000;
        if (i == 590) rec.flags = FlightRecord::kKeyframe | FlightRecord::kLate;
        if (i == 595) {
            rec.flags   = FlightRecord::kResync;
            rec.skipped = 3;
        }
        r2.Push(rec);
    }
    const std::string t = r2.Summary(2.0);
    INFO(t);
    CHECK(t.find("121 ticks, 1 late, 0 duplicate, 1 resyncs (3 ticks dropped), 1 keyframes") != std::string::npos);
    CHECK(t.find("max 41.0 at -0.15 s") != std::string::npos);
    CHECK(t.find(" 41LK") != std::string::npos);
    CHECK(t.find(" 4R") != std::string::npos);
    CHECK(t.find(" 4F") == std::string::npos);  // the first tick is outside the window
}

TEST_CASE("flight recorder: the summary says how long its ticks really cover") {
    FlightRecorder r("young");
    for (int i = 0; i <= 30; ++i) {
        FlightRecord rec;
        rec.qpc = 1000000 + static_cast<int64_t>(i) * Freq() / 60;
        r.Push(rec);
    }
    const std::string s = r.Summary(2.0);
    INFO(s);
    CHECK(s.find("last 0.5 s: 31 ticks") != std::string::npos);
}

TEST_CASE("flight recorder: OMBRA_FLIGHT_DIR writes every record to a CSV") {
    FlightDir out(L"flight-csv");
    {
        FlightRecorder r("DISPLAY1");
        FlightRecorder same("DISPLAY1");  // the same name gets a file of its own
        for (int i = 0; i < 3; ++i) {
            FlightRecord rec;
            rec.qpc          = 5000 + i * Freq() / 100;
            rec.encode_us    = 4000 + static_cast<uint32_t>(i);
            rec.au_bytes     = 100;
            rec.overshoot_us = 7;
            if (i == 2) {
                rec.flags   = FlightRecord::kResync | FlightRecord::kKeyframe;
                rec.skipped = 3;
            }
            r.Push(rec);
        }
    }
    const auto lines = out.Lines("DISPLAY1");
    REQUIRE(lines.size() == 4);
    CHECK(lines[0] == "index,qpc,ms,overshoot_us,encode_us,au_bytes,skipped,marks");
    CHECK(lines[1] == "0,5000,0.000,7,4000,100,0,");
    CHECK(lines[3] == "2," + std::to_string(5000 + 2 * Freq() / 100) + ",20.000,7,4002,100,3,RK");
    size_t files = 0;
    for ([[maybe_unused]] const auto& e : std::filesystem::directory_iterator(out.dir)) ++files;
    CHECK(files == 2);
}

TEST_CASE("flight recorder: a CSV that falls behind loses the oldest records, never the newest") {
    FlightDir     out(L"flight-csv-wrap");
    constexpr int kN = 5000;
    {
        FlightRecorder r("odd \\ name");
        for (int i = 0; i < kN; ++i) {
            FlightRecord rec;
            rec.qpc       = 1 + i;
            rec.encode_us = static_cast<uint32_t>(i);
            r.Push(rec);
        }
    }
    const auto lines = out.Lines("odd___name");
    REQUIRE(lines.size() > FlightRecorder::kCapacity);
    long long previous = -1;
    bool      ordered = true, values = true;
    for (size_t i = 1; i < lines.size(); ++i) {
        std::istringstream     in(lines[i]);
        std::vector<long long> v;
        for (std::string field; std::getline(in, field, ',') && v.size() < 5;) v.push_back(std::atoll(field.c_str()));
        REQUIRE(v.size() == 5);
        ordered  = ordered && v[0] > previous;
        values   = values && v[1] == v[0] + 1 && v[4] == v[0];
        previous = v[0];
    }
    CHECK(ordered);
    CHECK(values);
    CHECK(previous == kN - 1);
    CHECK(std::atoll(lines[lines.size() - FlightRecorder::kCapacity].c_str()) ==
          kN - static_cast<long long>(FlightRecorder::kCapacity));
}

// Measure the cost of Push on the pacer's tick path.
TEST_CASE("flight recorder: Push costs nanoseconds") {
    FlightRecorder r("bench");
    constexpr int  kN = 1'000'000;
    const auto     start = std::chrono::steady_clock::now();
    for (int i = 0; i < kN; ++i) {
        FlightRecord rec;
        rec.qpc       = i;
        rec.encode_us = static_cast<uint32_t>(i);
        r.Push(rec);
    }
    const double ns = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count() / kN;
    MESSAGE("FlightRecorder::Push: " << ns << " ns per call");
    CHECK(ns < 1000.0);
}

TEST_CASE("flight recorder: RawViews lists live recorders only") {
    FlightRecorder::RawView v[8];
    const size_t            before = FlightRecorder::RawViews(v, 8);
    {
        FlightRecorder r("live");
        CHECK(FlightRecorder::RawViews(v, 8) == before + 1);
    }
    CHECK(FlightRecorder::RawViews(v, 8) == before);
}

}  // namespace ombra::test
