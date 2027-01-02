// The permission to record a monitor, against a stand-in portal.
#include <doctest/doctest.h>

#include "ombra/screencast_linux.h"
#include "support/fake_portal_linux.h"
#include "support/test_env.h"

#include <unistd.h>

#include <chrono>
#include <thread>

namespace ombra::test {

using State  = ScreenCast::State;
using Wanted = ScreenCast::Wanted;

namespace {

constexpr uint32_t kWaitMs = 5000;

bool Becomes(const ScreenCast& cast, State state) {
    for (int i = 0; i < 500 && cast.Now().state != state; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    return cast.Now().state == state;
}

}  // namespace

#define OMBRA_TEST_BUS(bus)                                                       \
    const TestBus bus;                                                            \
    if (bus.Address().empty()) {                                                  \
        MESSAGE("dbus-daemon isn't installed: nothing was tested");               \
        return;                                                                   \
    }

TEST_CASE("screen share: one permission serves every rebuild") {
    OMBRA_TEST_BUS(bus)
    FakePortal portal(bus.Address());
    ScreenCast cast(TestOutputPath(L"screencast_once"), bus.Address());
    for (int i = 0; i < 5; ++i) {
        const auto status = cast.Want({"DP-1"}, kWaitMs);
        REQUIRE_MESSAGE(status.state == State::Live, status.reason);
        CHECK(status.node == 42);
        CHECK(status.session == 1);
        std::string error;
        const int   fd = cast.OpenRemote(error);
        CHECK_MESSAGE(fd >= 0, error);
        if (fd >= 0) close(fd);
    }
    const auto seen = portal.Calls();
    CHECK(seen.starts == 1);
    CHECK(seen.cursor_mode == 2);
    CHECK(seen.persist_mode == 2);

    // Without the cursor it is another session, with the permission the first one left.
    CHECK(cast.Want({"DP-1", false}, kWaitMs).session == 2);
    CHECK(portal.Calls().cursor_mode == 1);
    CHECK(portal.Calls().tokens == std::vector<std::string>{"", "token1"});
    CHECK(portal.WaitFor([](const auto& s) { return s.sessions_closed == 1; }));
}

TEST_CASE("screen share: each monitor's permission is remembered, and replaced when used") {
    OMBRA_TEST_BUS(bus)
    FakePortal         portal(bus.Address());
    const std::wstring file = TestOutputPath(L"screencast_tokens");
    for (const char* monitor : {"DP-1", "DP-10", "DP-1", "DP-1", "DP-10"}) {
        ScreenCast cast(file, bus.Address());
        CHECK(cast.Want({monitor}, kWaitMs).state == State::Live);
    }
    CHECK(portal.Calls().tokens == std::vector<std::string>{"", "", "token1", "token3", "token2"});
}

TEST_CASE("screen share: a refusal isn't asked again until the person wants it") {
    OMBRA_TEST_BUS(bus)
    FakePortal portal(bus.Address());
    portal.Answer(FakePortal::Reply::Refuse);
    ScreenCast cast(TestOutputPath(L"screencast_refused"), bus.Address());
    for (int i = 0; i < 3; ++i) CHECK(cast.Want({"DP-1", i != 1}, kWaitMs).state == State::Refused);
    CHECK(portal.Calls().starts == 1);
    std::string error;
    CHECK(cast.OpenRemote(error) == -1);

    portal.Answer(FakePortal::Reply::Grant);
    cast.AskAgain();
    CHECK(cast.Want({"DP-1"}, kWaitMs).state == State::Live);
}

TEST_CASE("screen share: a portal that restarted while nothing ran is asked as if it hadn't") {
    OMBRA_TEST_BUS(bus)
    ScreenCast cast(TestOutputPath(L"screencast_restarted"), bus.Address());
    {
        FakePortal portal(bus.Address());
        portal.Answer(FakePortal::Reply::Refuse);
        CHECK(cast.Want({"DP-1"}, kWaitMs).state == State::Refused);
    }
    FakePortal portal(bus.Address());
    cast.AskAgain();
    const auto status = cast.Want({"DP-1"}, kWaitMs);
    CHECK_MESSAGE(status.state == State::Live, status.reason);
}

TEST_CASE("screen share: a session closed while its dialog is open ends the wait") {
    OMBRA_TEST_BUS(bus)
    FakePortal portal(bus.Address());
    portal.Answer(FakePortal::Reply::Silent);
    ScreenCast cast(TestOutputPath(L"screencast_closed"), bus.Address());
    CHECK(cast.Want({"DP-1"}, 0).state == State::Asking);
    REQUIRE(portal.WaitFor([](const auto& s) { return s.starts == 1; }));
    portal.StopSharing();
    CHECK(Becomes(cast, State::Failed));  // too fast to be a person's answer
}

TEST_CASE("screen share: stopping it in the desktop holds like a refusal") {
    OMBRA_TEST_BUS(bus)
    FakePortal portal(bus.Address());
    ScreenCast cast(TestOutputPath(L"screencast_stopped"), bus.Address());
    REQUIRE(cast.Want({"DP-1"}, kWaitMs).state == State::Live);
    portal.StopSharing();
    CHECK(Becomes(cast, State::Refused));
    CHECK(cast.Want({"DP-1"}, kWaitMs).state == State::Refused);
    CHECK(portal.Calls().starts == 1);
}

TEST_CASE("screen share: an open dialog is waited for, and closed on the way out") {
    OMBRA_TEST_BUS(bus)
    FakePortal portal(bus.Address());
    portal.Answer(FakePortal::Reply::Silent);
    {
        ScreenCast cast(TestOutputPath(L"screencast_dialog"), bus.Address());
        CHECK(cast.Want({"DP-1"}, 50).state == State::Asking);
        REQUIRE(portal.WaitFor([](const auto& s) { return s.starts == 1; }));
        CHECK(cast.Want({"DP-1"}, 50).state == State::Asking);
        CHECK(portal.Calls().starts == 1);
    }
    CHECK(portal.WaitFor([](const auto& s) { return s.dialogs_closed == 1 && s.sessions_closed == 1; }));
}

TEST_CASE("screen share: a portal that stops is asked again once it is back") {
    OMBRA_TEST_BUS(bus)
    ScreenCast cast(TestOutputPath(L"screencast_lost"), bus.Address());
    const auto none = cast.Want({"DP-1"}, kWaitMs);
    CHECK(none.state == State::Failed);
    CHECK_FALSE(none.reason.empty());
    {
        FakePortal portal(bus.Address());
        CHECK(cast.Want({"DP-1"}, kWaitMs).state == State::Live);
    }
    CHECK(Becomes(cast, State::Failed));
    FakePortal portal(bus.Address());
    portal.SetNodes({7, 8});  // KDE: the last one is meant
    const auto back = cast.Want({"DP-1"}, kWaitMs);
    CHECK(back.state == State::Live);
    CHECK(back.node == 8);
    CHECK(back.session == 2);
    CHECK(portal.Calls().tokens == std::vector<std::string>{"token1"});
}

}  // namespace ombra::test
