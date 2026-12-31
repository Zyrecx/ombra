// A capture source with no device and no pictures: it only says which slot is newest and which frame
// that is, all the pacer asks of one.
#pragma once

#include "ombra/capture_source.h"

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace ombra::test {

// Publishes slot 1 (frame 1) on Publish(); until then the latest slot is 0, the never-drawn one.
class FakeSource final : public ICaptureSource {
public:
    void Publish() {
        latest_.store(1);
        has_frame_.store(true);
    }

    std::atomic<bool> healthy{true};

    bool Open(bool, const CaptureTarget&, const AdapterId&) override { return true; }
    bool TryOpen(bool, const CaptureTarget&, const AdapterId&) override { return true; }
    const std::string& FaultReason() const override { return reason_; }
    void StartCapture() override {}
    void Close() override {}
    void SetCursorCaptureEnabled(bool) override {}
    GpuDevice* Device() const override { return nullptr; }
    GpuTexture* SlotTexture(uint32_t) const override { return nullptr; }
    uint32_t Width() const override { return 64; }
    uint32_t Height() const override { return 64; }
    SlotClaim ClaimSlotForEncoding() override {
        claims.fetch_add(1);
        if (!has_frame_.load()) return {latest_.load(), 0};
        return {latest_.load(), fresh_each_claim.load() ? frame_.fetch_add(1) + 1 : 1u};
    }
    void ReleaseEncodingSlot() override {}
    bool HasFrame() const override { return has_frame_.load(); }
    bool SizeChanged() const override { return false; }
    uint32_t PendingWidth() const override { return 0; }
    uint32_t PendingHeight() const override { return 0; }
    uint32_t PendingRevision() const override { return 0; }
    bool IsTargetMinimized() const override { return false; }
    bool Recreate(uint32_t, uint32_t) override { return false; }
    bool IsHealthy() const override { return healthy.load(); }
    const char* HealthIssue() const override { return healthy.load() ? "healthy" : "fake fault"; }
    void ReadSlotRegionBGRA(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, std::vector<uint8_t>&, uint32_t&) override {}
    void ReleaseReadbackStaging() override {}
    void TestInjectItemClosed() override {}
    void TestInjectDeviceRemoved() override {}
    void TestForceContentSize(uint32_t, uint32_t) override {}

    std::atomic<int> claims{0};
    // Every claim sees a newer frame, still in slot 1: what two slots look like when the source
    // presents faster than the pacer ticks.
    std::atomic<bool> fresh_each_claim{false};

private:
    std::atomic<uint32_t> latest_{0};
    std::atomic<bool>     has_frame_{false};
    std::atomic<uint64_t> frame_{1};
    std::string           reason_;
};

}  // namespace ombra::test
