// The AMD and Intel encoder on Linux: VAAPI through the system's libavcodec. H.264 and HEVC; an AV1 request
// records H.264, because AV1 through VAAPI hung a Radeon 780M's video block at 1440p60.
//
// Per frame: the slot is drawn as NV12 straight into the encoder's own surface (shared memory, no copy), and
// every frame in returns its own AU: no B-frames, one frame in flight.
#pragma once

#include "ombra/encoder.h"

#include <atomic>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace ombra {

class VaapiEncoder : public IVideoEncoder {
public:
    VaapiEncoder();
    ~VaapiEncoder() override;
    bool Open(GpuDevice* device, uint32_t width, uint32_t height, uint32_t fps, uint32_t bitrate_kbps,
              uint32_t keyframe_sec, const EncoderOptions& options = {}) override;
    bool TryOpen(GpuDevice* device, uint32_t width, uint32_t height, uint32_t fps, uint32_t bitrate_kbps,
                 uint32_t keyframe_sec, const EncoderOptions& options = {}) override;
    VideoCodec Codec() const override { return codec_; }
    VideoCodec CodecFor(VideoCodec requested) const override {
        return requested == VideoCodec::AV1 ? VideoCodec::H264 : requested;
    }
    const std::vector<uint8_t>& SequenceParams() const override { return sequence_params_; }
    bool       RegisterSlot(GpuTexture* tex, uint32_t width, uint32_t height) override;
    AccessUnit EncodeSlot(uint32_t slot, uint32_t width, uint32_t height, uint64_t timestamp) override;
    void       UnlockLast() override;
    bool               Faulted() const override { return faulted_.load(std::memory_order_acquire); }
    const std::string& FaultReason() const override { return fault_reason_; }
    std::string        FaultCode() const override { return fault_code_; }
    std::optional<SizeRange> SizeLimits() const override { return size_limits_; }
    void               Close() override;

private:
    struct Gpu;

    // `status`: libavcodec's error, 0 when it isn't one.
    void Fault(const std::string& what, int status);
    bool OpenFailed(const std::string& what, int status = 0);  // die()s unless opened via TryOpen
    bool Fits(uint32_t width, uint32_t height);  // reads size_limits_; a failed open when outside them
    int  OpenCodec(const char* name, uint32_t width, uint32_t height, uint32_t fps, uint32_t bitrate_kbps,
                   uint32_t keyframe_sec, const EncoderOptions& options, bool low_power);

    bool                 nonfatal_open_ = false;
    VideoCodec           codec_         = VideoCodec::H264;
    std::vector<uint8_t> sequence_params_;
    std::optional<SizeRange> size_limits_;  // what the driver says for codec_, read in Open
    std::unique_ptr<Gpu> gpu_;

    std::atomic<bool> faulted_{false};
    std::string       fault_reason_;
    std::string       fault_code_;
};

}  // namespace ombra
