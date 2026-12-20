// The hang gate (encoder_health.h): its schedule, the child's command line and its verdicts. The
// "gpu" case runs the real `encprobe` child on each hardware encoder this machine has.

#include <doctest/doctest.h>

#include "ombra/child_process.h"
#include "ombra/encode_target.h"
#include "ombra/encoder_health.h"

#include <chrono>

namespace ombra::test {

namespace {

using namespace std::chrono_literals;
using Clock = HangGate::Clock;

EncoderHealthRequest AmfRequest() {
    EncoderHealthRequest r;
    r.backend      = EncoderBackend::Amf;
    r.luid         = LUID{0x1234, 0x1};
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

ChildRun Ran(std::string output, DWORD exit_code = 1) {
    ChildRun run;
    run.output    = std::move(output);
    run.exit_code = exit_code;
    return run;
}

}  // namespace

TEST_CASE("encoder health: the child's command line round-trips and rejects what no encoder opens") {
    const EncoderHealthRequest in = AmfRequest();
    const auto out = ParseEncoderHealthArgs(EncoderHealthArgs(in));
    REQUIRE(out);
    CHECK(out->backend == in.backend);
    CHECK(SameLuid(out->luid, in.luid));
    CHECK(out->codec == in.codec);
    CHECK(out->width == 1920);
    CHECK(out->height == 1080);
    CHECK(out->fps == 60);
    CHECK(out->kbps == 30000);
    CHECK(out->keyframe_sec == 2);
    CHECK(out->preset == "p5");
    CHECK(out->rate_control == "cqp");
    CHECK(out->cq == 23);
    CHECK(out->max_bitrate_kbps == 50000);

    EncoderHealthRequest x264 = in;
    x264.backend = EncoderBackend::X264;
    CHECK_FALSE(ParseEncoderHealthArgs(EncoderHealthArgs(x264)));  // x264 never leaks
    EncoderHealthRequest empty = in;
    empty.width = 0;
    CHECK_FALSE(ParseEncoderHealthArgs(EncoderHealthArgs(empty)));
    CHECK_FALSE(ParseEncoderHealthArgs(L""));
    CHECK_FALSE(ParseEncoderHealthArgs(EncoderHealthArgs(in) + L" stray"));
    CHECK_FALSE(ParseEncoderHealthArgs(EncoderHealthArgs(in) + L" size=12x"));
    CHECK_FALSE(ParseEncoderHealthArgs(EncoderHealthArgs(in) + L" backend=9"));
    CHECK_FALSE(ParseEncoderHealthArgs(EncoderHealthArgs(in) + L" fps=-1"));
}

TEST_CASE("encoder health: verdicts from what the child printed and how it ended") {
    CHECK(FinishEncoderHealth(Ran("try=device\ntry=open\ntry=encode\ntry=close\nresult=ok\n", 0)).verdict ==
          HealthVerdict::kPassed);
    // "ok" without exit 0 is a crash on the way out.
    CHECK(FinishEncoderHealth(Ran("result=ok\n", 0xC0000005)).verdict == HealthVerdict::kEncodeFailed);

    const EncoderHealthResult hung = FinishEncoderHealth(Ran("try=encode\ntimeout=stall\nresult=hung\n"));
    CHECK(hung.verdict == HealthVerdict::kHung);
    CHECK(hung.detail.find("encode") != std::string::npos);

    ChildRun killed = Ran("try=open\n");
    killed.timed_out = true;
    CHECK(FinishEncoderHealth(killed).verdict == HealthVerdict::kHung);

    const EncoderHealthResult refused = FinishEncoderHealth(Ran("try=open\nfault=no_session out of sessions\nresult=open_failed\n"));
    CHECK(refused.verdict == HealthVerdict::kOpenFailed);
    CHECK(refused.detail.find("out of sessions") != std::string::npos);
    CHECK(FinishEncoderHealth(Ran("try=device\nresult=no_device\n")).verdict == HealthVerdict::kOpenFailed);

    CHECK(FinishEncoderHealth(Ran("try=encode\nresult=encode_failed\n")).verdict == HealthVerdict::kEncodeFailed);
    CHECK(FinishEncoderHealth(Ran("try=close\nresult=close_leaked\n")).verdict == HealthVerdict::kEncodeFailed);
    CHECK(FinishEncoderHealth(Ran("try=encode\n", 0xC0000005)).verdict == HealthVerdict::kEncodeFailed);

    ChildRun stopped = Ran("try=encode\n");
    stopped.stopped = true;
    CHECK(FinishEncoderHealth(stopped).verdict == HealthVerdict::kStopped);
    ChildRun missing;
    missing.error = "CreateProcess failed";
    CHECK(FinishEncoderHealth(missing).verdict == HealthVerdict::kEncodeFailed);
}

TEST_CASE("hang gate: blocks only the GPU and backend that leaked, and probes on a spacing-out schedule") {
    const EncoderHealthRequest req = AmfRequest();
    const Clock::time_point t0{std::chrono::hours(1)};
    HangGate gate;
    CHECK_FALSE(gate.IsClosed());
    CHECK_FALSE(gate.Blocks(req.luid, req.backend));

    gate.Close(req, t0);
    CHECK(gate.Blocks(req.luid, EncoderBackend::Amf));
    CHECK_FALSE(gate.Blocks(req.luid, EncoderBackend::Qsv));
    CHECK_FALSE(gate.Blocks(LUID{0x9999, 0}, EncoderBackend::Amf));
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

// The real child, on each hardware encoder here: a healthy GPU passes.
TEST_CASE("gpu: the encprobe child passes on a healthy GPU" * doctest::test_suite("gpu")) {
    const auto adapters = EnumerateAdapters(nullptr);
    int ran = 0;
    for (const char* vendor : {"nvidia", "amd"}) {
        const auto adapter = PickEncodeAdapter(adapters, vendor, EncoderProbeCapsSnapshot());
        if (!adapter || adapter->backend == EncoderBackend::X264) continue;
        CAPTURE(vendor);
        EncoderHealthRequest req;
        req.backend = adapter->backend;
        req.luid    = adapter->luid;
        req.width   = 1280;
        req.height  = 720;
        req.fps     = 60;
        req.kbps    = 8000;
        const EncoderHealthResult r = CheckEncoderHealth(req, nullptr);
        CAPTURE(r.detail);
        CHECK(r.verdict == HealthVerdict::kPassed);
        CHECK_FALSE(r.lingering);
        CHECK(r.elapsed_ms < 10000);
        ++ran;
    }
    if (ran == 0) MESSAGE("no hardware encoder: skipped");
}

}  // namespace ombra::test
