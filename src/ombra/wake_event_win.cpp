#include "ombra/wake_event.h"

#include <windows.h>

#include <algorithm>

namespace ombra {

static_assert(WakeEvent::kForever == INFINITE);

WakeEvent::WakeEvent() : handle_(CreateEventW(nullptr, FALSE, FALSE, nullptr)) {}

WakeEvent::~WakeEvent() {
    if (handle_) CloseHandle(handle_);
}

void WakeEvent::Set() { SetEvent(handle_); }

bool WakeEvent::Wait(unsigned long timeout_ms) {
    if (!handle_) {
        Sleep((std::min)(timeout_ms, kBlindWaitMs));
        return true;
    }
    return WaitForSingleObject(handle_, timeout_ms) == WAIT_OBJECT_0;
}

bool WakeEvent::Valid() const { return handle_ != nullptr; }

StopEvent::StopEvent() : handle_(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}

StopEvent::~StopEvent() {
    if (handle_) CloseHandle(handle_);
}

void StopEvent::Set() {
    set_.store(true, std::memory_order_release);  // first: who the event wakes finds it set
    if (handle_) SetEvent(handle_);
}

bool StopEvent::Valid() const { return handle_ != nullptr; }

}  // namespace ombra
