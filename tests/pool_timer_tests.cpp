#include "ombra/pool_timer.h"

#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <thread>

using namespace ombra;

namespace {

void SleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

bool Reaches(const std::atomic<int>& count, int want) {
    for (int i = 0; i < 1000 && count < want; ++i) SleepMs(5);
    return count >= want;
}

}  // namespace

TEST_CASE("pool timer: once each time it is armed, and not before") {
    std::atomic<int> calls{0};
    const auto       timer = PoolTimer::Create([&] { ++calls; });
    REQUIRE(timer);
    SleepMs(30);
    CHECK(calls == 0);
    const auto from = std::chrono::steady_clock::now();
    timer->Arm(60);
    REQUIRE(Reaches(calls, 1));
    CHECK(std::chrono::steady_clock::now() - from >= std::chrono::milliseconds(40));  // the system's tick is 16
    SleepMs(100);
    CHECK(calls == 1);
    timer->Arm(0);
    CHECK(Reaches(calls, 2));
}

TEST_CASE("pool timer: the last time set counts, and none once disarmed") {
    std::atomic<int> calls{0};
    const auto       timer = PoolTimer::Create([&] { ++calls; });
    REQUIRE(timer);
    timer->Arm(60'000);
    timer->Arm(0);  // sooner than it was waiting for
    REQUIRE(Reaches(calls, 1));
    timer->Arm(100);
    timer->Disarm();
    SleepMs(250);
    CHECK(calls == 1);
}

TEST_CASE("pool timer: a callback arms it again") {
    std::atomic<int>           calls{0};
    std::atomic<PoolTimer*>    self{nullptr};
    std::unique_ptr<PoolTimer> timer = PoolTimer::Create([&] {
        if (++calls < 5) self.load()->Arm(1);
    });
    REQUIRE(timer);
    self = timer.get();
    timer->Arm(0);
    CHECK(Reaches(calls, 5));
    SleepMs(50);
    CHECK(calls == 5);
}

TEST_CASE("pool timer: a callback under way at its end arms nothing") {
    std::atomic<int>           started{0}, ended{0};
    std::atomic<PoolTimer*>    self{nullptr};
    std::unique_ptr<PoolTimer> timer = PoolTimer::Create([&] {
        ++started;
        SleepMs(100);
        self.load()->Arm(0);
        ++ended;
    });
    REQUIRE(timer);
    self = timer.get();
    timer->Arm(0);
    REQUIRE(Reaches(started, 1));
    timer.reset();
    SleepMs(50);
    CHECK(started == 1);
    CHECK(ended == 1);
}

TEST_CASE("pool timer: its end waits for a callback under way, and not for the time set") {
    std::atomic<int>           started{0}, ended{0};
    std::unique_ptr<PoolTimer> timer = PoolTimer::Create([&] {
        ++started;
        SleepMs(100);
        ++ended;
    });
    REQUIRE(timer);
    timer->Arm(0);
    REQUIRE(Reaches(started, 1));
    timer->Arm(60'000);
    timer.reset();
    CHECK(ended == 1);
    CHECK(started == 1);
}
