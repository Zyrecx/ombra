// WakeEvent and StopEvent (wake_event.h).

#include <doctest/doctest.h>

#include "ombra/wake_event.h"

#include <chrono>
#include <functional>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#else
#include <poll.h>
#endif

namespace ombra::test {

using Clock = std::chrono::steady_clock;

namespace {

// Waits on the event itself, as a thread that waits for something else too does.
bool NativeWait(const StopEvent& stop, int timeout_ms) {
#ifdef _WIN32
    return WaitForSingleObject(stop.Native(), static_cast<DWORD>(timeout_ms)) == WAIT_OBJECT_0;
#else
    pollfd wait{stop.Native(), POLLIN, 0};
    return poll(&wait, 1, timeout_ms) == 1;
#endif
}

}  // namespace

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

TEST_CASE("StopEvent: stays set for every wait, however often it is set") {
    StopEvent stop;
    REQUIRE(stop.Valid());
    CHECK(!stop.IsSet());
    CHECK(!NativeWait(stop, 0));
    stop.Set();
    stop.Set();
    for (int i = 0; i < 3; ++i) {
        CHECK(stop.IsSet());
        CHECK(NativeWait(stop, 0));
    }
}

TEST_CASE("StopEvent: ends the waits of two threads, which find it set") {
    StopEvent  stop;
    bool       ended[2]{};
    const auto wait = [&](bool& out) { out = NativeWait(stop, 10'000) && stop.IsSet(); };
    std::thread a(wait, std::ref(ended[0])), b(wait, std::ref(ended[1]));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    stop.Set();
    a.join();
    b.join();
    CHECK(ended[0]);
    CHECK(ended[1]);
}

}  // namespace ombra::test
