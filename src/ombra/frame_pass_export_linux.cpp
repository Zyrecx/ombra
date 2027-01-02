#include "ombra/frame_pass_export.h"

#include <unistd.h>

namespace ombra {

// TODO: start it, once add-ons run on Linux. Until then there is never one to wait for.
std::shared_ptr<FramePassExport> FramePassExport::Start(const Ask&, WakeEvent::NativeHandle writer, const AddonInbox&,
                                                        uint64_t&, std::string& error) {
    if (writer != WakeEvent::kNoHandle) close(writer);
    error = "a frame pass can't run on Linux yet";
    return nullptr;
}

FramePassExport::~FramePassExport() = default;

bool     FramePassExport::Wait(uint32_t) const { return true; }
uint32_t FramePassExport::ExitCode() const { return 1; }
void     FramePassExport::Kill() {}

}  // namespace ombra
