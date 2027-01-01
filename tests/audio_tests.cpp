// LoopbackStampRepair (loopback_stamps.h). Headless, no audio hardware.

#include <doctest/doctest.h>

#include "ombra/loopback_stamps.h"

#include <cstdint>
#include <vector>

namespace ombra::test {

namespace {

constexpr int64_t kRepairFreq   = 10'000'000;
constexpr int64_t kTenMs        = kRepairFreq / 100;

PcmPacket TenMsPacket(int64_t qpc) {
    PcmPacket p;
    p.samples.assign(480 * 2, 0);
    p.qpc_ticks = qpc;
    return p;
}

LoopbackStampRepair RepairWith200msBuffer() {
    LoopbackStampRepair repair;
    repair.SetCapacity(20 * kTenMs, kRepairFreq);
    return repair;
}

}  // namespace

TEST_CASE("loopback stamp repair: true stamps pass through untouched, even after a stall") {
    LoopbackStampRepair    repair = RepairWith200msBuffer();
    std::vector<int64_t>   got;
    const auto emit = [&](const PcmPacket& p) { got.push_back(p.qpc_ticks); };
    const int64_t now = 1000 * kTenMs;
    // A stalled thread finds a full 200 ms buffer: every stamp is within the buffer's capacity.
    repair.BeginPass(now);
    for (int i = 0; i < 20; ++i) repair.Push(TenMsPacket(now - (20 - i) * kTenMs), emit, now);
    repair.EndPass(emit);
    REQUIRE(got.size() == 20);
    for (int i = 0; i < 20; ++i) CHECK(got[i] == now - (20 - i) * kTenMs);
    LoopbackStampRepair::Run run;
    CHECK_FALSE(repair.TakeFinishedRun(run));
}

TEST_CASE("loopback stamp repair: a stale run in one pass is laid back to back, ending at the pass") {
    LoopbackStampRepair    repair = RepairWith200msBuffer();
    std::vector<int64_t>   got;
    const auto emit = [&](const PcmPacket& p) { got.push_back(p.qpc_ticks); };
    // The 2026-10-12 shape: the last packet before the silence at t, then 20 packets stamped
    // straight on from t, arriving 14 s later.
    const int64_t t   = 1000 * kTenMs;
    const int64_t now = t + 1400 * kTenMs;
    repair.BeginPass(now);
    for (int i = 0; i < 20; ++i) repair.Push(TenMsPacket(t + (i + 1) * kTenMs), emit, now);
    CHECK(got.empty());  // held until the run's end is known
    repair.EndPass(emit);
    REQUIRE(got.size() == 20);
    for (int i = 0; i < 20; ++i) CHECK(got[i] == now - (20 - i) * kTenMs);

    LoopbackStampRepair::Run run;
    REQUIRE(repair.TakeFinishedRun(run) == false);  // still open: the next pass may continue it
    repair.BeginPass(now + kTenMs);
    repair.Push(TenMsPacket(now), emit, now + kTenMs);  // a true stamp ends it, untouched
    repair.EndPass(emit);
    CHECK(got.back() == now);
    REQUIRE(repair.TakeFinishedRun(run));
    CHECK(run.packets == 20);
    CHECK(run.frames == 20 * 480);
    CHECK(run.passes == 1);
    CHECK(run.span_ticks == 0);
    CHECK(run.raw_age_ticks == 1399 * kTenMs);
    CHECK_FALSE(repair.TakeFinishedRun(run));
}

TEST_CASE("loopback stamp repair: a run trickling in one packet a pass ends each packet at its pass") {
    LoopbackStampRepair    repair = RepairWith200msBuffer();
    std::vector<int64_t>   got;
    const auto emit = [&](const PcmPacket& p) { got.push_back(p.qpc_ticks); };
    const int64_t t   = 1000 * kTenMs;
    const int64_t now = t + 4700 * kTenMs;
    for (int i = 0; i < 20; ++i) {
        repair.BeginPass(now + i * kTenMs);
        repair.Push(TenMsPacket(t + (i + 1) * kTenMs), emit, now + i * kTenMs);
        repair.EndPass(emit);
        REQUIRE(got.size() == size_t(i + 1));
        CHECK(got.back() == now + (i - 1) * kTenMs);  // 10 ms long, ending where its pass began
    }
    repair.BeginPass(now + 20 * kTenMs);
    repair.Push(TenMsPacket(now + 19 * kTenMs), emit, now + 20 * kTenMs);
    repair.EndPass(emit);
    LoopbackStampRepair::Run run;
    REQUIRE(repair.TakeFinishedRun(run));
    CHECK(run.packets == 20);
    CHECK(run.passes == 20);
    CHECK(run.span_ticks == 19 * kTenMs);
}

TEST_CASE("loopback stamp repair: a true stamp later in the same pass caps the run and is kept") {
    LoopbackStampRepair    repair = RepairWith200msBuffer();
    std::vector<int64_t>   got;
    const auto emit = [&](const PcmPacket& p) { got.push_back(p.qpc_ticks); };
    const int64_t now = 5000 * kTenMs;
    repair.BeginPass(now);
    repair.Push(TenMsPacket(10 * kTenMs), emit, now);
    repair.Push(TenMsPacket(11 * kTenMs), emit, now);
    repair.Push(TenMsPacket(now - 3 * kTenMs), emit, now);  // fresh: the stale two end where it starts
    repair.EndPass(emit);
    REQUIRE(got.size() == 3);
    CHECK(got[0] == now - 5 * kTenMs);
    CHECK(got[1] == now - 4 * kTenMs);
    CHECK(got[2] == now - 3 * kTenMs);
}

TEST_CASE("loopback stamp repair: a permanent future offset is learned once and device spacing is kept") {
    LoopbackStampRepair  repair = RepairWith200msBuffer();
    std::vector<int64_t> got;
    const auto           emit = [&](const PcmPacket& p) { got.push_back(p.qpc_ticks); };
    // Stamps ahead by 2^32 * 10 ms (497.1 days) for good, one 10 ms packet per pass.
    constexpr int64_t kJump = int64_t{4294967296} * kTenMs;
    const int64_t     now   = 1'000'000 * kTenMs;
    for (int i = 0; i < 20; ++i) {
        repair.BeginPass(now + i * kTenMs);
        repair.Push(TenMsPacket(now + kJump + (i - 1) * kTenMs), emit, now + i * kTenMs);
        repair.EndPass(emit);
        REQUIRE(got.size() == size_t(i + 1));
        CHECK(got.back() == now + i * kTenMs);
    }
    // Every stamp is the raw stamp minus the same learned offset, so the device's own 10 ms
    // spacing (and any jitter in it) is kept instead of being replaced by the wake times.
    for (size_t i = 1; i < got.size(); ++i) CHECK(got[i] - got[i - 1] == kTenMs);
    int64_t offset = 0;
    REQUIRE(repair.TakeLearnedOffset(offset));
    CHECK(offset == kJump - kTenMs);
    CHECK_FALSE(repair.TakeLearnedOffset(offset));
    LoopbackStampRepair::Run run;
    CHECK_FALSE(repair.TakeFinishedRun(run));

    // Jitter in the corrected window is passed through as-is (raw minus the learned offset).
    const int64_t jitter_read = now + 25 * kTenMs;
    const int64_t jitter_raw  = jitter_read + offset + 5 * kTenMs + kTenMs / 2;
    repair.BeginPass(jitter_read);
    repair.Push(TenMsPacket(jitter_raw), emit, jitter_read);
    repair.EndPass(emit);
    REQUIRE(got.size() == 21);
    CHECK(got.back() == jitter_read + 5 * kTenMs + kTenMs / 2);
    CHECK_FALSE(repair.TakeLearnedOffset(offset));
}

TEST_CASE("loopback stamp repair: a future burst learns one offset and keeps the burst's spacing") {
    LoopbackStampRepair  repair = RepairWith200msBuffer();
    std::vector<int64_t> got;
    const auto           emit = [&](const PcmPacket& p) { got.push_back(p.qpc_ticks); };
    constexpr int64_t kJump = int64_t{4294967296} * kTenMs;
    const int64_t     now   = 1'000'000 * kTenMs;
    // Five packets read in one pass, all shifted by the same lead.
    repair.BeginPass(now);
    for (int i = 0; i < 5; ++i)
        repair.Push(TenMsPacket(now + kJump - (4 - i) * kTenMs), emit, now);
    CHECK(got.empty());  // held until the pass ends and the offset can be learned
    repair.EndPass(emit);
    REQUIRE(got.size() == 5);
    for (int i = 0; i < 5; ++i) CHECK(got[i] == now - (4 - i) * kTenMs);
    int64_t offset = 0;
    REQUIRE(repair.TakeLearnedOffset(offset));
    CHECK(offset == kJump);
    LoopbackStampRepair::Run run;
    CHECK_FALSE(repair.TakeFinishedRun(run));
}

TEST_CASE("loopback stamp repair: a future offset relearns only when a corrected stamp leaves the window") {
    LoopbackStampRepair  repair = RepairWith200msBuffer();
    std::vector<int64_t> got;
    const auto           emit = [&](const PcmPacket& p) { got.push_back(p.qpc_ticks); };
    constexpr int64_t kJump = int64_t{4294967296} * kTenMs;
    const int64_t     now   = 1'000'000 * kTenMs;

    repair.BeginPass(now);
    repair.Push(TenMsPacket(now + kJump - kTenMs), emit, now);
    repair.EndPass(emit);
    int64_t offset = 0;
    REQUIRE(repair.TakeLearnedOffset(offset));
    const int64_t first_offset = offset;
    REQUIRE(got.size() == 1);
    CHECK(got[0] == now);

    // The lead changes by 500 ms: the corrected stamp is now beyond the window, so the old
    // offset is dropped, the raw stamp is still future and held, and a new offset is learned.
    const int64_t changed = first_offset + 50 * kTenMs;
    const int64_t read2   = now + kTenMs;
    repair.BeginPass(read2);
    repair.Push(TenMsPacket(read2 + changed), emit, read2);
    repair.EndPass(emit);
    REQUIRE(got.size() == 2);
    CHECK(got[1] == read2);
    REQUIRE(repair.TakeLearnedOffset(offset));
    CHECK(offset == changed);
    CHECK_FALSE(repair.TakeLearnedOffset(offset));

    // Device spacing keeps using the new offset.
    const int64_t read3 = read2 + kTenMs;
    repair.BeginPass(read3);
    repair.Push(TenMsPacket(read3 + changed + kTenMs / 2), emit, read3);
    repair.EndPass(emit);
    REQUIRE(got.size() == 3);
    CHECK(got[2] == read3 + kTenMs / 2);
    CHECK_FALSE(repair.TakeLearnedOffset(offset));

    // The endpoint recovers to true stamps: the corrected stamp would be stale, so the offset is
    // dropped and the raw true stamp passes through untouched.
    const int64_t read4 = read3 + kTenMs;
    repair.BeginPass(read4);
    repair.Push(TenMsPacket(read4 - kTenMs), emit, read4);
    repair.EndPass(emit);
    REQUIRE(got.size() == 4);
    CHECK(got[3] == read4 - kTenMs);
    CHECK_FALSE(repair.TakeLearnedOffset(offset));
}

TEST_CASE("loopback stamp repair: future stamps are checked against the read time, not BeginPass") {
    LoopbackStampRepair  repair = RepairWith200msBuffer();
    std::vector<int64_t> got;
    const auto           emit = [&](const PcmPacket& p) { got.push_back(p.qpc_ticks); };
    const int64_t        pass = 1000 * kTenMs;
    const int64_t        read = pass + 500 * kTenMs;  // a pass that ran 5 s
    // 50 ms ahead of the read is within the future margin, even though it is 550 ms after BeginPass.
    const int64_t stamp = read + 5 * kTenMs;
    repair.BeginPass(pass);
    repair.Push(TenMsPacket(stamp), emit, read);
    repair.EndPass(emit);
    REQUIRE(got.size() == 1);
    CHECK(got[0] == stamp);
    int64_t offset = 0;
    CHECK_FALSE(repair.TakeLearnedOffset(offset));
}

TEST_CASE("loopback stamp repair: the largest stamp does not overflow and the next true stamp recovers") {
    LoopbackStampRepair  repair = RepairWith200msBuffer();
    std::vector<int64_t> got;
    const auto           emit = [&](const PcmPacket& p) { got.push_back(p.qpc_ticks); };
    const int64_t        now  = 1000 * kTenMs;
    repair.BeginPass(now);
    repair.Push(TenMsPacket(INT64_MAX), emit, now);
    repair.EndPass(emit);
    REQUIRE(got.size() == 1);
    CHECK(got[0] == now);
    int64_t offset = 0;
    REQUIRE(repair.TakeLearnedOffset(offset));
    CHECK(offset == LoopbackStampRepair::kMaxStamp - now);

    // A stale stamp minus that offset doesn't wrap into the window either.
    repair.BeginPass(now);
    repair.Push(TenMsPacket(0), emit, now);
    repair.EndPass(emit);
    REQUIRE(got.size() == 2);
    CHECK(got[1] == now - kTenMs);

    const int64_t read = now + kTenMs;
    repair.BeginPass(read);
    repair.Push(TenMsPacket(read), emit, read);
    repair.EndPass(emit);
    REQUIRE(got.size() == 3);
    CHECK(got[2] == read);
    CHECK_FALSE(repair.TakeLearnedOffset(offset));
}

// A glitch, not a shift: a true stamp follows, in the same pass or the next, and the offset must not
// stay. With a 2 s buffer a true stamp minus the 1 s offset would still look valid.
TEST_CASE("loopback stamp repair: a single stamp ahead of the clock keeps order and leaves no offset") {
    for (const bool same_pass : {true, false}) {
        for (const int buffer_packets : {20, 200}) {
            for (const int ahead_packets : {15, 100}) {
                CAPTURE(same_pass);
                CAPTURE(buffer_packets);
                CAPTURE(ahead_packets);
                LoopbackStampRepair repair;
                repair.SetCapacity(buffer_packets * kTenMs, kRepairFreq);
                std::vector<int64_t> got;
                const auto           emit = [&](const PcmPacket& p) { got.push_back(p.qpc_ticks); };
                const int64_t        now  = 1'000'000 * kTenMs;
                repair.BeginPass(now);
                repair.Push(TenMsPacket(now + ahead_packets * kTenMs), emit, now);
                int64_t read = now;
                if (!same_pass) {
                    repair.EndPass(emit);
                    read += kTenMs;
                    repair.BeginPass(read);
                }
                repair.Push(TenMsPacket(read), emit, read);
                repair.EndPass(emit);
                for (int i = 1; i <= 5; ++i) {
                    repair.BeginPass(read + i * kTenMs);
                    repair.Push(TenMsPacket(read + i * kTenMs), emit, read + i * kTenMs);
                    repair.EndPass(emit);
                }
                REQUIRE(got.size() == 7);
                CHECK(got[0] == read - kTenMs);
                for (int i = 0; i <= 5; ++i) CHECK(got[size_t(i) + 1] == read + i * kTenMs);
            }
        }
    }
}

TEST_CASE("loopback stamp repair: unknown buffer capacity leaves every stamp alone") {
    LoopbackStampRepair    repair;
    repair.SetCapacity(0, kRepairFreq);
    std::vector<int64_t>   got;
    const auto emit = [&](const PcmPacket& p) { got.push_back(p.qpc_ticks); };
    repair.BeginPass(5000 * kTenMs);
    repair.Push(TenMsPacket(kTenMs), emit, 5000 * kTenMs);
    repair.EndPass(emit);
    REQUIRE(got.size() == 1);
    CHECK(got[0] == kTenMs);
}

}  // namespace ombra::test
