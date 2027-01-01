// An encoder with no GPU that hands out a real H.264 stream (h264_fixture.h), so what it "encodes" can be
// saved and played.
#pragma once

#include "ombra/encoder.h"
#include "support/h264_fixture.h"

#include <chrono>
#include <cstddef>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace ombra::test {

// The fixture's stream, one access unit per frame asked for. Like a real encoder it goes on where it
// stopped after skipped ticks: a P-frame needs the one before it.
class FixtureEncoder : public IVideoEncoder {
public:
    bool Open(GpuDevice*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, const EncoderOptions&) override { return true; }
    bool TryOpen(GpuDevice*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, const EncoderOptions&) override { return true; }
    VideoCodec Codec() const override { return VideoCodec::H264; }
    const std::vector<uint8_t>& SequenceParams() const override { return StandardFixture().sps_pps; }
    bool RegisterSlot(GpuTexture*, uint32_t, uint32_t) override { return true; }
    AccessUnit EncodeSlot(uint32_t, uint32_t, uint32_t, uint64_t) override {
        const auto& aus = StandardFixture().aus;
        if (stall_at && next_ == *stall_at) std::this_thread::sleep_for(std::chrono::milliseconds(300));
        const auto& au = aus[next_++ % aus.size()];
        return {au.annexb.data(), au.annexb.size(), au.idr, true};
    }
    void UnlockLast() override {}
    bool Faulted() const override { return false; }
    const std::string& FaultReason() const override { return reason_; }
    void Close() override {}

    std::optional<size_t> stall_at;  // set before the pacer starts: this frame takes 300 ms

private:
    size_t      next_ = 0;
    std::string reason_;
};

}  // namespace ombra::test
