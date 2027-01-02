// The frame source on Linux: a PipeWire video stream, as the desktop's portal gives for a monitor
// (screencast_linux.h), into kSlots textures on the encode GPU.
//
// PipeWire's loop thread copies each frame into the slot that isn't being encoded. A desktop that stands
// still sends nothing, maybe for hours, so no frame that arrives early or at a new size is thrown away.
//
// The desktop shares its pictures on the GPU where it and the encode GPU know a layout in common. Else, as
// maybe when the two are different GPUs, they come through the computer's memory: that works, and costs more.
//
// The negotiation (formats, parameters, newest buffer) follows OBS Studio 30.2.3, plugins/linux-pipewire/
// pipewire.c, Copyright 2020 Georges Basile Stavracas Neto, GPL-2.0-or-later.
#pragma once

#include "ombra/capture_source.h"
#include "ombra/gpu_linux.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace ombra {

class PipeWireCapture final : public ICaptureSource {
public:
    struct Remote {
        int         fd   = -1;  // a connection to PipeWire, the source's to close; -1: there is no stream, see `why`
        uint32_t    node = 0;
        std::string why;
        bool        waiting = false;  // no stream yet, and no fault: WaitingForDisplay
    };
    // Called by each Open.
    using Connect = std::function<Remote(bool capture_cursor, const CaptureTarget& target)>;

    explicit PipeWireCapture(Connect connect);
    ~PipeWireCapture() override;

    bool Open(bool capture_cursor, const CaptureTarget& target, const AdapterId& adapter) override;
    bool TryOpen(bool capture_cursor, const CaptureTarget& target, const AdapterId& adapter) override;
    const std::string& FaultReason() const override { return fault_reason_; }
    bool               WaitingForDisplay() const override { return waiting_; }
    void               StartCapture() override {}  // runs from Open on: the first frame may be the only one
    void               Close() override;
    // The stream's creator draws the cursor, or doesn't, for as long as it lives: another one is needed.
    void SetCursorCaptureEnabled(bool enabled) override;

    GpuDevice*  Device() const override { return device_.get(); }
    GpuTexture* SlotTexture(uint32_t slot) const override { return slots_[slot].get(); }
    uint32_t    Width() const override { return width_.load(std::memory_order_acquire); }
    uint32_t    Height() const override { return height_.load(std::memory_order_acquire); }

    SlotClaim ClaimSlotForEncoding() override;
    void      ReleaseEncodingSlot() override { encoding_slot_.store(kNoSlot, std::memory_order_release); }
    bool      HasFrame() const override { return has_frame_.load(std::memory_order_acquire); }

    bool     SizeChanged() const override { return pending_resize_.Changed(); }
    uint32_t PendingWidth() const override { return pending_resize_.Width(); }
    uint32_t PendingHeight() const override { return pending_resize_.Height(); }
    uint32_t PendingRevision() const override { return pending_resize_.Revision(); }
    bool     IsTargetMinimized() const override { return false; }
    bool     Recreate(uint32_t w, uint32_t h) override;

    bool        IsHealthy() const override;
    const char* HealthIssue() const override;

    void ReadSlotRegionBGRA(uint32_t slot, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                            std::vector<uint8_t>& out_bgra, uint32_t& out_row_pitch) override;
    void ReleaseReadbackStaging() override {}

    void TestInjectItemClosed() override { Broken("injected (test)"); }
    void TestInjectDeviceRemoved() override { Broken("device removed (test)", true); }
    void TestForceContentSize(uint32_t w, uint32_t h) override;

private:
    struct Stream;   // PipeWire's objects
    struct Picture;  // one frame

    void Broken(const std::string& why, bool gpu = false);  // the first reason stays
    void OnFormat(uint32_t w, uint32_t h);
    // The fence: the GPU reads the picture until then. Null for one in memory.
    std::unique_ptr<GpuFence> OnPicture(const Picture& picture);
    // Needs mutex_ and a GpuUse. `target` has the size the picture has once turned, or one that is cut off.
    bool DrawInto(const GpuTexture& target, const Picture& picture, std::string& error);
    bool MakeSlots(uint32_t w, uint32_t h, std::string& error);  // needs mutex_

    const Connect              connect_;
    std::shared_ptr<GpuDevice> device_;
    std::unique_ptr<Stream>    stream_;
    bool                       cursor_  = true;
    bool                       waiting_ = false;
    std::string                fault_reason_;

    // Taken on PipeWire's thread, which holds its loop's lock: never call PipeWire with it held.
    mutable std::mutex          mutex_;
    std::condition_variable     changed_;
    std::shared_ptr<GpuTexture> slots_[kSlots];
    std::optional<GpuPass>      place_;    // turns a picture, and copies one from the GPU
    std::shared_ptr<GpuTexture> upload_;   // a picture from memory that has to be turned
    uint32_t                    format_w_ = 0, format_h_ = 0;
    std::shared_ptr<GpuTexture> resized_;  // the newest frame of a size the slots don't have, for Recreate
    uint32_t                    latest_slot_      = 0;
    uint64_t                    frames_published_ = 0;
    std::string                 issue_, health_;  // written once, before broken_; health_ is HealthIssue's

    std::atomic<bool>     broken_{false};
    std::atomic<uint32_t> encoding_slot_{kNoSlot};
    std::atomic<bool>     has_frame_{false};
    std::atomic<uint32_t> width_{0}, height_{0};
    std::atomic<uint32_t> forced_w_{0}, forced_h_{0};  // TestForceContentSize
    PendingResize         pending_resize_;
};

}  // namespace ombra
