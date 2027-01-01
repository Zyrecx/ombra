// The hang gate (encoder_health.h): which GPU it blocks and its schedule. The child it waits for:
// encoder_health_child_tests.cpp.

#include <doctest/doctest.h>

#include "ombra/encoder_health.h"

#include <chrono>
#include <cstdint>

namespace ombra::test {

namespace {

using namespace std::chrono_literals;
using Clock = HangGate::Clock;

AdapterId Gpu(uint32_t id) {
#ifdef _WIN32
    return AdapterId{id, 0x1};
#else
    return AdapterId{id};
#endif
}

EncoderHealthRequest AmfRequest() {
    EncoderHealthRequest r;
    r.backend      = EncoderBackend::Amf;
    r.luid         = Gpu(0x1234);
    r.codec        = VideoCodec::HEVC;
    r.width        = 1920;
    r.height       = 1080;
    r.fps          = 60;
    r.kbps         = 30000;
    r.keyframe_sec = 2;
    r.preset       = "p5";
    r.rate_control = "cqp";
    r.cq           = 23;
    r.max_bitrate_kbps = 50000;
    return r;
}

}  // namespace

TEST_CASE("hang gate: blocks only the GPU and backend that leaked, and probes on a spacing-out schedule") {
    const EncoderHealthRequest req = AmfRequest();
    const Clock::time_point t0{std::chrono::hours(1)};
    HangGate gate;
    CHECK_FALSE(gate.IsClosed());
    CHECK_FALSE(gate.Blocks(req.luid, req.backend));

    gate.Close(req, t0);
    CHECK(gate.Blocks(req.luid, EncoderBackend::Amf));
    CHECK_FALSE(gate.Blocks(req.luid, EncoderBackend::Qsv));
    CHECK_FALSE(gate.Blocks(Gpu(0x9999), EncoderBackend::Amf));
    CHECK(gate.ProbeDue(t0));  // the first probe runs at once
    CHECK(gate.Strikes() == 0);

    // Failures space out: 5 s, 15 s, 30 s, 1 min, 2 min, then every 5 min for good.
    const std::chrono::seconds expected[] = {5s, 15s, 30s, 60s, 120s, 300s, 300s, 300s};
    Clock::time_point now = t0;
    for (const auto wait : expected) {
        gate.Record(HealthVerdict::kHung, now);
        CHECK(gate.IsClosed());
        CHECK_FALSE(gate.ProbeDue(now + wait - 1ms));
        CHECK(gate.ProbeDue(now + wait));
        now += wait;
    }
    CHECK(gate.FailedProbes() == 8);

    // Interrupted probes say nothing.
    gate.Record(HealthVerdict::kStopped, now);
    CHECK(gate.FailedProbes() == 8);

    gate.Record(HealthVerdict::kPassed, now);
    CHECK_FALSE(gate.IsClosed());
    CHECK_FALSE(gate.Blocks(req.luid, req.backend));
}

TEST_CASE("hang gate: a hang soon after a pass waits longer; one long after starts over") {
    const EncoderHealthRequest req = AmfRequest();
    const Clock::time_point t0{std::chrono::hours(1)};
    HangGate gate;
    gate.Close(req, t0);
    gate.Record(HealthVerdict::kPassed, t0);
    gate.Close(req, t0 + 6s);  // the same trouble coming back
    CHECK(gate.Strikes() == 1);
    CHECK_FALSE(gate.ProbeDue(t0 + 6s));
    CHECK(gate.ProbeDue(t0 + 11s));
    gate.Record(HealthVerdict::kPassed, t0 + 11s);
    gate.Close(req, t0 + 12s);
    CHECK(gate.Strikes() == 2);
    CHECK(gate.ProbeDue(t0 + 27s));
    gate.Record(HealthVerdict::kPassed, t0 + 27s);

    gate.Close(req, t0 + 27s + HangGate::kHealthyReset);
    CHECK(gate.Strikes() == 0);
    CHECK(gate.FailedProbes() == 0);
    CHECK(gate.ProbeDue(t0 + 27s + HangGate::kHealthyReset));
}

TEST_CASE("hang gate: an encoder that keeps refusing to open opens the gate; a successor keeps the schedule") {
    const EncoderHealthRequest req = AmfRequest();
    const Clock::time_point t0{std::chrono::hours(1)};
    HangGate gate;
    gate.Close(req, t0);
    // Mid-reset: no device or encoder yet, waited out like a hang.
    gate.Record(HealthVerdict::kOpenFailed, t0);
    CHECK(gate.IsClosed());
    gate.Record(HealthVerdict::kHung, t0 + 5s);  // a hang in between starts the count over
    for (int i = 1; i < HangGate::kOpenFailuresBeforeOpening; ++i) {
        gate.Record(HealthVerdict::kOpenFailed, t0 + 1min);
        CHECK(gate.IsClosed());
    }
    gate.Record(HealthVerdict::kOpenFailed, t0 + 2min);  // a refusal that lasts: the open path decides
    CHECK_FALSE(gate.IsClosed());

    HangGate successor;
    successor.Inherit(3, t0);
    CHECK_FALSE(successor.IsClosed());
    successor.Close(req, t0 + 1min);
    CHECK(successor.Strikes() == 4);
    CHECK_FALSE(successor.ProbeDue(t0 + 1min + 59s));
    CHECK(successor.ProbeDue(t0 + 2min));

    HangGate restart;
    restart.Close(req, t0);
    CHECK_FALSE(restart.RestartPending());
    restart.RequestRestart();
    CHECK(restart.TakeRestart());
    CHECK_FALSE(restart.TakeRestart());  // once
}

TEST_CASE("hang gate: follows a GPU that came back as a new adapter, on the same schedule") {
    const EncoderHealthRequest req = AmfRequest();
    const AdapterId            back = Gpu(0x5678);
    const Clock::time_point    t0{std::chrono::hours(1)};
    HangGate gate;
    gate.Close(req, t0);
    for (int i = 1; i < HangGate::kOpenFailuresBeforeOpening; ++i) gate.Record(HealthVerdict::kOpenFailed, t0);
    const auto next = gate.NextProbe();
    gate.Follow(back);
    CHECK(gate.Blocks(back, req.backend));
    CHECK_FALSE(gate.Blocks(req.luid, req.backend));
    CHECK(gate.Request().width == req.width);
    CHECK(gate.NextProbe() == next);
    gate.Record(HealthVerdict::kOpenFailed, t0);  // the missing adapter's refusals don't count for it
    CHECK(gate.IsClosed());
}

TEST_CASE("hang gate: test encodes that lose the GPU twice are the last ones") {
    const EncoderHealthRequest req = AmfRequest();
    const Clock::time_point    t0{std::chrono::hours(1)};
    HangGate gate;
    gate.Close(req, t0);
    gate.Record(HealthVerdict::kDeviceLost, t0);
    CHECK_FALSE(gate.GaveUp());
    CHECK(gate.ProbeDue(t0 + 5s));
    SUBCASE("in a row") {}
    SUBCASE("with a refusal and a new LUID in between") {
        gate.Record(HealthVerdict::kOpenFailed, t0 + 5s);
        gate.Follow(Gpu(0x5678));
    }
    SUBCASE("not when one passed in between") {
        gate.Record(HealthVerdict::kPassed, t0 + 5s);
        gate.Close(req, t0 + 6s);
        gate.Record(HealthVerdict::kDeviceLost, t0 + 20s);
        CHECK_FALSE(gate.GaveUp());
    }
    gate.Record(HealthVerdict::kDeviceLost, t0 + 1min);
    CHECK(gate.GaveUp());
    CHECK(gate.IsClosed());
    CHECK_FALSE(gate.ProbeDue(t0 + std::chrono::hours(24)));
    for (int i = 0; i < HangGate::kOpenFailuresBeforeOpening; ++i) gate.Record(HealthVerdict::kOpenFailed, t0 + 2min);
    CHECK(gate.GaveUp());  // one still running when it gave up can't open it
}

TEST_CASE("hang gate: a missing GPU is waited for a fixed time, however long the schedule has grown") {
    const Clock::time_point t0{std::chrono::hours(1)};
    HangGate gate;
    gate.Inherit(6, t0);
    gate.Close(AmfRequest(), t0);
    CHECK(gate.NextProbe() - t0 > HangGate::kMissingWait);
    CHECK(gate.AwaitMissing(t0));
    gate.Present();  // back for a moment: the wait starts over
    // Polled each second from `from`: how long until the CPU may record.
    const auto waited = [&](Clock::time_point from) {
        auto t = from;
        while (gate.AwaitMissing(t) && t - from < std::chrono::minutes(2)) t += std::chrono::seconds(1);
        return t - from;
    };
    CHECK(gate.AwaitMissing(t0 + std::chrono::seconds(3)));
    CHECK(gate.AwaitMissing(t0 + std::chrono::minutes(5)));  // nobody asked in between: starts over
    CHECK(waited(t0 + std::chrono::minutes(10)) == HangGate::kMissingWait);
    CHECK(gate.IsClosed());  // the GPU still needs its test
    CHECK(gate.Blocks(AmfRequest().luid, AmfRequest().backend));
    gate.Present();
    CHECK_FALSE(gate.AwaitMissing(t0 + std::chrono::minutes(20)));  // the CPU isn't held twice
    gate.Record(HealthVerdict::kPassed, t0 + std::chrono::minutes(21));
    gate.Close(AmfRequest(), t0 + std::chrono::minutes(22));
    CHECK(waited(t0 + std::chrono::minutes(22)) == HangGate::kMissingWait);  // a new hang waits again
}

TEST_CASE("SharedRestart: one start for every asker, and another try when it didn't start") {
    SharedRestart restart;
    int           starts = 0;
    CHECK_FALSE(restart.Request([&] { return ++starts, false; }));
    CHECK(restart.Request([&] { return ++starts, true; }));
    CHECK(restart.Request([&] { return ++starts, false; }));  // under way: not asked again
    CHECK(starts == 2);
}

}  // namespace ombra::test
