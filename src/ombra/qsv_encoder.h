// Intel Quick Sync implementation of IVideoEncoder (AV1, HEVC or H.264), through Intel's libvpl
// dispatcher: it finds the runtime the graphics driver installed, the current one (11th gen and
// newer) or the older Media SDK one. Parameter choices follow OBS's plugins/obs-qsv11 (tag 30.2.3)
// and FFmpeg's qsvenc.c (n7.1), no code copied, trimmed to the pacer's synchronous, one-frame-in-one-frame-out model.
#pragma once

#include "ombra/encode_target.h"
#include "ombra/encoder.h"
#include "ombra/nv12_converter.h"

#pragma warning(push, 0)
#include <vpl/mfxdispatcher.h>
#include <vpl/mfxvideo.h>
#pragma warning(pop)

#include <atomic>
#include <memory>
#include <string>
#include <vector>

namespace ombra {

// Pure helpers, exposed for headless tests.
struct QsvBitrate {
    uint16_t multiplier = 1, target = 0, peak = 0, buffer_kb = 0;  // the API's fields are 16 bits
};
// `buffer_kb` is one second at the peak rate, as X264Encoder's VBV.
QsvBitrate QsvBitrateFor(uint32_t target_kbps, uint32_t peak_kbps);
// encode.preset (NVENC-style p1..p7) to Quick Sync's TargetUsage (1 best .. 7 fastest).
// `balanced_us`: what one 1080p frame takes on this GPU at TargetUsage 4, 0 when unknown (then a slow
// one is assumed). A setting that wouldn't leave room at `fps` and this size becomes the fastest one.
uint16_t QsvTargetUsageFor(const std::string& preset, uint32_t balanced_us, uint32_t width, uint32_t height,
                           uint32_t fps);

struct QsvRequest {
    VideoCodec     codec = VideoCodec::H264;
    uint32_t       width = 0, height = 0, fps = 0, bitrate_kbps = 0, keyframe_sec = 0;
    EncoderOptions options;
    uint16_t       target_usage = MFX_TARGETUSAGE_BALANCED;
    uint16_t       api_major = 1, api_minor = 35;  // the runtime's
};

// The encoder parameters for a request, with the extension buffers they point at.
struct QsvParams {
    explicit QsvParams(const QsvRequest& request);
    QsvParams(const QsvParams&) = delete;
    QsvParams& operator=(const QsvParams&) = delete;

    mfxVideoParam           video{};
    mfxExtVideoSignalInfo   signal{};
    mfxExtAV1TileParam      tiles{};
    mfxExtAV1BitstreamParam av1_stream{};
    std::vector<mfxExtBuffer*> ext;
};

// A session with the driver's runtime on `device`'s GPU. Loads driver code, so in the engine only for
// a GPU the probe passed (qsv_probe.h).
struct QsvSession {
    mfxLoader  loader  = nullptr;
    mfxSession session = nullptr;
    mfxVersion version{};  // the runtime's API

    // False leaves the failing call in `what` and its status in `sts`. Close either way.
    bool Open(ID3D11Device* device, std::string& what, mfxStatus& sts);
    void Close();
};

mfxU32 QsvCodecId(VideoCodec codec);

class QsvEncoder : public IVideoEncoder {
public:
    bool Open(ID3D11Device* device, uint32_t width, uint32_t height, uint32_t fps, uint32_t bitrate_kbps,
              uint32_t keyframe_sec, const EncoderOptions& options = {}) override;
    bool TryOpen(ID3D11Device* device, uint32_t width, uint32_t height, uint32_t fps, uint32_t bitrate_kbps,
                 uint32_t keyframe_sec, const EncoderOptions& options = {}) override;
    VideoCodec Codec() const override { return codec_; }
    const std::vector<uint8_t>& SequenceParams() const override { return sequence_params_; }
    bool RegisterSlot(ID3D11Texture2D* tex, uint32_t width, uint32_t height) override;
    AccessUnit EncodeSlot(uint32_t slot, uint32_t width, uint32_t height, uint64_t timestamp) override;
    void UnlockLast() override {}  // the access unit sits in our own buffer until the next EncodeSlot
    bool               Faulted() const override { return faulted_.load(std::memory_order_acquire); }
    const std::string& FaultReason() const override { return fault_reason_; }
    std::string        FaultCode() const override { return fault_code_; }
    std::optional<SizeRange> SizeLimits() const override { return size_limits_; }
    uint64_t LateFrames() const override { return late_frames_.load(std::memory_order_relaxed); }
    int64_t  LongestWaitMs() const override { return longest_wait_ms_.load(std::memory_order_relaxed); }
    void Close() override;

    QsvEncoder();
    QsvEncoder(const QsvEncoder&) = delete;
    QsvEncoder& operator=(const QsvEncoder&) = delete;
    ~QsvEncoder() override;

private:
    // Everything the runtime may still touch while a frame is in flight. On the heap so that Close
    // can leak it whole.
    struct Session;

    bool OpenFailed(const std::string& what, mfxStatus sts = MFX_ERR_NONE);
    AccessUnit Fault(const char* what, mfxStatus sts);
    bool OpenSession(ID3D11Device* device);
    bool Accepts(const QsvRequest& request) const;
    void FindSizeLimits(QsvRequest request);
    bool ReadSequenceParams();

    bool                     nonfatal_open_ = false;
    std::unique_ptr<Session> s_;
    uint16_t                 api_major_ = 0, api_minor_ = 0;
    VideoCodec               codec_ = VideoCodec::H264;
    std::optional<SizeRange> size_limits_;
    std::vector<uint8_t>     sequence_params_;
    bool                     av1_checked_ = false;  // the first AV1 access unit parsed as OBUs
    bool                     waited_out_  = false;  // EncodeSlot spent its whole wait on the pending frame

    Nv12Converter                                         converter_;
    std::vector<winrt::com_ptr<ID3D11ShaderResourceView>> srvs_;  // one per registered slot

    std::atomic<bool>     faulted_{false};
    std::atomic<uint64_t> late_frames_{0};
    std::atomic<int64_t>  longest_wait_ms_{0};
    std::string           fault_reason_;
    std::string           fault_code_;
};

}  // namespace ombra
