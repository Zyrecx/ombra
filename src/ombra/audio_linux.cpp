#include "ombra/audio.h"

#include "ombra/log.h"

namespace ombra {

// TODO: record through PipeWire. Until then a source delivers nothing, as one whose device is missing.
void AudioCapture::Start(PcmCallback, const AudioEndpoint&) {
    Log::Warn("audio: sound isn't recorded on Linux yet");
}
bool AudioCapture::StartProcessLoopback(PcmCallback, const ProcessLoopbackTarget&) { return false; }
void AudioCapture::Stop() {}

// Can't tell, so audible: nothing is held back.
struct OutputActivityProbe::Impl {};
OutputActivityProbe::OutputActivityProbe() : impl_(nullptr) {}
OutputActivityProbe::~OutputActivityProbe() { delete impl_; }
bool OutputActivityProbe::Audible() { return true; }

}  // namespace ombra
