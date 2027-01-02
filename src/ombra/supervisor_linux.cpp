// The supervisor's system half on Linux: no capture source and no NVIDIA encoder exist here yet. ResolveAdapter
// finds no GPU, so the engine's builds stop there and never ask for a source.
#include "ombra/supervisor_system.h"

#include "ombra/crash.h"
#include "ombra/vaapi_encoder.h"
#include "ombra/x264_encoder.h"

namespace ombra::supervisor_system {

namespace {

class NoGpuEncoder final : public IVideoEncoder {
public:
    bool Open(GpuDevice*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, const EncoderOptions&) override {
        crash::Fatal(reason_.c_str());
    }
    bool TryOpen(GpuDevice*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, const EncoderOptions&) override {
        return false;
    }
    VideoCodec                  Codec() const override { return VideoCodec::H264; }
    const std::vector<uint8_t>& SequenceParams() const override { return none_; }
    bool                        RegisterSlot(GpuTexture*, uint32_t, uint32_t) override { return false; }
    AccessUnit EncodeSlot(uint32_t, uint32_t, uint32_t, uint64_t) override { return AccessUnit{.ok = false}; }
    void               UnlockLast() override {}
    bool               Faulted() const override { return true; }
    const std::string& FaultReason() const override { return reason_; }
    std::string        FaultCode() const override { return kFaultNoEncoderOnGpu; }
    void               Close() override {}

private:
    const std::string    reason_ = "no NVIDIA encoder on Linux yet";
    std::vector<uint8_t> none_;
};

}  // namespace

// Nothing a build calls here throws to say that it failed.
bool GuardBuild(const char*, const std::function<bool()>& build) { return build(); }

std::unique_ptr<ICaptureSource> MakeCapture() { crash::Fatal("no capture source on Linux yet"); }
std::unique_ptr<IVideoEncoder>  MakeEncoder(EncoderBackend backend) {
    if (backend == EncoderBackend::X264) return std::make_unique<X264Encoder>();
    if (backend == EncoderBackend::Vaapi) return std::make_unique<VaapiEncoder>();
    return std::make_unique<NoGpuEncoder>();
}

std::optional<EncodeAdapter> ResolveAdapter(const std::string&, const CaptureTarget&, const AdapterId*, const AdapterId*) {
    return std::nullopt;
}
std::vector<AdapterFacts> ListAdapters() { return {}; }
bool                      RuntimeReplaced() { return false; }

// Never a pass: that would open an encoder on a GPU that hung.
EncoderHealthResult CheckHealth(const EncoderHealthRequest&, WakeEvent*) {
    return {.verdict = HealthVerdict::kOpenFailed, .detail = "no test encode on Linux yet"};
}

bool DisplayShows(const std::string&) { return false; }
int  DisplayPaths() { return 0; }
bool WindowExists(uint64_t) { return false; }

}  // namespace ombra::supervisor_system
