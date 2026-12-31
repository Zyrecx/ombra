// What a save, a clip or a recording asks its display's pipeline, answered by the test. Settable while
// other threads read it.
#pragma once

#include "ombra/save_context.h"

#include <mutex>
#include <optional>

namespace ombra::test {

// Armed, with a picture, until the test says otherwise.
class FakePipeline : public PipelineStatus {
public:
    void SetOutage(std::optional<RecordingOutage> outage) {
        std::lock_guard<std::mutex> lock(mutex_);
        outage_ = outage;
    }
    void SetWaitingForTarget(bool waiting) {
        std::lock_guard<std::mutex> lock(mutex_);
        waiting_ = waiting;
    }

    PipelineParams                 CurrentParams() const override { return {}; }
    std::optional<RecordingOutage> CurrentOutage() const override {
        std::lock_guard<std::mutex> lock(mutex_);
        return outage_;
    }
    bool WaitingForTarget() const override {
        std::lock_guard<std::mutex> lock(mutex_);
        return waiting_;
    }
    bool Armed() const override { return true; }

private:
    mutable std::mutex             mutex_;
    std::optional<RecordingOutage> outage_;
    bool                           waiting_ = false;
};

}  // namespace ombra::test
