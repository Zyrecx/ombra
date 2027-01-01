// Wakes one waiting thread. Auto-reset: a Set that nobody waits for is kept, several before the next
// wait count as one, and the wait that sees it clears it.
//
// Native() is for a thread that waits for something else too: a HANDLE for WaitForMultipleObjects,
// which clears it as Wait does, or a file descriptor for poll, which doesn't: call Wait(0) after it.
//
// If the system refused to make one (no handles left), Native() is null or -1 and a Wait returns true
// after kBlindWaitMs at most: its caller looks for work now and then instead of never or nonstop.
#pragma once

#include <atomic>

namespace ombra {

class WakeEvent {
public:
#ifdef _WIN32
    using NativeHandle = void*;
    static constexpr NativeHandle kNoHandle = nullptr;
#else
    using NativeHandle = int;
    static constexpr NativeHandle kNoHandle = -1;
#endif
    static constexpr unsigned long kForever     = 0xFFFFFFFF;
    static constexpr unsigned long kBlindWaitMs = 20;  // the audio hub's own pace

    WakeEvent();
    ~WakeEvent();
    WakeEvent(const WakeEvent&)            = delete;
    WakeEvent& operator=(const WakeEvent&) = delete;

    void Set();
    // True once set, false after `timeout_ms`.
    bool         Wait(unsigned long timeout_ms);
    NativeHandle Native() const { return handle_; }
    // False when the system refused to make one.
    bool Valid() const;

private:
    const NativeHandle handle_;
};

// Tells every thread that waits for it, or asks, to stop: once set it stays set, and no wait clears it.
class StopEvent {
public:
    using NativeHandle = WakeEvent::NativeHandle;

    StopEvent();
    ~StopEvent();
    StopEvent(const StopEvent&)            = delete;
    StopEvent& operator=(const StopEvent&) = delete;

    void Set();
    bool IsSet() const { return set_.load(std::memory_order_acquire); }
    // To wait for it together with something else, as WakeEvent's. Null or -1 when not Valid.
    NativeHandle Native() const { return handle_; }
    // False when the system refused to make one: IsSet still tells, but no wait ends.
    bool Valid() const;

private:
    const NativeHandle handle_;
    std::atomic<bool>  set_{false};
};

}  // namespace ombra
