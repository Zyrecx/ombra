// WakeEvent (wake_event.h).

#include <doctest/doctest.h>

#include "ombra/wake_event.h"

#include <chrono>
#include <thread>

namespace ombra::test {

using Clock = std::chrono::steady_clock;

TEST_CASE("WakeEvent: a set before the wait is kept, and one wait clears them all") {
    WakeEvent wake;
    CHECK(!wake.Wait(0));
    wake.Set();
    wake.Set();
    CHECK(wake.Wait(WakeEvent::kForever));
    CHECK(!wake.Wait(0));
}

TEST_CASE("WakeEvent: a wait nobody ends runs its whole time") {
    WakeEvent  wake;
    const auto start = Clock::now();
    CHECK(!wake.Wait(50));
    CHECK(Clock::now() - start >= std::chrono::milliseconds(45));  // Windows may end it a tick early
}

TEST_CASE("WakeEvent: a set ends a wait without a limit") {
    WakeEvent   wake;
    std::thread setter([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        wake.Set();
    });
    CHECK(wake.Wait(WakeEvent::kForever));
    setter.join();
    CHECK(!wake.Wait(0));
}

}  // namespace ombra::test
