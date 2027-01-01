// The child that tests a GPU after a hang (encoder_health.h): its command line and its verdicts. The
// "gpu" case runs the real `encprobe` child on each hardware encoder this machine has.

#include <doctest/doctest.h>

#include "ombra/child_process.h"
#include "ombra/encode_target.h"
#include "ombra/encoder_health.h"

namespace ombra::test {

namespace {

ChildRun Ran(std::string output, uint32_t exit_code = 1) {
    ChildRun run;
    run.output    = std::move(output);
    run.exit_code = exit_code;
    return run;
}

}  // namespace

TEST_CASE("encoder health: the child's command line round-trips and rejects what no encoder opens") {
    EncoderHealthRequest in;
    in.backend          = EncoderBackend::Amf;
    in.luid             = LUID{0x1234, 0x1};
    in.codec            = VideoCodec::HEVC;
    in.width            = 1920;
    in.height           = 1080;
    in.fps              = 60;
    in.kbps             = 30000;
    in.keyframe_sec     = 2;
    in.preset           = "p5";
    in.rate_control     = "cqp";
    in.cq               = 23;
    in.max_bitrate_kbps = 50000;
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

    // The device worked until the test used it: what an encoder's own fault looked like there (AMF).
    const EncoderHealthResult lost = FinishEncoderHealth(
        Ran("try=device\ntry=open\ntry=encode\nfault=GPU removed with a frame in flight:24 GPU removed with a frame "
            "in flight  (AMF_REPEAT)\nremoved=0x887A0007\nresult=encode_failed\n"));
    CHECK(lost.verdict == HealthVerdict::kDeviceLost);
    CHECK(lost.detail.find("at encode") != std::string::npos);
    CHECK(lost.detail.find("0x887A0007") != std::string::npos);
    CHECK(FinishEncoderHealth(Ran("try=open\nremoved=0x887A0005\nresult=open_failed\n")).verdict == HealthVerdict::kDeviceLost);
    // No device to begin with: a GPU still resetting.
    CHECK(FinishEncoderHealth(Ran("try=device\nfault=D3D11CreateDevice 0x887A0005\nresult=no_device\n")).verdict ==
          HealthVerdict::kOpenFailed);

    ChildRun stopped = Ran("try=encode\n");
    stopped.stopped = true;
    CHECK(FinishEncoderHealth(stopped).verdict == HealthVerdict::kStopped);
    ChildRun missing;
    missing.error = "CreateProcess failed";
    CHECK(FinishEncoderHealth(missing).verdict == HealthVerdict::kEncodeFailed);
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
